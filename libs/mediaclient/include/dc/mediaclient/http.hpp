#pragma once

// Minimal HTTP/1.1 client for the media client's local API. It only ever talks to 127.0.0.1 (the
// address is fixed here, not taken from the caller), one connection per request, no proxy, no
// cookies and no cache: nothing is written to the disk. Every request has a connect timeout, an idle
// timeout (no bytes for that long) and an optional cancel flag, so a stuck client cannot hold a
// thread for long.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace dc::mediaclient {

struct HttpOptions {
    std::uint16_t port = 47880;
    std::chrono::milliseconds connectTimeout{2000};
    std::chrono::milliseconds idleTimeout{10000};
    std::size_t maxBody = 16 * 1024 * 1024; // larger bodies fail (error "too large")
    const std::atomic<bool>* cancel = nullptr; // set from another thread to give up early
};

struct HttpResponse {
    int status = 0;
    std::map<std::string, std::string> headers; // names in lower case
    std::string body;

    std::string header(const std::string& lowerName) const {
        const auto it = headers.find(lowerName);
        return it == headers.end() ? std::string() : it->second;
    }
};

// method: GET or HEAD. target: "/api/v1/..." (already percent-encoded). False on a transport
// failure (refused, timeout, cancelled, malformed answer); error says which ("refused", "timeout",
// "cancelled", ...). An HTTP error status is not a failure: look at status.
bool httpRequest(const std::string& method, const std::string& target,
                 const std::vector<std::pair<std::string, std::string>>& headers, const HttpOptions& options,
                 HttpResponse& out, std::string* error);

// Percent-encodes UTF-8 for a URL: unreserved characters stay, '/' stays when keepSlash.
std::string urlEncode(const std::string& s, bool keepSlash);

} // namespace dc::mediaclient
