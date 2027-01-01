#pragma once

// The media client's local API (docs/spec/media-client.md; the client relays its server's folders and
// files on 127.0.0.1:<port>/api/v1). Settings keep server files as locations "server:<root>/<path>"
// instead of URLs, so a port change does not break profiles.
//
// Everything here blocks the calling thread (bounded by the timeouts) and keeps data in memory only.

#include "dc/mediaclient/http.hpp"
#include "dc/mediaclient/json.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace dc::mediaclient {

inline constexpr const char* kLocationPrefix = "server:";
inline constexpr std::uint16_t kDefaultPort = 47880;

struct ServerLocation {
    std::string root; // music / video / photo / files
    std::string path; // relative, '/'-separated, never empty for a file
};

bool isValidRoot(const std::string& root);
// Relative '/'-separated path whose segments are not empty, "." or ".." and contain no '\'. Empty is
// valid only when allowEmpty (a root itself).
bool isValidPath(const std::string& path, bool allowEmpty);
bool isServerLocation(const std::string& s); // starts with "server:"
std::optional<ServerLocation> parseLocation(const std::string& s);
std::string makeLocation(const std::string& root, const std::string& path);
// The last path segment ("01.mp3"), for display.
std::string locationFileName(const std::string& s);

// What a request ended with, in the terms of /media_server/state.
struct Outcome {
    enum class Kind { Ok, Unreachable, SignedOut, NotFound, Forbidden, Error, Cancelled };
    Kind kind = Kind::Ok;
    int status = 0;      // HTTP status (0 = no answer)
    std::string message; // short English detail for logs and error leaves
    bool ok() const { return kind == Kind::Ok; }
};

struct ClientStatus {
    bool signedIn = false;
    std::string user;
    std::string server;
    std::string version;
    int apiVersion = 0;
};

class MediaClient {
public:
    explicit MediaClient(std::uint16_t port = kDefaultPort) : port_(port) {}

    std::uint16_t port() const { return port_; }

    Outcome status(ClientStatus& out, const std::atomic<bool>* cancel = nullptr) const;
    // GET a JSON endpoint below /api/v1 ("/list?root=music&path=..."; the query already encoded).
    Outcome getJson(const std::string& endpoint, Json& out, const std::atomic<bool>* cancel = nullptr) const;
    // GET a small binary endpoint (thumbnails). Bodies above maxBytes fail.
    Outcome getBytes(const std::string& endpoint, std::string& out, std::size_t maxBytes, std::string* contentType,
                     const std::atomic<bool>* cancel = nullptr) const;
    // HEAD /file/...: the size in bytes.
    Outcome fileSize(const ServerLocation& loc, std::uint64_t& size, const std::atomic<bool>* cancel = nullptr) const;
    // GET /file/... with Range: [offset, offset + length). out gets what the server sent (shorter at the end).
    Outcome fileRange(const ServerLocation& loc, std::uint64_t offset, std::size_t length, std::string& out,
                      const std::atomic<bool>* cancel = nullptr) const;

    // "/api/v1/file/music/%E3%82%A2/01.mp3"
    static std::string fileTarget(const ServerLocation& loc);
    // "/list?root=music&path=..." helpers
    static std::string query(const std::string& endpoint, const std::vector<std::pair<std::string, std::string>>& args);

private:
    Outcome request(const std::string& method, const std::string& target,
                    const std::vector<std::pair<std::string, std::string>>& headers, std::size_t maxBody,
                    std::chrono::milliseconds idle, HttpResponse& resp, const std::atomic<bool>* cancel) const;

    std::uint16_t port_;
};

// The fields the engine relays from a /list or /search answer, nothing else (design: names, kind,
// size, date, title, artist, album, duration, width, height, thumbnail). Entries keep their order.
// `base` is the listed folder ("" for search answers, whose items carry their own path).
Json compactItems(const Json& items, const std::string& root, const std::string& base);

// Memory that server files may use in this process (/media_server/memory_limit_mb). Readers reserve
// before they allocate and give it back when they free.
class MemoryBudget {
public:
    static MemoryBudget& instance();
    void setLimit(std::uint64_t bytes) { limit_.store(bytes); }
    std::uint64_t limit() const { return limit_.load(); }
    std::uint64_t used() const { return used_.load(); }
    bool reserve(std::uint64_t bytes);
    void release(std::uint64_t bytes);

private:
    std::atomic<std::uint64_t> limit_{1024ull * 1024 * 1024};
    std::atomic<std::uint64_t> used_{0};
};

// RAII share of the budget.
class MemoryLease {
public:
    MemoryLease() = default;
    ~MemoryLease() { reset(); }
    MemoryLease(const MemoryLease&) = delete;
    MemoryLease& operator=(const MemoryLease&) = delete;
    MemoryLease(MemoryLease&& o) noexcept : bytes_(o.bytes_) { o.bytes_ = 0; }
    MemoryLease& operator=(MemoryLease&& o) noexcept {
        if (this != &o) {
            reset();
            bytes_ = o.bytes_;
            o.bytes_ = 0;
        }
        return *this;
    }
    bool grow(std::uint64_t bytes);
    void reset();
    std::uint64_t bytes() const { return bytes_; }

private:
    std::uint64_t bytes_ = 0;
};

} // namespace dc::mediaclient
