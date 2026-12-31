#include "media_server.hpp"

namespace dc::mixd {

using mediaclient::Outcome;

const char* MediaServerLink::stateName(State s) {
    switch (s) {
        case State::Off: return "off";
        case State::Unreachable: return "unreachable";
        case State::SignedOut: return "signed_out";
        case State::Ok: return "ok";
        case State::Error: return "error";
    }
    return "error";
}

MediaServerLink::MediaServerLink(std::function<void()> onChange) : onChange_(std::move(onChange)) {
    thread_ = std::thread([this] { run(); });
}

MediaServerLink::~MediaServerLink() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    usable_.notify_all();
    thread_.join();
}

void MediaServerLink::configure(bool enabled, std::uint16_t port) {
    bool changed = false;
    {
        std::lock_guard lock(mutex_);
        changed = enabled != enabled_ || port != port_;
        enabled_ = enabled;
        port_ = port;
    }
    if (!changed) return;
    if (!enabled) {
        setStatus({});
        return;
    }
    {
        std::lock_guard lock(mutex_);
        retryInterval_ = std::chrono::seconds(10);
    }
    checkSoon();
}

void MediaServerLink::setMemoryLimitMb(std::int64_t mb) {
    mediaclient::MemoryBudget::instance().setLimit(static_cast<std::uint64_t>(std::max<std::int64_t>(mb, 16)) * 1024 * 1024);
}

std::optional<mediaclient::MediaClient> MediaServerLink::client() const {
    std::lock_guard lock(mutex_);
    if (!enabled_) return std::nullopt;
    return mediaclient::MediaClient(port_);
}

MediaServerLink::Status MediaServerLink::status() const {
    std::lock_guard lock(mutex_);
    return status_;
}

void MediaServerLink::setStatus(Status s) {
    bool changed = false;
    {
        std::lock_guard lock(mutex_);
        if (!enabled_) s = {};
        changed = s.state != status_.state || s.user != status_.user || s.server != status_.server || s.error != status_.error;
        status_ = std::move(s);
        if (status_.state == State::Ok) retryInterval_ = std::chrono::seconds(10);
    }
    if (status().state == State::Ok) usable_.notify_all();
    if (changed && onChange_) onChange_();
}

void MediaServerLink::report(const Outcome& o) {
    if (o.kind == Outcome::Kind::Cancelled || o.kind == Outcome::Kind::NotFound || o.kind == Outcome::Kind::Forbidden)
        return; // about one file, not the client
    Status s = status();
    switch (o.kind) {
        case Outcome::Kind::Ok:
            if (s.state == State::Ok) return;
            checkSoon(); // learn the user and server again
            return;
        case Outcome::Kind::Unreachable: s.state = State::Unreachable; break;
        case Outcome::Kind::SignedOut: s.state = State::SignedOut; break;
        default: s.state = State::Error; break;
    }
    s.error = o.message;
    setStatus(std::move(s));
}

void MediaServerLink::post(std::function<void(const std::atomic<bool>&)> job) {
    {
        std::lock_guard lock(mutex_);
        if (jobs_.size() > 64) jobs_.pop_front(); // a screen that keeps asking: the oldest answers are stale
        jobs_.push_back(std::move(job));
    }
    cv_.notify_all();
}

void MediaServerLink::checkSoon() {
    post([this](const std::atomic<bool>& cancel) { check(cancel); });
}

void MediaServerLink::check(const std::atomic<bool>& cancel) {
    auto c = client();
    if (!c) {
        setStatus({});
        return;
    }
    mediaclient::ClientStatus cs;
    const auto o = c->status(cs, &cancel);
    if (o.kind == Outcome::Kind::Cancelled) return;
    Status s;
    s.user = cs.user;
    s.server = cs.server;
    switch (o.kind) {
        case Outcome::Kind::Ok: s.state = State::Ok; break;
        case Outcome::Kind::Unreachable: s.state = State::Unreachable; break;
        case Outcome::Kind::SignedOut: s.state = State::SignedOut; break;
        default: s.state = State::Error; break;
    }
    if (!o.ok()) s.error = o.message;
    setStatus(std::move(s));
}

bool MediaServerLink::waitUsable(const std::atomic<bool>& cancel, std::chrono::milliseconds maxWait) {
    std::unique_lock lock(mutex_);
    if (status_.state == State::Ok) return true;
    ++waiters_;
    cv_.notify_all();
    const auto until = std::chrono::steady_clock::now() + maxWait;
    while (status_.state != State::Ok && !stop_ && !cancel.load() && std::chrono::steady_clock::now() < until)
        usable_.wait_for(lock, std::chrono::milliseconds(100));
    --waiters_;
    return status_.state == State::Ok;
}

void MediaServerLink::run() {
    std::unique_lock lock(mutex_);
    while (!stop_) {
        if (!jobs_.empty()) {
            auto job = std::move(jobs_.front());
            jobs_.pop_front();
            lock.unlock();
            job(stop_);
            lock.lock();
            continue;
        }
        const auto now = std::chrono::steady_clock::now();
        const bool retry = waiters_ > 0 && enabled_ && status_.state != State::Ok;
        if (retry && now >= nextRetry_) {
            nextRetry_ = now + retryInterval_;
            retryInterval_ = std::min<std::chrono::seconds>(retryInterval_ * 2, std::chrono::minutes(5));
            lock.unlock();
            check(stop_);
            lock.lock();
            continue;
        }
        if (retry) cv_.wait_until(lock, nextRetry_);
        else cv_.wait(lock);
    }
}

} // namespace dc::mixd
