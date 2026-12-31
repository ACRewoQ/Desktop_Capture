#pragma once

// A stand-in for the media client's local API, for the tests: serves files from memory under the
// four roots, /status, /roots, /list, /search, /thumb and /file (GET, HEAD, Range). Runs its own
// thread on 127.0.0.1 with a free port.

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace dc::mediaclient {

class FakeMediaServer {
public:
    FakeMediaServer();
    ~FakeMediaServer();
    FakeMediaServer(const FakeMediaServer&) = delete;
    FakeMediaServer& operator=(const FakeMediaServer&) = delete;

    std::uint16_t port() const { return port_; }

    // "music", "アルバム/01.mp3" -> bytes. Folders exist implicitly.
    void addFile(const std::string& root, const std::string& path, std::string data, const std::string& metaJson = "{}");
    void setSignedIn(bool v) { signedIn_ = v; }
    // Delay before every answer (timeouts and cancel).
    void setDelayMs(int ms) { delayMs_ = ms; }
    // Close the connection after this many body bytes of a /file answer (0 = never).
    void setCutAfter(std::size_t bytes) { cutAfter_ = bytes; }
    int requests() const { return requests_.load(); }
    int fileRequests() const { return fileRequests_.load(); }

private:
    struct File {
        std::string data;
        std::string meta;
    };
    void run();
    std::string handle(const std::string& request, bool& cut);

    std::mutex mutex_;
    std::map<std::string, std::map<std::string, File>> files_; // root -> path -> file
    std::atomic<bool> signedIn_{true};
    std::atomic<int> delayMs_{0};
    std::atomic<std::size_t> cutAfter_{0};
    std::atomic<int> requests_{0};
    std::atomic<int> fileRequests_{0};
    std::atomic<bool> stop_{false};
    std::uint16_t port_ = 0;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::thread thread_;
};

} // namespace dc::mediaclient
