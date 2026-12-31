#include "dc/mediaclient/media_client.hpp"

#include <cmath>
#include <cstdlib>

namespace dc::mediaclient {

namespace {

const std::chrono::milliseconds kListIdle{10000};
const std::chrono::milliseconds kFileIdle{30000};

Outcome fromTransport(const std::string& error) {
    Outcome o;
    if (error == "cancelled") o.kind = Outcome::Kind::Cancelled;
    else if (error == "refused" || error.rfind("connect", 0) == 0) o.kind = Outcome::Kind::Unreachable;
    else o.kind = Outcome::Kind::Error;
    // a connect timeout means nobody listens either
    if (error == "timeout") o.kind = Outcome::Kind::Error;
    o.message = error;
    return o;
}

Outcome fromStatus(const HttpResponse& r) {
    Outcome o;
    o.status = r.status;
    if (r.status >= 200 && r.status < 300) return o;
    std::string code, detail;
    if (auto j = parseJson(r.body)) {
        code = (*j)["error"].str();
        detail = (*j)["detail"].str();
    }
    switch (r.status) {
        case 503: o.kind = Outcome::Kind::SignedOut; break;
        case 404: o.kind = Outcome::Kind::NotFound; break;
        case 403: o.kind = Outcome::Kind::Forbidden; break;
        default: o.kind = Outcome::Kind::Error; break;
    }
    o.message = "HTTP " + std::to_string(r.status) + (code.empty() ? "" : " " + code);
    return o;
}

bool validSegment(const std::string& seg) {
    return !seg.empty() && seg != "." && seg != ".." && seg.find('\\') == std::string::npos &&
           seg.find('\0') == std::string::npos;
}

} // namespace

bool isValidRoot(const std::string& root) {
    return root == "music" || root == "video" || root == "photo" || root == "files";
}

bool isValidPath(const std::string& path, bool allowEmpty) {
    if (path.empty()) return allowEmpty;
    std::size_t start = 0;
    while (true) {
        const auto end = path.find('/', start);
        if (!validSegment(path.substr(start, end == std::string::npos ? std::string::npos : end - start))) return false;
        if (end == std::string::npos) return true;
        start = end + 1;
    }
}

bool isServerLocation(const std::string& s) { return s.rfind(kLocationPrefix, 0) == 0; }

std::optional<ServerLocation> parseLocation(const std::string& s) {
    if (!isServerLocation(s)) return std::nullopt;
    const std::string rest = s.substr(7);
    const auto slash = rest.find('/');
    if (slash == std::string::npos) return std::nullopt;
    ServerLocation loc{rest.substr(0, slash), rest.substr(slash + 1)};
    if (!isValidRoot(loc.root) || !isValidPath(loc.path, false)) return std::nullopt;
    return loc;
}

std::string makeLocation(const std::string& root, const std::string& path) {
    return std::string(kLocationPrefix) + root + "/" + path;
}

std::string locationFileName(const std::string& s) {
    const auto slash = s.find_last_of("/\\:");
    return slash == std::string::npos ? s : s.substr(slash + 1);
}

std::string MediaClient::fileTarget(const ServerLocation& loc) {
    return "/api/v1/file/" + loc.root + "/" + urlEncode(loc.path, true);
}

std::string MediaClient::query(const std::string& endpoint, const std::vector<std::pair<std::string, std::string>>& args) {
    std::string q = endpoint;
    char sep = '?';
    for (const auto& [k, v] : args) {
        q += sep;
        q += k + "=" + urlEncode(v, false);
        sep = '&';
    }
    return q;
}

Outcome MediaClient::request(const std::string& method, const std::string& target,
                             const std::vector<std::pair<std::string, std::string>>& headers, std::size_t maxBody,
                             std::chrono::milliseconds idle, HttpResponse& resp,
                             const std::atomic<bool>* cancel) const {
    HttpOptions o;
    o.port = port_;
    o.idleTimeout = idle;
    o.maxBody = maxBody;
    o.cancel = cancel;
    std::string error;
    if (!httpRequest(method, target, headers, o, resp, &error)) return fromTransport(error);
    return fromStatus(resp);
}

Outcome MediaClient::status(ClientStatus& out, const std::atomic<bool>* cancel) const {
    Json j;
    auto o = getJson("/status", j, cancel);
    if (!o.ok()) return o;
    if (j["app"].str() != "media-client") {
        o.kind = Outcome::Kind::Error;
        o.message = "not the media client";
        return o;
    }
    out.signedIn = j["signed_in"].flag();
    out.user = j["user"].str();
    out.server = j["server"].str();
    out.version = j["version"].str();
    out.apiVersion = static_cast<int>(j["api_version"].num());
    if (out.apiVersion != 1) {
        o.kind = Outcome::Kind::Error;
        o.message = "unsupported api_version " + std::to_string(out.apiVersion);
        return o;
    }
    if (!out.signedIn) {
        o.kind = Outcome::Kind::SignedOut;
        o.message = "signed out";
    }
    return o;
}

Outcome MediaClient::getJson(const std::string& endpoint, Json& out, const std::atomic<bool>* cancel) const {
    HttpResponse r;
    auto o = request("GET", "/api/v1" + endpoint, {{"Accept", "application/json"}}, 8 * 1024 * 1024, kListIdle, r, cancel);
    if (!o.ok()) return o;
    std::string err;
    auto j = parseJson(r.body, &err);
    if (!j) {
        o.kind = Outcome::Kind::Error;
        o.message = "bad JSON: " + err;
        return o;
    }
    out = std::move(*j);
    return o;
}

Outcome MediaClient::getBytes(const std::string& endpoint, std::string& out, std::size_t maxBytes,
                              std::string* contentType, const std::atomic<bool>* cancel) const {
    HttpResponse r;
    auto o = request("GET", "/api/v1" + endpoint, {}, maxBytes, kListIdle, r, cancel);
    if (!o.ok()) return o;
    if (contentType) *contentType = r.header("content-type");
    out = std::move(r.body);
    return o;
}

Outcome MediaClient::fileSize(const ServerLocation& loc, std::uint64_t& size, const std::atomic<bool>* cancel) const {
    HttpResponse r;
    auto o = request("HEAD", fileTarget(loc), {}, 0, kListIdle, r, cancel);
    if (!o.ok()) return o;
    const auto cl = r.header("content-length");
    if (cl.empty()) {
        o.kind = Outcome::Kind::Error;
        o.message = "no Content-Length";
        return o;
    }
    size = std::strtoull(cl.c_str(), nullptr, 10);
    return o;
}

Outcome MediaClient::fileRange(const ServerLocation& loc, std::uint64_t offset, std::size_t length, std::string& out,
                               const std::atomic<bool>* cancel) const {
    out.clear();
    if (length == 0) return {};
    HttpResponse r;
    const std::string range = "bytes=" + std::to_string(offset) + "-" + std::to_string(offset + length - 1);
    auto o = request("GET", fileTarget(loc), {{"Range", range}}, length + 1024, kFileIdle, r, cancel);
    if (!o.ok()) return o;
    if (r.status == 200) {
        // a server without ranges sends the whole file: only acceptable from the start
        if (offset != 0) {
            o.kind = Outcome::Kind::Error;
            o.message = "the server ignored Range";
            return o;
        }
        if (r.body.size() > length) r.body.resize(length);
    } else if (r.status != 206) {
        o.kind = Outcome::Kind::Error;
        o.message = "unexpected HTTP " + std::to_string(r.status);
        return o;
    }
    if (r.body.size() > length) r.body.resize(length);
    out = std::move(r.body);
    return o;
}

Json compactItems(const Json& items, const std::string& root, const std::string& base) {
    Json out = Json::array();
    for (const auto& it : items.items()) {
        const std::string name = it["name"].str();
        if (name.empty() || name.find('/') != std::string::npos) continue;
        std::string path = it["path"].str();
        if (path.empty()) path = base.empty() ? name : base + "/" + name;
        const std::string itemRoot = it["root"].str(root);
        if (!isValidRoot(itemRoot) || !isValidPath(path, false)) continue;
        const bool folder = it["type"].str() == "folder";
        Json e = Json::object();
        e.set("name", Json::string(name));
        e.set("folder", Json::boolean(folder));
        e.set("root", Json::string(itemRoot));
        e.set("path", Json::string(path));
        if (!folder) {
            e.set("location", Json::string(makeLocation(itemRoot, path)));
            if (it["size"].isNumber()) e.set("size", Json::number(it["size"].num()));
        }
        if (it["modified"].isString()) e.set("modified", Json::string(it["modified"].str()));
        if (it["has_thumb"].flag()) e.set("thumb", Json::boolean(true));
        const Json& meta = it["meta"];
        if (meta.isObject()) {
            for (const char* key : {"title", "artist", "album"})
                if (meta[key].isString()) e.set(key, Json::string(meta[key].str()));
            if (meta["duration"].isNumber()) e.set("duration_ms", Json::number(std::floor(meta["duration"].num() * 1000)));
            for (const char* key : {"width", "height"})
                if (meta[key].isNumber()) e.set(key, Json::number(meta[key].num()));
        }
        out.push(std::move(e));
    }
    return out;
}

MemoryBudget& MemoryBudget::instance() {
    static MemoryBudget b;
    return b;
}

bool MemoryBudget::reserve(std::uint64_t bytes) {
    auto cur = used_.load();
    while (true) {
        if (cur + bytes > limit_.load()) return false;
        if (used_.compare_exchange_weak(cur, cur + bytes)) return true;
    }
}

void MemoryBudget::release(std::uint64_t bytes) { used_.fetch_sub(bytes); }

bool MemoryLease::grow(std::uint64_t bytes) {
    if (!MemoryBudget::instance().reserve(bytes)) return false;
    bytes_ += bytes;
    return true;
}

void MemoryLease::reset() {
    if (bytes_) MemoryBudget::instance().release(bytes_);
    bytes_ = 0;
}

} // namespace dc::mediaclient
