#include "device_manager.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace dc::mixd {

namespace {

constexpr double kRetrySeconds = 3.0;
// How often the list of applications with audio is renewed when nothing asks for it. The scan asks
// every active output endpoint for its sessions, so it is kept rare (it was every 5 s); the UI asks
// for a fresh list (/devices/refresh) when its input picker opens.
constexpr double kProcessScanSeconds = 30.0;
// Device notifications come in bursts: a display mode change re-creates the HDMI/DP audio endpoints,
// a Bluetooth headset connects its profiles one by one, a USB device leaves and returns (Reo's PC has
// such bursts every day). The device list is read again once they stop for kSettle, or kMaxSettle
// after the first one, instead of once per notification while Windows is still busy.
constexpr auto kSettle = std::chrono::milliseconds(1000);
constexpr auto kMaxSettle = std::chrono::milliseconds(4000);
constexpr int kSharedPeriod = 480; // WASAPI shared mode engine period (10 ms)
constexpr double kVirtualBridgeMs = 50; // V2: virtual devices stall for tens of ms now and then

std::size_t nextPow2(std::size_t v) {
    std::size_t p = 1;
    while (p < v) p <<= 1;
    return p;
}

} // namespace

DeviceManager::DeviceManager(DeviceBackend& backend, Engine& engine, Options options)
    : backend_(backend), engine_(engine), options_(options) {}

DeviceManager::~DeviceManager() { stop(); }

void DeviceManager::start(std::function<void(const State&)> listener) {
    listener_ = std::move(listener);
    backend_.setChangeCallback([this] { devicesChanged(); });
    thread_ = std::thread([this] { run(); });
}

void DeviceManager::stop() {
    {
        std::lock_guard lock(mutex_);
        if (stop_) return;
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    backend_.setChangeCallback(nullptr);
    std::vector<std::string> keys;
    for (auto& [k, s] : streams_) keys.push_back(k);
    for (auto& k : keys) closeStream(k);
    if (timer_) timer_->stop();
    timer_.reset();
}

void DeviceManager::setDemand(const DeviceDemand& demand) {
    {
        std::lock_guard lock(mutex_);
        if (demand == demand_ && !demandChanged_) return;
        demand_ = demand;
        demandChanged_ = true;
        wake_ = true;
    }
    cv_.notify_all();
}

void DeviceManager::refresh() {
    {
        std::lock_guard lock(mutex_);
        refresh_ = true;
        wake_ = true;
    }
    cv_.notify_all();
}

void DeviceManager::devicesChanged() {
    {
        std::lock_guard lock(mutex_);
        const auto now = std::chrono::steady_clock::now();
        if (!notifyPending_) firstNotify_ = now;
        notifyPending_ = true;
        lastNotify_ = now;
        ++notifications_;
    }
    cv_.notify_all();
}

std::uint64_t DeviceManager::notifications() const {
    std::lock_guard lock(mutex_);
    return notifications_;
}

std::uint64_t DeviceManager::glitches() const {
    std::lock_guard lock(statsMutex_);
    std::uint64_t n = closedGlitches_;
    for (const auto& s : statStreams_) n += s.stream->glitches();
    for (auto& p : statInputs_) {
        const auto st = p->bridge.stats();
        n += st.underruns + st.overruns;
    }
    for (auto& p : statOutputs_) {
        const auto st = p->bridge.stats();
        n += st.underruns + st.overruns;
    }
    return n;
}

std::vector<std::string> DeviceManager::takeWakeGaps() const {
    std::lock_guard lock(statsMutex_);
    std::vector<std::string> out;
    for (const auto& s : statStreams_) {
        const std::int64_t us = s.stream->takeMaxWakeGapUs();
        if (us < 0) continue;
        char ms[32];
        std::snprintf(ms, sizeof ms, "%.1f", static_cast<double>(us) / 1000.0);
        out.push_back(s.label + " " + ms + " ms");
    }
    return out;
}

std::vector<std::string> DeviceManager::glitchDetails() const {
    std::lock_guard lock(statsMutex_);
    std::vector<std::string> out;
    auto bridge = [](const clocksync::ClockBridge& b) {
        const auto st = b.stats();
        return ", bridge underruns " + std::to_string(st.underruns) + " overruns " + std::to_string(st.overruns) +
               " resyncs " + std::to_string(st.resyncs) + " fifo " + std::to_string(static_cast<long long>(st.fifoFrames)) +
               " target " + std::to_string(b.config().targetFrames) + " ratio " + std::to_string(st.ratio).substr(0, 8) +
               " producer " + std::to_string(static_cast<long long>(st.producerRate)) + " Hz" + (st.locked ? " locked" : " unlocked") +
               (st.underruns ? " last underrun: had " + std::to_string(static_cast<long long>(st.lastUnderrunAvailable)) +
                                   " needed " + std::to_string(static_cast<long long>(st.lastUnderrunNeeded)) + " stamp age " +
                                   std::to_string(static_cast<int>(st.lastUnderrunStampAge * 1000)) + " ms"
                             : std::string());
    };
    for (const auto& s : statStreams_) {
        std::string line = s.label + ": device glitches " + std::to_string(s.stream->glitches()) + ", period " +
                           std::to_string(s.stream->periodFrames());
        for (const auto& p : statInputs_)
            if (s.label.size() > 3 && s.label.compare(s.label.size() - 3, 3, " in") == 0 && s.label.rfind(p->id + " ", 0) == 0)
                line += bridge(p->bridge);
        for (const auto& p : statOutputs_)
            if (p->streaming && s.label.compare(s.label.size() - 4, 4, " out") == 0 && s.label.rfind(p->id + " ", 0) == 0)
                line += bridge(p->bridge);
        line += s.stream->diagnostics();
        out.push_back(line);
    }
    out.push_back("closed streams: " + std::to_string(closedGlitches_));
    return out;
}

void DeviceManager::run() {
    using Clock = std::chrono::steady_clock;
    for (;;) {
        {
            std::unique_lock lock(mutex_);
            // the periodic wake-up retries devices that failed to open and notices failed streams
            // (a stream whose device went away fails at once, so it is closed within a second even
            // while a burst of notifications is still settling)
            const auto periodic = Clock::now() + std::chrono::seconds(1);
            for (;;) {
                if (stop_) return;
                if (wake_) break;
                auto until = periodic;
                if (notifyPending_) {
                    const auto due = std::min(lastNotify_ + kSettle, firstNotify_ + kMaxSettle);
                    if (Clock::now() >= due) {
                        notifyPending_ = false;
                        refresh_ = true;
                        break;
                    }
                    until = std::min(until, due);
                }
                if (Clock::now() >= periodic) break;
                cv_.wait_until(lock, until);
            }
            wake_ = false;
        }
        reconcile();
    }
}

StreamConfig DeviceManager::configFor(const std::string& key) const {
    StreamConfig c = config_;
    if (!c.exclusive) return c;
    if (sharedOverride_.count(key)) c.exclusive = false;
    else if (auto it = periodOverride_.find(key); it != periodOverride_.end()) c.blockFrames = std::max(c.blockFrames, it->second);
    return c;
}

int DeviceManager::clockPeriod() const {
    if (!clockKey_.empty())
        if (auto it = streams_.find(clockKey_); it != streams_.end()) return it->second.stream->periodFrames();
    return config_.exclusive ? config_.blockFrames : kSharedPeriod;
}

clocksync::ClockBridge::Config DeviceManager::bridgeConfig(int channels, int devicePeriod, bool virtualDevice) const {
    clocksync::ClockBridge::Config c;
    c.channels = channels;
    // room for one period of each side twice over plus 2 ms; V2 showed USB and virtual devices
    // sometimes stall for tens of ms, --bridge-ms raises the floor for those (virtual cables always
    // get 50 ms)
    const int clock = config_.exclusive ? config_.blockFrames : kSharedPeriod;
    const double floorMs = std::max(options_.bridgeMinMs, virtualDevice ? kVirtualBridgeMs : 0.0);
    const double target = std::max(2.0 * (devicePeriod + std::max(clock, clockPeriod())) + 96.0,
                                   floorMs * kSampleRate / 1000.0);
    c.targetFrames = static_cast<std::size_t>(target);
    c.fifoFrames = nextPow2(std::max<std::size_t>(16384, c.targetFrames * 4));
    c.maxBlockFrames = 8192;
    return c;
}

bool DeviceManager::retryAllowed(const std::string& key) {
    auto it = lastFailure_.find(key);
    return it == lastFailure_.end() || qpcSecondsNow() - it->second >= kRetrySeconds;
}

void DeviceManager::accountClosed(const OpenStream& s) {
    std::lock_guard lock(statsMutex_);
    closedGlitches_ += s.stream->glitches();
    if (s.input) {
        const auto st = s.input->bridge.stats();
        closedGlitches_ += st.underruns + st.overruns;
        std::erase(statInputs_, s.input);
    }
    if (s.output) {
        const auto st = s.output->bridge.stats();
        closedGlitches_ += st.underruns + st.overruns;
        std::erase(statOutputs_, s.output);
    }
    std::erase_if(statStreams_, [&](const StatStream& x) { return x.stream == s.stream.get(); });
}

void DeviceManager::closeStream(const std::string& key) {
    auto it = streams_.find(key);
    if (it == streams_.end()) return;
    it->second.stream->stop();
    if (it->second.input) it->second.input->streaming = false;
    if (it->second.output) it->second.output->streaming = false;
    accountClosed(it->second);
    if (key == clockKey_) clockKey_.clear();
    streams_.erase(it);
}

bool DeviceManager::openInput(const DeviceInfo& d, std::string* error) {
    // the bridge needs the device period, known only once the stream is open: let the callback reach
    // the port through a holder filled in before start()
    auto holder = std::make_shared<std::shared_ptr<InputPort>>();
    auto stream = backend_.openInput(
        d, configFor("in:" + d.id),
        [holder](const float* frames, int count, double time, bool discontinuity) {
            auto& port = *holder;
            if (discontinuity) port->bridge.producerDiscontinuity();
            port->bridge.push(frames, static_cast<std::size_t>(count), time);
        },
        error);
    if (!stream) return false;
    *holder = std::make_shared<InputPort>(d.id, stream->channels(),
                                          bridgeConfig(stream->channels(), stream->periodFrames(), d.virtualCable));
    if (!stream->start(error)) return false;
    (*holder)->streaming = true;
    OpenStream s{std::move(stream), d, *holder, nullptr, false};
    {
        std::lock_guard lock(statsMutex_);
        statStreams_.push_back({s.stream.get(), d.id + " " + d.name + " in"});
        statInputs_.push_back(s.input);
    }
    streams_["in:" + d.id] = std::move(s);
    return true;
}

bool DeviceManager::openOutput(const DeviceInfo& d, bool asClock, std::string* error) {
    // like inputs, the bridge is sized once the stream is open and its period is known (a device that
    // cannot run exclusive falls back to the shared mode period)
    auto holder = std::make_shared<std::shared_ptr<OutputPort>>();
    OutputCallback cb;
    if (asClock) {
        cb = [this, holder](float* out, int count, int channels, double time) {
            engine_.render(holder->get(), out, count, channels, time);
        };
    } else {
        auto scratch = std::make_shared<std::vector<float>>(8192 * 2);
        cb = [holder, scratch](float* out, int count, int channels, double time) {
            auto& port = *holder;
            float* buf = scratch->data();
            int done = 0;
            while (done < count) {
                const int n = std::min(count - done, 8192);
                port->bridge.pull(buf, static_cast<std::size_t>(n), time + done / kSampleRate);
                float* dst = out + static_cast<std::ptrdiff_t>(done) * channels;
                for (int i = 0; i < n; ++i) {
                    if (channels == 1) {
                        dst[i] = (buf[2 * i] + buf[2 * i + 1]) * 0.5f;
                        continue;
                    }
                    dst[i * channels] = buf[2 * i];
                    dst[i * channels + 1] = buf[2 * i + 1];
                    for (int c = 2; c < channels; ++c) dst[i * channels + c] = 0;
                }
                done += n;
            }
        };
    }
    auto stream = backend_.openOutput(d, configFor("out:" + d.id), std::move(cb), error);
    if (!stream) return false;
    auto port = std::make_shared<OutputPort>(d.id, bridgeConfig(2, asClock ? 0 : stream->periodFrames(), d.virtualCable && !asClock));
    *holder = port;
    if (asClock) {
        // only one thread may render the engine: stop the previous clock before starting this one
        if (!clockKey_.empty()) closeStream(clockKey_);
        if (timer_) {
            timer_->stop();
            timer_.reset();
        }
    }
    if (!stream->start(error)) return false;
    port->streaming = !asClock;
    OpenStream s{std::move(stream), d, nullptr, port, asClock};
    {
        std::lock_guard lock(statsMutex_);
        statStreams_.push_back({s.stream.get(), d.id + " " + d.name + (asClock ? " (clock)" : "") + " out"});
        statOutputs_.push_back(port);
    }
    const std::string key = "out:" + d.id;
    streams_[key] = std::move(s);
    if (asClock) clockKey_ = key;
    return true;
}

bool DeviceManager::openProcess(const ProcessInfo& p, std::string* error) {
    const std::string key = "proc:" + lowerExe(p.exe);
    auto holder = std::make_shared<std::shared_ptr<InputPort>>();
    auto stream = backend_.openProcess(
        p,
        [holder](const float* frames, int count, double time, bool discontinuity) {
            auto& port = *holder;
            if (discontinuity) port->bridge.producerDiscontinuity();
            port->bridge.push(frames, static_cast<std::size_t>(count), time);
        },
        error);
    if (!stream) return false;
    DeviceInfo d;
    d.id = processPortKey(p.exe);
    d.name = lowerExe(p.exe);
    d.input = true;
    d.channels = stream->channels();
    d.connected = true;
    *holder = std::make_shared<InputPort>(d.id, stream->channels(), bridgeConfig(stream->channels(), stream->periodFrames()));
    if (!stream->start(error)) return false;
    (*holder)->streaming = true;
    OpenStream s{std::move(stream), d, *holder, nullptr, false, true};
    {
        std::lock_guard lock(statsMutex_);
        statStreams_.push_back({s.stream.get(), d.id + " pid " + std::to_string(p.pid) + " in"});
        statInputs_.push_back(s.input);
    }
    streams_[key] = std::move(s);
    return true;
}

void DeviceManager::reconcileProcesses(const DeviceDemand& demand, std::vector<std::string>& errors) {
    for (const auto& exe : demand.processes) {
        const std::string key = "proc:" + exe;
        if (streams_.count(key) || !retryAllowed(key)) continue;
        const ProcessInfo p = backend_.findProcess(exe);
        if (p.pid == 0) {
            lastFailure_[key] = qpcSecondsNow(); // look again in a few seconds
            continue;
        }
        std::string err;
        if (openProcess(p, &err)) {
            lastFailure_.erase(key);
        } else {
            lastFailure_[key] = qpcSecondsNow();
            errors.push_back(exe + ": " + err);
        }
    }
}

void DeviceManager::trackAvailability(const DeviceDemand& demand, std::vector<Event>& events) {
    std::map<std::string, bool> now;
    std::map<std::string, std::pair<std::string, std::string>> what; // key -> (id, kind)
    auto connected = [&](const std::string& id, bool input) {
        return std::any_of(devices_.begin(), devices_.end(),
                           [&](const DeviceInfo& d) { return d.id == id && d.input == input && d.connected; });
    };
    for (const auto& id : demand.inputs) {
        now["in:" + id] = connected(id, true);
        what["in:" + id] = {id, "input"};
    }
    for (const auto& id : demand.outputs) {
        now["out:" + id] = connected(id, false);
        what["out:" + id] = {id, "output"};
    }
    for (const auto& exe : demand.processes) {
        const auto it = streams_.find("proc:" + exe);
        now["proc:" + exe] = it != streams_.end() && !it->second.stream->failed();
        what["proc:" + exe] = {exe, "process"};
    }
    for (const auto& [key, present] : now) {
        const auto prev = available_.find(key);
        // the first look only records the state: a device that is missing from the start was never lost
        if (prev != available_.end() && prev->second != present) {
            const auto& [id, kind] = what[key];
            const auto name = names_.find(id);
            events.push_back({present ? "device.restored" : "device.lost", id,
                              kind == "process" || name == names_.end() ? id : name->second, kind});
        }
    }
    available_ = std::move(now);
}

void DeviceManager::reconcile() {
    DeviceDemand demand;
    bool refresh = false;
    {
        std::lock_guard lock(mutex_);
        demand = demand_;
        refresh = refresh_;
        refresh_ = false;
        demandChanged_ = false;
    }
    bool anyFailed = false;
    for (auto& [k, s] : streams_) anyFailed = anyFailed || s.stream->failed();
    if (refresh || anyFailed || devices_.empty()) {
        devices_ = backend_.enumerate();
        for (const auto& d : devices_) names_[d.id] = d.name;
    }
    if (refresh || qpcSecondsNow() - processScan_ >= kProcessScanSeconds) {
        processes_ = backend_.enumerateProcesses();
        processScan_ = qpcSecondsNow();
    }

    std::vector<std::string> errors;
    const StreamConfig cfg{demand.mode == "exclusive", demand.blockFrames};
    if (cfg.exclusive != config_.exclusive || cfg.blockFrames != config_.blockFrames) {
        // every stream is opened for the mode and period: reopen them all
        std::vector<std::string> keys;
        for (auto& [k, s] : streams_) keys.push_back(k);
        for (auto& k : keys) closeStream(k);
        if (timer_) {
            timer_->stop();
            timer_.reset();
        }
        lastFailure_.clear();
        periodOverride_.clear();
        sharedOverride_.clear();
        config_ = cfg;
    }

    auto device = [&](const std::string& id, bool input) -> const DeviceInfo* {
        for (const auto& d : devices_)
            if (d.id == id && d.input == input && d.connected) return &d;
        return nullptr;
    };
    auto contains = [](const std::vector<std::string>& v, const std::string& id) {
        return std::find(v.begin(), v.end(), id) != v.end();
    };

    // close what is no longer wanted, gone, or broken
    {
        std::vector<std::string> drop;
        for (auto& [k, s] : streams_) {
            const bool wanted = s.process        ? contains(demand.processes, s.device.name)
                                : s.device.input ? contains(demand.inputs, s.device.id)
                                                 : contains(demand.outputs, s.device.id);
            // a process capture is "present" until it fails (the application exited)
            const bool present = s.process || device(s.device.id, s.device.input) != nullptr;
            if (!wanted || !present || s.stream->failed()) {
                if (const int period = s.stream->suggestedPeriod(); period > 0) {
                    // reopen right away with the period the device uses, or shared if that was tried
                    if (!periodOverride_.count(k)) periodOverride_[k] = period;
                    else sharedOverride_.insert(k);
                } else if (s.stream->failed()) {
                    lastFailure_[k] = qpcSecondsNow();
                }
                drop.push_back(k);
            }
        }
        for (auto& k : drop) closeStream(k);
    }

    // clock: the first usable output in preference order
    std::string clockId;
    for (const auto& id : demand.outputs) {
        const DeviceInfo* d = device(id, false);
        if (!d) continue;
        const std::string key = "out:" + id;
        if (key == clockKey_) {
            clockId = id;
            break;
        }
        if (!retryAllowed(key)) continue;
        // becoming the clock means reopening the stream in clock mode
        if (streams_.count(key)) closeStream(key);
        std::string err;
        if (openOutput(*d, true, &err)) {
            clockId = id;
            lastFailure_.erase(key);
            break;
        }
        lastFailure_[key] = qpcSecondsNow();
        errors.push_back(d->name + ": " + err);
    }
    if (clockId.empty()) {
        if (!clockKey_.empty()) closeStream(clockKey_);
        if (!timer_) {
            timer_ = makeTimerClock(config_.blockFrames, [this](float* out, int count, int channels, double time) {
                engine_.render(nullptr, out, count, channels, time);
            });
            std::string err;
            timer_->start(&err);
        }
    }

    // the other outputs and the inputs
    for (const auto& id : demand.outputs) {
        const std::string key = "out:" + id;
        const DeviceInfo* d = device(id, false);
        if (!d || streams_.count(key) || !retryAllowed(key)) continue;
        std::string err;
        if (openOutput(*d, false, &err)) {
            lastFailure_.erase(key);
        } else {
            lastFailure_[key] = qpcSecondsNow();
            errors.push_back(d->name + ": " + err);
        }
    }
    for (const auto& id : demand.inputs) {
        const std::string key = "in:" + id;
        const DeviceInfo* d = device(id, true);
        if (!d || streams_.count(key) || !retryAllowed(key)) continue;
        std::string err;
        if (openInput(*d, &err)) {
            lastFailure_.erase(key);
        } else {
            lastFailure_[key] = qpcSecondsNow();
            errors.push_back(d->name + ": " + err);
        }
    }

    reconcileProcesses(demand, errors);

    State st;
    trackAvailability(demand, st.events);
    st.devices = devices_;
    st.processes = processes_;
    for (auto& [k, s] : streams_) {
        if (s.input) st.ports.inputs[s.device.id] = s.input;
        if (s.output) st.ports.outputs[s.device.id] = s.output;
    }
    if (clockKey_.empty()) {
        st.clockActive = "timer";
        st.latencyMs = config_.blockFrames * 1000.0 / kSampleRate;
    } else {
        const auto& cs = streams_.at(clockKey_);
        st.clockActive = "device/" + cs.device.id;
        st.latencyMs = cs.stream->latencySeconds() * 1000.0;
    }
    st.errors = std::move(errors);
    for (auto& [k, s] : streams_) {
        if (const int rate = s.stream->deviceRate(); rate != static_cast<int>(kSampleRate))
            st.notes.push_back(s.device.name + ": " + std::to_string(rate) + "Hz で動いているため 48kHz と相互に変換している");
        if (s.stream->sharedFallback())
            st.notes.push_back(s.device.name + ": 排他モードで使える形式がないため共有モードで開いた");
        else if (sharedOverride_.count(k))
            st.notes.push_back(s.device.name + ": 排他モードの周期どおりに動かないため共有モードで開いた");
        else if (auto it = periodOverride_.find(k); it != periodOverride_.end())
            st.notes.push_back(s.device.name + ": 排他モードで周期 " + std::to_string(config_.blockFrames) + " に対応せず、" +
                               std::to_string(s.stream->periodFrames()) + " で開いた");
    }
    if (listener_) listener_(st);
}

} // namespace dc::mixd
