#pragma once

// The engine's link to the media client (/media_server/*, docs/spec/protocol.md 5.11): the settings
// (enabled, port, memory limit), the client's state as the last request saw it, and one worker thread
// for the requests made on behalf of the screens (listings, search, thumbnails), whose answers go back
// to the network thread. No polling: the state is checked when a screen asks, when the settings
// change, and while something waits for the client (the players, pads), backing off from 10 s to 5 min.

#include "dc/mediaclient/media_client.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace dc::mixd {

class MediaServerLink {
public:
    enum class State { Off, Unreachable, SignedOut, Ok, Error };
    static const char* stateName(State s);

    struct Status {
        State state = State::Off;
        std::string user;
        std::string server;
        std::string error;
    };

    // onChange runs on the worker thread or the calling thread whenever status() changed; the owner
    // posts it to its own thread.
    explicit MediaServerLink(std::function<void()> onChange);
    ~MediaServerLink();
    MediaServerLink(const MediaServerLink&) = delete;
    MediaServerLink& operator=(const MediaServerLink&) = delete;

    void configure(bool enabled, std::uint16_t port);
    void setMemoryLimitMb(std::int64_t mb);
    // A client to talk to, or nothing while the link is off.
    std::optional<mediaclient::MediaClient> client() const;
    Status status() const;
    bool usable() const { return status().state == State::Ok; }

    // Every request's outcome tells the state (a 503 means signed out, a refused connection that the
    // client is not running, ...). Cancelled requests say nothing.
    void report(const mediaclient::Outcome& o);

    // Runs job on the worker thread (one at a time, in order). cancel is set when the link stops.
    void post(std::function<void(const std::atomic<bool>& cancel)> job);
    // Checks /status now (on the worker thread).
    void checkSoon();

    // Something waits for the client to become usable: while any waiter is registered and the state is
    // not ok, the worker checks again with a growing interval. Blocks up to maxWait (or until cancel);
    // true when the client is usable.
    bool waitUsable(const std::atomic<bool>& cancel, std::chrono::milliseconds maxWait);

private:
    void run();
    void check(const std::atomic<bool>& cancel);
    void setStatus(Status s);

    std::function<void()> onChange_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;      // worker: jobs, stop, retry
    std::condition_variable usable_;  // waiters
    bool enabled_ = false;
    std::uint16_t port_ = mediaclient::kDefaultPort;
    Status status_;
    std::deque<std::function<void(const std::atomic<bool>&)>> jobs_;
    int waiters_ = 0;
    std::chrono::steady_clock::time_point nextRetry_{};
    std::chrono::seconds retryInterval_{10};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

} // namespace dc::mixd
