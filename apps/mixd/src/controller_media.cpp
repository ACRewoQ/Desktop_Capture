// The media server link and the BGM players on the engine's control side (docs/spec/protocol.md
// 5.11, 5.12): settings from the tree, status leaves, the relay methods for the screens (answered
// from the link's worker thread) and the players' methods.

#include "controller.hpp"

#include "dc/protocol/profile.hpp"

#include <algorithm>
#include <cstdio>

namespace dc::mixd {

using namespace dc::proto;
using control::CallContext;
using mediaclient::Json;
using mediaclient::Outcome;

namespace {

Result fail(ErrorCode code, std::string message) {
    Result r;
    r.code = code;
    r.message = std::move(message);
    return r;
}

std::optional<std::string> str(const Args& args, const char* key) {
    if (auto it = args.find(key); it != args.end())
        if (auto* v = std::get_if<std::string>(&it->second)) return *v;
    return std::nullopt;
}
std::optional<std::int64_t> num(const Args& args, const char* key) {
    if (auto it = args.find(key); it != args.end())
        if (auto* v = std::get_if<std::int64_t>(&it->second)) return *v;
    return std::nullopt;
}

// A failed request in the terms of the protocol's error codes.
Result outcomeError(const Outcome& o) {
    switch (o.kind) {
        case Outcome::Kind::Unreachable: return fail(ErrorCode::Conflict, "media client not reachable: " + o.message);
        case Outcome::Kind::SignedOut: return fail(ErrorCode::Conflict, "media client is not signed in");
        case Outcome::Kind::NotFound: return fail(ErrorCode::NotFound, "not found on the server");
        case Outcome::Kind::Forbidden: return fail(ErrorCode::Unauthorized, "no permission on the server");
        case Outcome::Kind::Cancelled: return fail(ErrorCode::Conflict, "cancelled");
        default: return fail(ErrorCode::Internal, o.message.empty() ? "media client error" : o.message);
    }
}

Result jsonResult(const Json& j) {
    Result r;
    r.value = j.dump();
    return r;
}

// "/player/3/queue" -> 2 and "queue"; -1 when not a player leaf
int playerOf(const std::string& path, std::string& leaf) {
    int n = 0;
    char rest[32] = {};
    if (std::sscanf(path.c_str(), "/player/%d/%31s", &n, rest) != 2 || n < 1 || n > kPlayers) return -1;
    leaf = rest;
    return n - 1;
}

Player::Repeat repeatOf(const std::string& s) {
    return s == "one" ? Player::Repeat::One : s == "all" ? Player::Repeat::All : Player::Repeat::Off;
}

constexpr std::size_t kThumbMaxBytes = 200 * 1024;
constexpr std::size_t kThumbCacheBytes = 8u * 1024 * 1024;
constexpr std::int64_t kListMax = 200;

} // namespace

void Controller::startMedia() {
    link_ = std::make_unique<MediaServerLink>([this] {
        asio::post(io_, [this] {
            if (!stopped_) scheduleMediaPublish();
        });
    });
    loader_->setLink(link_.get());
    for (int i = 0; i < kPlayers; ++i) {
        playerOutputs_[static_cast<std::size_t>(i)] = std::make_shared<PlayerOutput>();
        players_[static_cast<std::size_t>(i)] =
            std::make_unique<Player>(i + 1, playerOutputs_[static_cast<std::size_t>(i)], link_.get(), [this] {
                asio::post(io_, [this] {
                    if (!stopped_) scheduleMediaPublish();
                });
            });
    }
}

void Controller::applyMediaSettings() {
    const auto& tree = server_.store().tree();
    link_->setMemoryLimitMb(tree.getAs<std::int64_t>("/media_server/memory_limit_mb").value_or(1024));
    link_->configure(tree.getAs<bool>("/media_server/enabled").value_or(false),
                     static_cast<std::uint16_t>(tree.getAs<std::int64_t>("/media_server/port").value_or(mediaclient::kDefaultPort)));
    for (int i = 0; i < kPlayers; ++i)
        for (const char* leaf : {"queue", "repeat", "shuffle"}) applyPlayerSetting(i, leaf);
    publishMedia();
}

void Controller::mediaDelta(const std::string& path) {
    // the tree already has the value; read it on the next pass (several leaves often change together)
    asio::post(io_, [this, path] {
        if (stopped_) return;
        if (path == "/media_server/enabled" || path == "/media_server/port" || path == "/media_server/memory_limit_mb") {
            const auto& tree = server_.store().tree();
            link_->setMemoryLimitMb(tree.getAs<std::int64_t>("/media_server/memory_limit_mb").value_or(1024));
            link_->configure(tree.getAs<bool>("/media_server/enabled").value_or(false),
                             static_cast<std::uint16_t>(
                                 tree.getAs<std::int64_t>("/media_server/port").value_or(mediaclient::kDefaultPort)));
            scheduleMediaPublish();
            return;
        }
        std::string leaf;
        if (const int p = playerOf(path, leaf); p >= 0) applyPlayerSetting(p, leaf);
    });
}

void Controller::applyPlayerSetting(int player, const std::string& leaf) {
    const auto& tree = server_.store().tree();
    const std::string base = "/player/" + std::to_string(player + 1) + "/";
    auto& p = *players_[static_cast<std::size_t>(player)];
    if (leaf == "queue") {
        std::vector<Player::Item> items;
        Player::parseQueue(tree.getAs<std::string>(base + "queue").value_or(""), items);
        p.setQueue(std::move(items));
    } else if (leaf == "repeat") {
        p.setRepeat(repeatOf(tree.getAs<std::string>(base + "repeat").value_or("off")));
    } else if (leaf == "shuffle") {
        p.setShuffle(tree.getAs<bool>(base + "shuffle").value_or(false));
    }
}

void Controller::scheduleMediaPublish() {
    if (mediaPublishPending_) return;
    mediaPublishPending_ = true;
    asio::post(io_, [this] {
        mediaPublishPending_ = false;
        if (!stopped_) publishMedia();
    });
}

// Unchanged values make no delta, so this runs freely (twice a second for the positions).
void Controller::publishMedia() {
    if (!link_) return;
    std::vector<Change> c;
    const auto s = link_->status();
    if (s.state == MediaServerLink::State::Ok && lastLinkState_ != MediaServerLink::State::Ok) {
        // pads that wait for the client load now
        for (int i = 0; i < kSamplerPadCount; ++i) {
            auto& pad = pads_[static_cast<std::size_t>(i)];
            if (!pad.waiting || pad.file.empty()) continue;
            pad.waiting = false;
            pad.serial = ++loadSerial_;
            loader_->load(i, pad.file, pad.serial);
        }
    }
    lastLinkState_ = s.state;
    c.push_back({"/media_server/state", std::string(MediaServerLink::stateName(s.state))});
    c.push_back({"/media_server/user", s.user});
    c.push_back({"/media_server/server", s.server});
    c.push_back({"/media_server/error", s.error});
    c.push_back({"/media_server/memory_used_mb",
                 static_cast<std::int64_t>((mediaclient::MemoryBudget::instance().used() + (1u << 20) - 1) >> 20)});
    for (int i = 0; i < kPlayers; ++i) {
        const auto st = players_[static_cast<std::size_t>(i)]->status();
        const std::string base = "/player/" + std::to_string(i + 1) + "/";
        c.push_back({base + "state", st.state});
        c.push_back({base + "index", std::int64_t{st.index}});
        c.push_back({base + "position_ms", std::max<std::int64_t>(st.positionMs, 0)});
        c.push_back({base + "duration_ms", std::max<std::int64_t>(st.durationMs, 0)});
        c.push_back({base + "title", st.title});
        c.push_back({base + "artist", st.artist});
        c.push_back({base + "error", st.error});
        c.push_back({base + "underruns", static_cast<std::int64_t>(st.underruns)});
    }
    server_.publishNow(c);
}

void Controller::registerMediaMethods() {
    server_.registerMethod("/media_server/check", [this](CallContext&) {
        if (!link_->client()) return fail(ErrorCode::Conflict, "media server link is off");
        link_->checkSoon();
        return Result{};
    });
    for (const char* kind : {"roots", "list", "search", "music", "thumb"})
        server_.registerMethod(std::string("/media_server/") + kind,
                               [this, k = std::string(kind)](CallContext& ctx) { return mediaRelay(ctx, k); });
    for (const char* name : {"play", "pause", "stop", "next", "prev", "seek", "enqueue", "remove", "clear"})
        server_.registerMethod(std::string("/player/#/") + name, [this, n = std::string(name)](CallContext& ctx) {
            std::string leaf;
            const int p = playerOf(ctx.call.method, leaf);
            if (p < 0) return fail(ErrorCode::NotFound, "no such player");
            return playerMethod(ctx, p, n);
        });
}

// The screens' requests to the media client run on the link's worker thread; the answer is sent from
// there. Arguments are checked here first, so bad ones fail at once.
Result Controller::mediaRelay(CallContext& ctx, const std::string& kind) {
    auto client = link_->client();
    if (!client) return fail(ErrorCode::Conflict, "media server link is off");
    const Args& a = ctx.call.args;
    std::string endpoint;
    std::string root, path;
    std::int64_t offset = 0, count = kListMax;
    if (kind == "roots") {
        endpoint = "/roots";
    } else if (kind == "list" || kind == "thumb") {
        root = str(a, "root").value_or("");
        path = str(a, "path").value_or("");
        if (!mediaclient::isValidRoot(root)) return fail(ErrorCode::BadRequest, "bad root");
        if (!mediaclient::isValidPath(path, kind == "list")) return fail(ErrorCode::BadRequest, "bad path");
        if (kind == "list") {
            offset = std::max<std::int64_t>(num(a, "offset").value_or(0), 0);
            count = std::clamp<std::int64_t>(num(a, "count").value_or(kListMax), 1, kListMax);
            endpoint = mediaclient::MediaClient::query("/list", {{"root", root}, {"path", path}});
        } else {
            endpoint = mediaclient::MediaClient::query("/thumb", {{"root", root}, {"path", path}, {"size", "256"}});
        }
    } else if (kind == "search") {
        const auto q = str(a, "q").value_or("");
        if (q.empty()) return fail(ErrorCode::BadRequest, "q is required");
        root = str(a, "root").value_or("");
        if (!root.empty() && !mediaclient::isValidRoot(root)) return fail(ErrorCode::BadRequest, "bad root");
        count = std::clamp<std::int64_t>(num(a, "limit").value_or(kListMax), 1, kListMax);
        std::vector<std::pair<std::string, std::string>> q2{{"q", q}, {"limit", std::to_string(count)}};
        if (!root.empty()) q2.emplace_back("root", root);
        endpoint = mediaclient::MediaClient::query("/search", q2);
    } else { // music
        const auto group = str(a, "group").value_or("");
        if (group != "artist" && group != "album") return fail(ErrorCode::BadRequest, "group must be artist or album");
        std::vector<std::pair<std::string, std::string>> q2{{"group", group}};
        if (auto k = str(a, "key"); k && !k->empty()) q2.emplace_back("key", *k);
        if (auto ar = str(a, "artist"); ar && !ar->empty()) q2.emplace_back("artist", *ar);
        endpoint = mediaclient::MediaClient::query("/library/music", q2);
    }

    auto respond = ctx.defer();
    MediaServerLink* link = link_.get();
    auto thumbs = thumbs_;
    link->post([client = *client, link, respond, kind, endpoint, root, path, offset, count,
                thumbs](const std::atomic<bool>& cancel) {
        if (kind == "thumb") {
            const std::string key = mediaclient::makeLocation(root, path);
            if (auto it = thumbs->entries.find(key); it != thumbs->entries.end()) {
                Result r;
                r.value = it->second;
                respond(r);
                return;
            }
            std::string bytes;
            const auto o = client.getBytes(endpoint, bytes, kThumbMaxBytes, nullptr, &cancel);
            link->report(o);
            if (!o.ok()) {
                respond(outcomeError(o));
                return;
            }
            std::string b64 = base64Encode(bytes);
            thumbs->bytes += b64.size();
            thumbs->order.push_back(key);
            thumbs->entries[key] = b64;
            while (thumbs->bytes > kThumbCacheBytes && !thumbs->order.empty()) {
                auto it = thumbs->entries.find(thumbs->order.front());
                if (it != thumbs->entries.end()) {
                    thumbs->bytes -= it->second.size();
                    thumbs->entries.erase(it);
                }
                thumbs->order.erase(thumbs->order.begin());
            }
            Result r;
            r.value = std::move(b64);
            respond(r);
            return;
        }
        Json j;
        const auto o = client.getJson(endpoint, j, &cancel);
        link->report(o);
        if (!o.ok()) {
            respond(outcomeError(o));
            return;
        }
        if (kind == "roots") {
            Json roots = Json::array();
            for (const auto& r : j["roots"].items())
                if (mediaclient::isValidRoot(r["root"].str())) {
                    Json e = Json::object();
                    e.set("root", Json::string(r["root"].str()));
                    e.set("label", Json::string(r["label"].str(r["root"].str())));
                    roots.push(std::move(e));
                }
            respond(jsonResult(roots));
        } else if (kind == "list") {
            const auto& all = j["items"].items();
            Json slice = Json::array();
            const auto total = static_cast<std::int64_t>(all.size());
            for (std::int64_t i = offset; i < std::min(total, offset + count); ++i) slice.push(all[static_cast<std::size_t>(i)]);
            Json out = Json::object();
            out.set("root", Json::string(root));
            out.set("path", Json::string(path));
            out.set("total", Json::number(static_cast<double>(total)));
            out.set("offset", Json::number(static_cast<double>(offset)));
            out.set("items", mediaclient::compactItems(slice, root, path));
            respond(jsonResult(out));
        } else if (kind == "search") {
            const Json& found = j.isArray() ? j : (j["items"].isArray() ? j["items"] : j["results"]);
            Json slice = Json::array();
            for (std::size_t i = 0; i < found.size() && static_cast<std::int64_t>(i) < count; ++i) slice.push(found[i]);
            Json out = Json::object();
            out.set("items", mediaclient::compactItems(slice, root, ""));
            respond(jsonResult(out));
        } else {
            respond(jsonResult(j)); // music: the client's answer as it is
        }
    });
    return Result{};
}

Result Controller::playerMethod(CallContext& ctx, int player, const std::string& name) {
    auto& p = *players_[static_cast<std::size_t>(player)];
    const Args& a = ctx.call.args;
    const std::string queuePath = "/player/" + std::to_string(player + 1) + "/queue";
    auto currentQueue = [&] {
        std::vector<Player::Item> items;
        Player::parseQueue(server_.store().tree().getAs<std::string>(queuePath).value_or(""), items);
        return items;
    };
    // queue edits go through the tree, so every screen and the profile see them; the delta reaches
    // the player through mediaDelta
    auto storeQueue = [&](const std::vector<Player::Item>& items) {
        server_.publishNow({{queuePath, Player::queueJson(items)}});
        p.setQueue(items); // at once, so a play that follows in the same pass finds the songs
    };
    if (name == "play") {
        const auto index = num(a, "index").value_or(0);
        if (index < 0 || index > kPlayerQueueMax) return fail(ErrorCode::OutOfRange, "bad index");
        p.play(static_cast<int>(index));
    } else if (name == "pause") {
        p.pause();
    } else if (name == "stop") {
        p.stop();
    } else if (name == "next") {
        p.next();
    } else if (name == "prev") {
        p.prev();
    } else if (name == "seek") {
        const auto ms = num(a, "ms");
        if (!ms || *ms < 0) return fail(ErrorCode::BadRequest, "ms is required");
        p.seek(*ms);
    } else if (name == "enqueue") {
        const auto text = str(a, "items").value_or("");
        std::vector<Player::Item> add;
        if (!text.empty() && (text.front() == '[' || text.front() == '{')) {
            if (!Player::parseQueue(text.front() == '{' ? "[" + text + "]" : text, add))
                return fail(ErrorCode::BadRequest, "items is not a JSON list");
        } else if (!text.empty()) {
            Player::Item it;
            it.location = text;
            add.push_back(it);
        }
        if (add.empty()) return fail(ErrorCode::BadRequest, "no songs to add");
        auto items = currentQueue();
        if (items.size() + add.size() > static_cast<std::size_t>(kPlayerQueueMax))
            return fail(ErrorCode::LimitReached, "the queue holds up to 1000 songs");
        const auto at = num(a, "at").value_or(0); // 1-based: before that song; 0 = at the end
        const auto pos = at >= 1 && at <= static_cast<std::int64_t>(items.size()) ? static_cast<std::size_t>(at - 1) : items.size();
        items.insert(items.begin() + static_cast<std::ptrdiff_t>(pos), add.begin(), add.end());
        storeQueue(items);
    } else if (name == "remove") {
        const auto index = num(a, "index").value_or(0);
        auto items = currentQueue();
        if (index < 1 || index > static_cast<std::int64_t>(items.size())) return fail(ErrorCode::OutOfRange, "bad index");
        items.erase(items.begin() + static_cast<std::ptrdiff_t>(index - 1));
        storeQueue(items);
    } else if (name == "clear") {
        p.stop();
        storeQueue({});
    }
    scheduleMediaPublish();
    return Result{};
}

} // namespace dc::mixd
