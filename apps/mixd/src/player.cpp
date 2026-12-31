#include "player.hpp"

#include "audio_decoders.hpp"
#include "media_server.hpp"
#include "mf_decoder.hpp"

#include "dc/clocksync/rate_converter.hpp"
#include "dc/mediaclient/byte_source.hpp"
#include "dc/mediaclient/json.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace dc::mixd {

using mediaclient::Json;
using mediaclient::Outcome;

namespace {

constexpr int kFadeFrames = 240;               // 5 ms
constexpr std::size_t kDecodeFrames = 4096;    // per decode step (at the file's rate)
constexpr std::size_t kMaxOggBytes = 64u << 20; // Ogg Vorbis is decoded from memory

std::string lowerExt(const std::string& location) {
    const auto slash = location.find_last_of("/\\:");
    const auto dot = location.rfind('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
    std::string e = location.substr(dot + 1);
    for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

bool needsMediaFoundation(const std::string& ext) {
    static const char* const kExt[] = {"m4a", "aac", "mp4", "m4b", "alac", "wma", "3gp", "adts", "ac3", "ec3", "aif", "aiff"};
    for (const char* e : kExt)
        if (ext == e) return true;
    return false;
}

std::string displayName(const std::string& location) {
    const auto slash = location.find_last_of("/\\:");
    std::string name = slash == std::string::npos ? location : location.substr(slash + 1);
    const auto dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0) name.resize(dot);
    return name;
}

} // namespace

// --- PlayerOutput ----------------------------------------------------------------------------------

PlayerOutput::PlayerOutput() : fifo_(2, kPlayerRingFrames) {}

void PlayerOutput::render(int frames) {
    const auto req = flushRequest_.load(std::memory_order_acquire);
    const bool flushing = req != flushDone_.load(std::memory_order_relaxed);
    const float target = run_.load(std::memory_order_acquire) && !flushing ? 1.0f : 0.0f;
    const auto bytes = static_cast<std::size_t>(frames) * sizeof(float);
    if (gain_ == 0 && target == 0) {
        if (flushing) {
            fifo_.skip(fifo_.available());
            flushDone_.store(req, std::memory_order_release);
        }
        std::memset(bus_[0].data(), 0, bytes);
        std::memset(bus_[1].data(), 0, bytes);
        return;
    }
    const std::size_t want = static_cast<std::size_t>(frames);
    const std::size_t got = fifo_.pop(scratch_.data(), std::min(want, fifo_.available()));
    if (got < want) {
        std::memset(scratch_.data() + got * 2, 0, (want - got) * 2 * sizeof(float));
        if (target == 1 && !draining_.load(std::memory_order_relaxed)) underruns_.fetch_add(1, std::memory_order_relaxed);
    }
    constexpr float kStep = 1.0f / kFadeFrames;
    float g = gain_;
    for (int i = 0; i < frames; ++i) {
        g = target > g ? std::min(target, g + kStep) : std::max(target, g - kStep);
        bus_[0][static_cast<std::size_t>(i)] = scratch_[static_cast<std::size_t>(2 * i)] * g;
        bus_[1][static_cast<std::size_t>(i)] = scratch_[static_cast<std::size_t>(2 * i + 1)] * g;
    }
    gain_ = g;
    if (gain_ == 0 && flushing) {
        fifo_.skip(fifo_.available());
        flushDone_.store(req, std::memory_order_release);
    }
}

bool PlayerOutput::flush(std::chrono::milliseconds timeout) {
    const auto req = flushRequest_.fetch_add(1, std::memory_order_acq_rel) + 1;
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (flushDone_.load(std::memory_order_acquire) != req) {
        if (std::chrono::steady_clock::now() >= until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

// --- Track: one song being decoded ----------------------------------------------------------------

class Player::Track {
public:
    enum class Open { Ok, Failed, Waiting };

    Open open(const Item& item, MediaServerLink* link, std::int64_t startMs, std::string& error) {
        const std::string ext = lowerExt(item.location);
        if (mediaclient::isServerLocation(item.location)) {
            const auto loc = mediaclient::parseLocation(item.location);
            if (!loc) {
                error = "bad server location";
                return Open::Failed;
            }
            auto client = link ? link->client() : std::nullopt;
            if (!client) {
                error = "the media server link is off";
                return Open::Waiting;
            }
            Outcome o;
            auto src = mediaclient::ServerSource::open(*client, *loc, &o);
            if (link) link->report(o);
            if (!src) {
                error = o.message;
                return o.kind == Outcome::Kind::Unreachable || o.kind == Outcome::Kind::SignedOut ||
                               o.kind == Outcome::Kind::Cancelled
                           ? Open::Waiting
                           : Open::Failed;
            }
            source_ = std::move(src);
            server_ = true;
        } else {
            auto src = mediaclient::FileSource::open(item.location, &error);
            if (!src) return Open::Failed;
            source_ = std::move(src);
        }

        if (needsMediaFoundation(ext)) {
            decoder_ = openMfDecoder(source_, ext, &error);
        } else {
            char sig[4] = {};
            if (source_->read(0, sig, 4) != 4) {
                error = source_->error().empty() ? "cannot read the file" : source_->error();
                return failRead();
            }
            if (std::memcmp(sig, "OggS", 4) == 0) {
                if (source_->size() > kMaxOggBytes) {
                    error = "Ogg file larger than 64 MB";
                    return Open::Failed;
                }
                if (!lease_.grow(source_->size())) {
                    error = "memory limit reached";
                    return Open::Failed;
                }
                auto data = std::make_shared<std::string>(static_cast<std::size_t>(source_->size()), '\0');
                if (source_->read(0, data->data(), data->size()) != static_cast<long long>(data->size())) {
                    error = "cannot read the file";
                    return failRead();
                }
                decoder_ = openVorbisMemory(std::move(data), &error);
            } else {
                auto src = source_;
                StreamBytes bytes{[src](std::uint64_t off, void* dst, std::size_t n) { return src->read(off, dst, n); },
                                  source_->size()};
                decoder_ = openStreamDecoder(std::move(bytes), !server_, &error);
            }
        }
        if (!decoder_) {
            if (server_ && source_->outcome().kind != Outcome::Kind::Ok) {
                if (link) link->report(source_->outcome());
                return failRead();
            }
            return Open::Failed;
        }
        if (decoder_->channels() <= 0 || decoder_->sampleRate() <= 0) {
            error = "no audio in the file";
            return Open::Failed;
        }
        rate_ = decoder_->sampleRate();
        durationMs_ = decoder_->totalFrames() > 0
                          ? static_cast<std::int64_t>(static_cast<double>(decoder_->totalFrames()) * 1000.0 / rate_)
                          : item.durationMs;
        if (startMs > 0) {
            const auto frame = static_cast<std::uint64_t>(static_cast<double>(startMs) * rate_ / 1000.0);
            if (!decoder_->seek(frame)) {
                error = "cannot seek in the file";
                return Open::Failed;
            }
        }
        if (rate_ != 48000.0) converter_ = std::make_unique<clocksync::RateConverter>(2, rate_, 48000.0, kDecodeFrames);
        in_.resize(kDecodeFrames * static_cast<std::size_t>(decoder_->channels()));
        stereo_.resize(kDecodeFrames * 2);
        return Open::Ok;
    }

    // Appends the next piece as 48 kHz stereo to out. False at the end of the song or on an error.
    bool read(std::vector<float>& out, std::string& error) {
        const std::size_t n = decoder_->read(in_.data(), kDecodeFrames);
        if (n == 0) {
            if (decoder_->failed()) error = decoder_->error();
            return false;
        }
        const int ch = decoder_->channels();
        for (std::size_t i = 0; i < n; ++i) {
            const float l = in_[i * static_cast<std::size_t>(ch)];
            const float r = ch > 1 ? in_[i * static_cast<std::size_t>(ch) + 1] : l;
            stereo_[2 * i] = l;
            stereo_[2 * i + 1] = r;
        }
        if (!converter_) {
            out.insert(out.end(), stereo_.begin(), stereo_.begin() + static_cast<std::ptrdiff_t>(2 * n));
        } else {
            converter_->push(stereo_.data(), n, 0.0, [&](const float* p, std::size_t frames, double) {
                out.insert(out.end(), p, p + 2 * frames);
            });
        }
        return true;
    }

    void cancel() {
        if (source_) source_->cancel();
    }
    std::int64_t durationMs() const { return durationMs_; }
    bool server() const { return server_; }
    const mediaclient::Outcome& outcome() const { return source_->outcome(); }

private:
    Open failRead() {
        const auto k = source_->outcome().kind;
        return server_ && (k == Outcome::Kind::Unreachable || k == Outcome::Kind::SignedOut || k == Outcome::Kind::Cancelled)
                   ? Open::Waiting
                   : Open::Failed;
    }

    std::shared_ptr<mediaclient::ByteSource> source_;
    std::unique_ptr<StreamDecoder> decoder_;
    std::unique_ptr<clocksync::RateConverter> converter_;
    mediaclient::MemoryLease lease_;
    std::vector<float> in_, stereo_;
    double rate_ = 48000;
    std::int64_t durationMs_ = 0;
    bool server_ = false;
};

// --- Player ----------------------------------------------------------------------------------------

Player::Player(int number, std::shared_ptr<PlayerOutput> out, MediaServerLink* link, std::function<void()> onChange)
    : number_(number), out_(std::move(out)), link_(link), onChange_(std::move(onChange)) {
    thread_ = std::thread([this] { run(); });
}

Player::~Player() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
        cancel_ = true;
    }
    cv_.notify_all();
    thread_.join();
    out_->setRunning(false);
}

void Player::setQueue(std::vector<Item> items) {
    if (items.size() > static_cast<std::size_t>(kPlayerQueueMax)) items.resize(kPlayerQueueMax);
    {
        std::lock_guard lock(mutex_);
        commands_.push_back({Command::Type::Queue, 0, std::make_shared<std::vector<Item>>(std::move(items))});
    }
    cv_.notify_all();
}

void Player::setRepeat(Repeat r) {
    std::lock_guard lock(mutex_);
    repeat_ = r;
}

void Player::setShuffle(bool on) {
    std::lock_guard lock(mutex_);
    if (shuffle_ == on) return;
    shuffle_ = on;
    reshuffle();
}

#define DC_PLAYER_COMMAND(name, type, value, interrupts)                                                     \
    {                                                                                                          \
        std::lock_guard lock(mutex_);                                                                          \
        commands_.push_back({Command::Type::type, value, nullptr});                                                     \
        if (interrupts) cancel_ = true;                                                                        \
    }                                                                                                          \
    cv_.notify_all();

void Player::play(int index) { DC_PLAYER_COMMAND(play, Play, index, index > 0) }
void Player::pause() { DC_PLAYER_COMMAND(pause, Pause, 0, false) }
void Player::stop() { DC_PLAYER_COMMAND(stop, Stop, 0, true) }
void Player::next() { DC_PLAYER_COMMAND(next, Next, 0, true) }
void Player::prev() { DC_PLAYER_COMMAND(prev, Prev, 0, true) }
void Player::seek(std::int64_t ms) { DC_PLAYER_COMMAND(seek, Seek, std::max<std::int64_t>(ms, 0), true) }

#undef DC_PLAYER_COMMAND

Player::Status Player::status() const {
    std::lock_guard lock(mutex_);
    Status s;
    s.state = state_;
    s.error = error_;
    s.underruns = out_->underruns();
    const auto consumed = out_->consumed();
    const Segment* seg = nullptr;
    for (const auto& g : segments_)
        if (g.ringStart <= consumed) seg = &g;
    int idx = seg ? seg->index : current_;
    if (idx >= 0 && idx < static_cast<int>(queue_.size())) {
        const auto& it = queue_[static_cast<std::size_t>(idx)];
        s.index = idx + 1;
        s.title = it.title.empty() ? displayName(it.location) : it.title;
        s.artist = it.artist;
        s.durationMs = seg && seg->index == current_ && currentDurationMs_ > 0 ? currentDurationMs_
                       : seg && seg->durationMs > 0                            ? seg->durationMs
                                                                               : it.durationMs;
    }
    if (seg) s.positionMs = static_cast<std::int64_t>(seg->startMs + (consumed - seg->ringStart) / 48);
    if (s.durationMs > 0) s.positionMs = std::min(s.positionMs, s.durationMs);
    return s;
}

void Player::reshuffle() {
    order_.clear();
    for (int i = 0; i < static_cast<int>(queue_.size()); ++i) order_.push_back(i);
    if (shuffle_) std::shuffle(order_.begin(), order_.end(), rng_);
}

int Player::nextIndex(int from, bool userAction) const {
    const int n = static_cast<int>(queue_.size());
    if (n == 0) return -1;
    if (from < 0) return shuffle_ && !order_.empty() ? order_[0] : 0;
    if (repeat_ == Repeat::One && !userAction) return from;
    int pos = from;
    if (shuffle_) {
        const auto it = std::find(order_.begin(), order_.end(), from);
        pos = it == order_.end() ? -1 : static_cast<int>(it - order_.begin());
    }
    int nextPos = pos + 1;
    if (nextPos >= n) {
        if (repeat_ == Repeat::Off) return -1;
        nextPos = 0;
    }
    return shuffle_ && nextPos < static_cast<int>(order_.size()) ? order_[static_cast<std::size_t>(nextPos)] : nextPos;
}

int Player::prevIndex(int from) const {
    const int n = static_cast<int>(queue_.size());
    if (n == 0) return -1;
    if (from < 0) return 0;
    int pos = from;
    if (shuffle_) {
        const auto it = std::find(order_.begin(), order_.end(), from);
        pos = it == order_.end() ? 0 : static_cast<int>(it - order_.begin());
    }
    int prevPos = pos - 1;
    if (prevPos < 0) prevPos = repeat_ == Repeat::All ? n - 1 : 0;
    return shuffle_ && prevPos < static_cast<int>(order_.size()) ? order_[static_cast<std::size_t>(prevPos)] : prevPos;
}

void Player::setState(const std::string& state, const std::string& error) {
    {
        std::lock_guard lock(mutex_);
        state_ = state;
        error_ = error;
    }
    notify();
}

void Player::notify() {
    auto s = status();
    s.positionMs = 0; // position changes are published by the owner's timer
    {
        std::lock_guard lock(mutex_);
        if (s == lastNotified_) return;
        lastNotified_ = s;
    }
    if (onChange_) onChange_();
}

void Player::flushOutput() {
    out_->setRunning(false);
    out_->setDraining(false);
    out_->flush(std::chrono::milliseconds(500));
    std::lock_guard lock(mutex_);
    segments_.clear();
    ended_ = false;
}

void Player::closeTrack() {
    track_.reset();
    std::lock_guard lock(mutex_);
    currentDurationMs_ = 0;
}

bool Player::openTrack(int index, std::int64_t startMs) {
    Item item;
    {
        std::lock_guard lock(mutex_);
        if (index < 0 || index >= static_cast<int>(queue_.size())) return false;
        item = queue_[static_cast<std::size_t>(index)];
        current_ = index;
        cancel_ = false;
    }
    auto t = std::make_unique<Track>();
    std::string error;
    const auto r = t->open(item, link_, startMs, error);
    if (r == Track::Open::Ok) {
        std::lock_guard lock(mutex_);
        segments_.push_back({out_->fifo().written(), index, static_cast<std::uint64_t>(startMs), t->durationMs()});
        while (segments_.size() > 16) segments_.pop_front();
        currentDurationMs_ = t->durationMs();
        waiting_ = false;
        track_ = std::move(t);
        return true;
    }
    track_.reset();
    if (r == Track::Open::Waiting) {
        std::lock_guard lock(mutex_);
        waiting_ = true;
        waitStartMs_ = startMs;
        state_ = "waiting";
        error_ = error;
    } else {
        std::lock_guard lock(mutex_);
        failedSongError_ = displayName(item.location) + ": " + error;
    }
    return false;
}

void Player::handle(const Command& c) {
    using T = Command::Type;
    switch (c.type) {
        case T::Queue: {
            std::string keep;
            {
                std::lock_guard lock(mutex_);
                if (current_ >= 0 && current_ < static_cast<int>(queue_.size())) keep = queue_[static_cast<std::size_t>(current_)].location;
                std::vector<int> remap(queue_.size(), -1);
                auto& pending = *c.items;
                std::vector<bool> used(pending.size(), false);
                for (std::size_t i = 0; i < queue_.size(); ++i)
                    for (std::size_t j = 0; j < pending.size(); ++j)
                        if (!used[j] && pending[j].location == queue_[i].location) {
                            remap[i] = static_cast<int>(j);
                            used[j] = true;
                            break;
                        }
                for (auto& g : segments_) g.index = g.index >= 0 && g.index < static_cast<int>(remap.size()) ? remap[static_cast<std::size_t>(g.index)] : -1;
                const int newCurrent = current_ >= 0 && current_ < static_cast<int>(remap.size()) ? remap[static_cast<std::size_t>(current_)] : -1;
                queue_ = std::move(pending);
                reshuffle();
                current_ = newCurrent;
            }
            if (!keep.empty() && current_ < 0 && (track_ || out_->fifo().available() > 0)) {
                // the song being played left the queue
                flushOutput();
                closeTrack();
                std::lock_guard lock(mutex_);
                wantPlay_ = false;
                waiting_ = false;
                state_ = "stopped";
            }
            break;
        }
        case T::Play: {
            int index = static_cast<int>(c.value) - 1;
            {
                std::lock_guard lock(mutex_);
                wantPlay_ = true;
                if (index >= static_cast<int>(queue_.size())) index = -1;
            }
            if (index >= 0) {
                flushOutput();
                closeTrack();
                if (!openTrack(index, 0) && !waiting_) skipFailed(index);
            } else if (!track_ && out_->fifo().available() == 0 && !waiting_) {
                int start;
                {
                    std::lock_guard lock(mutex_);
                    start = current_ >= 0 && current_ < static_cast<int>(queue_.size()) ? current_ : nextIndex(-1, true);
                }
                if (start >= 0 && !openTrack(start, 0) && !waiting_) skipFailed(start);
            }
            break;
        }
        case T::Pause: {
            std::lock_guard lock(mutex_);
            wantPlay_ = false;
            out_->setRunning(false);
            break;
        }
        case T::Stop: {
            flushOutput();
            closeTrack();
            std::lock_guard lock(mutex_);
            wantPlay_ = false;
            waiting_ = false;
            state_ = "stopped";
            error_.clear();
            break;
        }
        case T::Next:
        case T::Prev:
        case T::Seek: {
            int target;
            std::int64_t at = 0;
            {
                std::lock_guard lock(mutex_);
                // the song heard now, not the one being decoded ahead
                const auto consumed = out_->consumed();
                int heard = current_;
                const Segment* seg = nullptr;
                for (const auto& g : segments_)
                    if (g.ringStart <= consumed) {
                        heard = g.index;
                        seg = &g;
                    }
                // like a CD player: "previous" more than 3 s into a song goes back to its start
                const bool restart = seg && heard >= 0 && seg->startMs + (consumed - seg->ringStart) / 48 > 3000;
                if (c.type == T::Next) target = nextIndex(heard, true);
                else if (c.type == T::Prev) target = restart ? heard : prevIndex(heard);
                else {
                    target = heard >= 0 ? heard : current_;
                    at = c.value;
                }
            }
            flushOutput();
            closeTrack();
            if (target < 0) {
                std::lock_guard lock(mutex_);
                wantPlay_ = false;
                waiting_ = false;
                state_ = "stopped";
                break;
            }
            if (!openTrack(target, at) && !waiting_ && c.type != T::Seek) skipFailed(target);
            break;
        }
    }
}

void Player::skipFailed(int from) {
    // try the following songs once each; a server that went away turns into waiting instead
    int idx = from;
    for (int tries = 0; tries < static_cast<int>(queue_.size()); ++tries) {
        {
            std::lock_guard lock(mutex_);
            idx = nextIndex(idx, true);
        }
        if (idx < 0 || idx == from) break;
        if (openTrack(idx, 0) || waiting_) return;
    }
    std::lock_guard lock(mutex_);
    wantPlay_ = false;
    state_ = "error";
    error_ = failedSongError_;
}

bool Player::decodeSome() {
    auto& fifo = out_->fifo();
    const std::size_t room = fifo.capacity() - fifo.available();
    if (room < kDecodeFrames * 4) return false; // full enough (the converter may make a few more)
    chunk_.clear();
    std::string error;
    if (track_->read(chunk_, error)) {
        fifo.push(chunk_.data(), chunk_.size() / 2);
        return true;
    }
    // the end of the song, or a read error
    const bool server = track_->server();
    const auto outcome = server ? track_->outcome() : Outcome{};
    closeTrack();
    if (!error.empty() && server &&
        (outcome.kind == Outcome::Kind::Unreachable || outcome.kind == Outcome::Kind::SignedOut)) {
        // the client went away in the middle: wait and go on from where the ring ends
        if (link_) link_->report(outcome);
        std::lock_guard lock(mutex_);
        waiting_ = true;
        waitStartMs_ = 0;
        state_ = "waiting";
        error_ = outcome.message;
        return false;
    }
    int next;
    {
        std::lock_guard lock(mutex_);
        if (!error.empty()) failedSongError_ = error;
        next = nextIndex(current_, false);
    }
    if (next < 0) {
        std::lock_guard lock(mutex_);
        ended_ = true;
        out_->setDraining(true);
        return false;
    }
    if (!openTrack(next, 0) && !waiting_) skipFailed(next);
    return true;
}

void Player::run() {
    std::uint64_t lastUnderruns = 0;
    auto lastUnderrunTime = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    while (!stop_) {
        std::deque<Command> cmds;
        {
            std::unique_lock lock(mutex_);
            const bool busy = track_ && out_->fifo().capacity() - out_->fifo().available() >= kDecodeFrames * 4;
            if (commands_.empty() && !busy)
                cv_.wait_for(lock, std::chrono::milliseconds(waiting_ ? 200 : 40),
                             [&] { return stop_ || !commands_.empty(); });
            cmds.swap(commands_);
        }
        if (stop_) break;
        for (const auto& c : cmds) handle(c);

        if (waiting_ && wantPlay_) {
            // the client is not usable (stopped, signed out): try again once it is
            const bool usable = link_ && link_->waitUsable(cancel_, std::chrono::milliseconds(200));
            if (usable) {
                int idx;
                std::int64_t at;
                {
                    std::lock_guard lock(mutex_);
                    idx = current_;
                    at = waitStartMs_;
                    waiting_ = false;
                }
                if (idx >= 0 && !openTrack(idx, at) && !waiting_) skipFailed(idx);
            }
        }

        if (track_) decodeSome();

        // start, pause, drain, starve
        std::string state;
        {
            std::lock_guard lock(mutex_);
            state = state_;
        }
        const auto available = out_->fifo().available();
        const auto underruns = out_->underruns();
        if (underruns != lastUnderruns) {
            lastUnderruns = underruns;
            lastUnderrunTime = std::chrono::steady_clock::now();
        }
        std::string next = state;
        std::string error;
        bool keepError = false;
        {
            std::lock_guard lock(mutex_);
            error = error_;
        }
        if (waiting_) {
            next = "waiting";
            keepError = true;
        } else if (wantPlay_) {
            if (!out_->running()) {
                if (available >= kPlayerStartFrames || (available > 0 && (ended_ || !track_)) ||
                    available >= out_->fifo().capacity() - kDecodeFrames * 4)
                    out_->setRunning(true);
            }
            if (ended_ && available == 0) {
                out_->setRunning(false);
                out_->setDraining(false);
                std::lock_guard lock(mutex_);
                wantPlay_ = false;
                ended_ = false;
                segments_.clear();
                next = "stopped";
            } else if (!out_->running() ||
                       (std::chrono::steady_clock::now() - lastUnderrunTime < std::chrono::seconds(1) && available < kPlayerStartFrames)) {
                next = track_ || available > 0 ? "buffering" : (state == "error" ? "error" : "stopped");
                keepError = next == "error";
            } else {
                next = "playing";
            }
        } else if (state != "error") {
            next = (track_ || available > 0) && state != "stopped" ? "paused" : "stopped";
            if (state == "playing" || state == "buffering") next = "paused";
        } else {
            keepError = true;
        }
        if (next != state || (!keepError && !error.empty())) setState(next, keepError ? error : std::string());
        else notify();
    }
}

bool Player::parseQueue(const std::string& json, std::vector<Item>& out) {
    out.clear();
    if (json.empty()) return true;
    auto j = mediaclient::parseJson(json);
    if (!j || !j->isArray()) return false;
    for (const auto& e : j->items()) {
        Item it;
        if (e.isString()) {
            it.location = e.str();
        } else {
            it.location = e["location"].str();
            it.title = e["title"].str();
            it.artist = e["artist"].str();
            it.durationMs = static_cast<std::int64_t>(e["duration_ms"].num());
        }
        if (it.location.empty()) continue;
        if (mediaclient::isServerLocation(it.location) && !mediaclient::parseLocation(it.location)) continue;
        out.push_back(std::move(it));
        if (out.size() >= static_cast<std::size_t>(kPlayerQueueMax)) break;
    }
    return true;
}

std::string Player::queueJson(const std::vector<Item>& items) {
    Json a = Json::array();
    for (const auto& it : items) {
        Json e = Json::object();
        e.set("location", Json::string(it.location));
        if (!it.title.empty()) e.set("title", Json::string(it.title));
        if (!it.artist.empty()) e.set("artist", Json::string(it.artist));
        if (it.durationMs > 0) e.set("duration_ms", Json::number(static_cast<double>(it.durationMs)));
        a.push(std::move(e));
    }
    return a.dump();
}

} // namespace dc::mixd
