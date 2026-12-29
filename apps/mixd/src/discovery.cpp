#include "discovery.hpp"

#include "dc/protocol/constants.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windns.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <iostream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#else
#include <unistd.h>
#endif

namespace dc::mixd {

#ifdef _WIN32

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// How much Windows' DNS-SD is asked. Every browse and resolve is a request to the DNS Client service
// (Dnscache) and a notification subscription in this process whose callbacks run on the thread pool.
// 2026-12-29 on the main PC, with a new browse every 10 s and a resolve started from inside every browse
// callback, Dnscache stopped answering: ~765 pool threads of mixd waited on it for hours (and as many in
// Dnscache, which kept a core busy). So: few requests, each bounded in time and number, none started
// from inside a callback, and fewer still while Windows gives no answers at all.
constexpr auto kBrowseEvery = 30s;    // Windows' browse never reports a service leaving: browse again
constexpr auto kBrowseOpen = 5s;      // a browse is cancelled after this (answers come within a second)
constexpr auto kResolveEvery = 25s;   // per instance name (a little less than kBrowseEvery)
constexpr auto kResolveTimeout = 15s; // then the resolve is cancelled
constexpr auto kAbandon = 30s;        // no last callback this long after a cancel: stop waiting for it
constexpr auto kForget = 100s;        // a peer not resolved for this long has gone
constexpr std::size_t kMaxResolves = 4;
constexpr int kQuietRounds = 3;       // browses without any answer (not even our own service) before backing off
constexpr auto kMaxInterval = 16min;
constexpr auto kFreeAfter = 2s;       // an operation's memory is freed this long after its last callback
constexpr auto kReportEvery = 10min;
constexpr auto kRegisterWait = 30s;   // a registration Windows has not finished by then is tried again

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(std::size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w) {
    if (!w || !*w) return {};
    const int len = int(wcslen(w));
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    std::string s(std::size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, s.data(), n, nullptr, nullptr);
    return s;
}

// DNS-SD instance labels may hold dots only escaped; keep them plain.
std::string label(std::string s) {
    for (auto& c : s)
        if (c == '.') c = '-';
    if (s.size() > 60) s.resize(60);
    return s.empty() ? "mixd" : s;
}

// DNS names match without regard to ASCII case or a trailing dot.
std::wstring nameKey(const wchar_t* w) {
    std::wstring s = w ? w : L"";
    while (!s.empty() && s.back() == L'.') s.pop_back();
    for (auto& c : s)
        if (c >= L'A' && c <= L'Z') c = wchar_t(c - L'A' + L'a');
    return s;
}

// "YYYY-MM-DD HH:MM:SS LAN discovery: ..." like the controller's health lines
void logLine(const std::string& text) {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
    localtime_s(&tm, &now);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S ", &tm);
    std::cout << buf << "LAN discovery: " << text << std::endl;
}

const wchar_t* kServiceSuffix = L"._dcmix._tcp.local";
const wchar_t* kBrowseName = L"_dcmix._tcp.local";

struct State;

// One browse or resolve. dnsapi keeps the pointer until the operation's last callback, which can come
// late (after a cancel, after stop(), or hours later while Dnscache hangs), so an Op holds only a weak
// reference to the state, and its memory is freed only a while after that last callback. One whose last
// callback never came is left allocated on purpose (a few hundred bytes).
struct Op {
    bool resolve = false;
    std::weak_ptr<State> state;
    std::wstring name, key; // resolve: the instance name and its key
    DNS_SERVICE_BROWSE_REQUEST browseReq{};
    DNS_SERVICE_RESOLVE_REQUEST resolveReq{};
    DNS_SERVICE_CANCEL cancel{};
    Clock::time_point started{}, cancelledAt{}, finishedAt{};
    bool cancelled = false; // State::mutex
    bool finished = false;  // its last callback came (State::mutex)
};

// A registration's request, instance and cancel handle stay valid until its deregistration callback,
// which may come after this engine has gone: they are never freed (once per start, rename or retry).
struct Registration {
    std::weak_ptr<State> state;
    int generation = 0;
    std::wstring name, host;
    PDNS_SERVICE_INSTANCE instance = nullptr;
    DNS_SERVICE_REGISTER_REQUEST req{};
    DNS_SERVICE_CANCEL cancel{};
    std::atomic<bool> deregistering{false}; // later callbacks are the deregistration's
};

struct Entry {
    DiscoveredPeer peer;
    Clock::time_point seen;
};

struct State {
    std::mutex mutex;
    std::condition_variable cv;
    std::string selfId;                                    // our server id: our own answer is dropped by it
    std::set<std::wstring> selfKeys;                       // instance names that resolved to us: not asked again
    std::map<std::wstring, std::wstring> seen;             // instance names from browse answers, not looked at yet
    int answers = 0;                                       // browse callbacks with records in the current browse
    std::map<std::string, Entry> entries;                  // by server id
    std::map<std::wstring, Clock::time_point> lastResolve; // by name key
    std::list<std::unique_ptr<Op>> ops;                    // open and recently finished operations
    bool dirty = false;
    // the current registration: 0 = Windows has not answered yet, 1 = registered, -1 = failed
    int regGeneration = 0;
    int regResult = 0;
    unsigned long regStatus = 0;
    std::wstring regName; // as Windows registered it (it renames on a conflict)
    Clock::time_point regStarted{};
    bool regChanged = false; // regResult changed: the discovery thread logs it

    ~State() {
        // dnsapi may still call back with an operation whose last callback has not come (or has just come)
        const auto now = Clock::now();
        for (auto& op : ops)
            if (!op->finished || now - op->finishedAt < kFreeAfter) (void)op.release();
    }
};

class WinDiscovery : public Discovery {
public:
    WinDiscovery() : st_(std::make_shared<State>()) {}
    ~WinDiscovery() override { stop(); }

    bool start(const Service& self, std::function<void(std::vector<DiscoveredPeer>)> onChange,
               std::string* error) override {
        self_ = self;
        onChange_ = std::move(onChange);
        {
            std::lock_guard lock(st_->mutex);
            st_->selfId = self.id;
        }
        if (!registerService(error)) return false;
        running_ = true;
        thread_ = std::thread([this] { run(); });
        return true;
    }

    void stop() override {
        if (running_.exchange(false)) {
            {
                std::lock_guard lock(st_->mutex);
                st_->cv.notify_all();
            }
            if (thread_.joinable()) thread_.join();
        }
        deregister();
    }

    void rename(const std::string& instance) override {
        std::lock_guard lock(regMutex_);
        if (label(instance) == label(self_.instance)) return;
        self_.instance = instance;
        deregisterLocked();
        registerLocked(nullptr); // a failure is logged and retried by the discovery thread
    }

private:
    bool registerService(std::string* error) {
        std::lock_guard lock(regMutex_);
        return registerLocked(error);
    }

    bool registerLocked(std::string* error) {
        wchar_t host[256]{};
        DWORD hostLen = 256;
        GetComputerNameExW(ComputerNameDnsHostname, host, &hostLen);
        auto* r = new Registration; // never freed once registered, see Registration
        r->state = st_;
        r->name = widen(label(self_.instance)) + kServiceSuffix;
        r->host = std::wstring(host) + L".local";
        const std::wstring proto = std::to_wstring(proto::kProtocolVersion);
        const std::wstring id = widen(self_.id), name = widen(self_.instance);
        PCWSTR keys[] = {L"proto", L"id", L"name"};
        PCWSTR values[] = {proto.c_str(), id.c_str(), name.c_str()};
        r->instance = DnsServiceConstructInstance(r->name.c_str(), r->host.c_str(), nullptr, nullptr, self_.port, 0, 0,
                                                  3, keys, values);
        if (!r->instance) {
            delete r;
            if (error) *error = "DnsServiceConstructInstance failed";
            registrationFailed(ERROR_OUTOFMEMORY);
            return false;
        }
        {
            std::lock_guard lock(st_->mutex);
            st_->selfKeys.clear(); // our name may have changed
            r->generation = ++st_->regGeneration;
            st_->regResult = 0;
            st_->regStarted = Clock::now();
        }
        r->req.Version = DNS_QUERY_REQUEST_VERSION1;
        r->req.InterfaceIndex = 0;
        r->req.pServiceInstance = r->instance;
        r->req.pRegisterCompletionCallback = &WinDiscovery::onRegistered;
        r->req.pQueryContext = r;
        r->req.unicastEnabled = FALSE;
        const DWORD st = DnsServiceRegister(&r->req, &r->cancel);
        if (st != DNS_REQUEST_PENDING) {
            DnsServiceFreeInstance(r->instance);
            delete r;
            if (error) *error = "DnsServiceRegister failed (" + std::to_string(st) + "); Windows 10 1809 or later is required";
            registrationFailed(st);
            return false;
        }
        reg_ = r;
        return true;
    }

    void registrationFailed(unsigned long status) {
        std::lock_guard lock(st_->mutex);
        st_->regResult = -1;
        st_->regStatus = status;
        st_->regChanged = true;
        st_->cv.notify_all();
    }

    // The discovery thread's retry when Windows refused or never finished the registration.
    void reregister() {
        std::lock_guard lock(regMutex_);
        deregisterLocked();
        registerLocked(nullptr);
    }

    void deregister() {
        std::lock_guard lock(regMutex_);
        deregisterLocked();
    }

    void deregisterLocked() {
        if (!reg_) return;
        reg_->deregistering = true;
        DnsServiceDeRegister(&reg_->req, nullptr);
        reg_ = nullptr; // stays allocated: the deregistration callback gets the same context
    }

    static VOID WINAPI onRegistered(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE inst) {
        auto* r = static_cast<Registration*>(ctx);
        if (!r->deregistering)
            if (auto st = r->state.lock()) {
                std::lock_guard lock(st->mutex);
                if (r->generation == st->regGeneration) {
                    st->regResult = status == ERROR_SUCCESS ? 1 : -1;
                    st->regStatus = status;
                    st->regName = status == ERROR_SUCCESS && inst && inst->pszInstanceName ? inst->pszInstanceName : L"";
                    st->regChanged = true;
                    st->cv.notify_all();
                }
            }
        if (inst) DnsServiceFreeInstance(inst);
    }

    // Opens a browse; nullptr when Windows refused it.
    Op* startBrowse() {
        auto op = std::make_unique<Op>();
        op->state = st_;
        op->started = Clock::now();
        op->browseReq.Version = DNS_QUERY_REQUEST_VERSION1;
        op->browseReq.InterfaceIndex = 0;
        op->browseReq.QueryName = kBrowseName;
        op->browseReq.pBrowseCallback = &WinDiscovery::onBrowse;
        op->browseReq.pQueryContext = op.get();
        Op* raw = op.get();
        {
            std::lock_guard lock(st_->mutex);
            st_->ops.push_back(std::move(op));
        }
        if (DnsServiceBrowse(&raw->browseReq, &raw->cancel) == DNS_REQUEST_PENDING) return raw;
        std::lock_guard lock(st_->mutex);
        raw->finished = true; // nothing will call back
        raw->finishedAt = Clock::now() - kFreeAfter;
        return nullptr;
    }

    void startResolve(const std::wstring& key, const std::wstring& name) {
        auto op = std::make_unique<Op>();
        op->resolve = true;
        op->state = st_;
        op->name = name;
        op->key = key;
        op->started = Clock::now();
        op->resolveReq.Version = DNS_QUERY_REQUEST_VERSION1;
        op->resolveReq.InterfaceIndex = 0;
        op->resolveReq.QueryName = op->name.data();
        op->resolveReq.pResolveCompletionCallback = &WinDiscovery::onResolved;
        op->resolveReq.pQueryContext = op.get();
        Op* raw = op.get();
        {
            std::lock_guard lock(st_->mutex);
            st_->ops.push_back(std::move(op));
        }
        if (DnsServiceResolve(&raw->resolveReq, &raw->cancel) == DNS_REQUEST_PENDING) return;
        std::lock_guard lock(st_->mutex);
        raw->finished = true;
        raw->finishedAt = Clock::now() - kFreeAfter;
    }

    // Only notes what was seen: starting a resolve from inside dnsapi's callback (a thread-pool
    // notification of Dnscache) is left to the discovery thread.
    static VOID WINAPI onBrowse(DWORD status, PVOID ctx, PDNS_RECORD records) {
        auto* op = static_cast<Op*>(ctx);
        if (auto st = op->state.lock()) {
            std::lock_guard lock(st->mutex);
            if (status == ERROR_SUCCESS && records) {
                // the browse callback always gets wide records, whatever UNICODE says
                for (auto* r = reinterpret_cast<DNS_RECORDW*>(records); r; r = r->pNext)
                    if (r->wType == DNS_TYPE_PTR && r->Data.PTR.pNameHost)
                        st->seen.emplace(nameKey(r->Data.PTR.pNameHost), r->Data.PTR.pNameHost);
                if (!op->cancelled) ++st->answers;
                st->cv.notify_all();
            } else if (status == ERROR_CANCELLED) { // the one call that follows DnsServiceBrowseCancel
                op->finished = true;
                op->finishedAt = Clock::now();
            }
        }
        if (records) DnsRecordListFree(records, DnsFreeRecordList);
    }

    static VOID WINAPI onResolved(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE inst) {
        auto* op = static_cast<Op*>(ctx);
        if (auto st = op->state.lock()) {
            DiscoveredPeer p;
            if (status == ERROR_SUCCESS && inst && inst->ip4Address) {
                for (DWORD i = 0; i < inst->dwPropertyCount; ++i) {
                    const auto k = narrow(inst->keys[i]);
                    if (k == "id") p.id = narrow(inst->values[i]);
                    else if (k == "name") p.name = narrow(inst->values[i]);
                }
                const auto a = *inst->ip4Address; // network byte order
                const auto* b = reinterpret_cast<const unsigned char*>(&a);
                p.host = std::to_string(b[0]) + "." + std::to_string(b[1]) + "." + std::to_string(b[2]) + "." +
                         std::to_string(b[3]);
                p.port = inst->wPort;
            }
            std::lock_guard lock(st->mutex);
            if (!p.id.empty()) {
                // Our own answer is told by its id, not by its name: two engines on one PC (tests) register
                // the same computer name, and Windows renames the second one.
                if (p.id == st->selfId) {
                    st->selfKeys.insert(op->key);
                } else {
                    auto& e = st->entries[p.id];
                    if (!(e.peer == p)) st->dirty = true;
                    e.peer = std::move(p);
                    e.seen = Clock::now();
                }
            }
            op->finished = true;
            op->finishedAt = Clock::now();
        }
        if (inst) DnsServiceFreeInstance(inst);
    }

    void run() {
        State& st = *st_;
        Op* browse = nullptr; // the open browse
        Clock::duration interval = kBrowseEvery;
        Clock::time_point browseOpened{}, nextBrowse = Clock::now();
        int quiet = 0;
        bool backedOff = false;
        std::size_t timeouts = 0, abandoned = 0; // since the last report
        auto nextReport = Clock::now() + kReportEvery;
        Clock::duration regRetry = kBrowseEvery; // grows while registering keeps failing
        Clock::time_point nextRegister{};        // a retry is due then (zero = none planned)
        auto planRegister = [&](const Clock::time_point now) {
            nextRegister = now + regRetry;
            regRetry = std::min<Clock::duration>(regRetry * 2, kMaxInterval);
        };
        auto seconds = [](Clock::duration d) {
            return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(d).count()) + " s";
        };

        // a round without answers (or a browse Windows refused): browse less often after a few
        auto judge = [&](bool answered) {
            if (answered) {
                quiet = 0;
                interval = kBrowseEvery;
                if (backedOff) {
                    backedOff = false;
                    logLine("Windows answers again; browsing every " + seconds(kBrowseEvery));
                }
            } else if (++quiet >= kQuietRounds) {
                interval = std::min<Clock::duration>(interval * 2, kMaxInterval);
                if (!backedOff) {
                    backedOff = true;
                    logLine("no answers from Windows (DNS Client service) for " + std::to_string(quiet) +
                            " browses, not even this engine's own service; browsing less often (up to every " +
                            std::to_string(std::chrono::duration_cast<std::chrono::minutes>(kMaxInterval).count()) +
                            " min)");
                }
            }
        };

        std::unique_lock lock(st.mutex);
        while (running_) {
            auto now = Clock::now();

            // the registration: say how it went, and try again when Windows refused it or never answered
            if (st.regChanged) {
                st.regChanged = false;
                if (st.regResult > 0) {
                    logLine("this engine is advertised as " + narrow(st.regName.c_str()));
                    regRetry = kBrowseEvery;
                    nextRegister = {};
                    if (quiet > 0) { // Windows works: look again now instead of after a long back-off
                        quiet = 0;
                        interval = kBrowseEvery;
                        if (!browse) nextBrowse = now;
                    }
                } else if (st.regResult < 0 && nextRegister == Clock::time_point{}) {
                    planRegister(now);
                    logLine("Windows did not register this engine (error " + std::to_string(st.regStatus) +
                            "); trying again in " + seconds(nextRegister - now));
                }
            }
            if (st.regResult == 0 && nextRegister == Clock::time_point{} && now - st.regStarted >= kRegisterWait) {
                planRegister(now);
                logLine("Windows has not finished registering this engine after " + seconds(kRegisterWait) +
                        "; trying again in " + seconds(nextRegister - now));
            }
            if (nextRegister != Clock::time_point{} && now >= nextRegister) {
                nextRegister = {};
                lock.unlock();
                reregister(); // regMutex_ before State::mutex, as in rename()
                lock.lock();
                now = Clock::now();
            }

            // the open browse has had its time
            if (browse && now >= browseOpened + kBrowseOpen) {
                const bool answered = st.answers > 0;
                Op* b = browse;
                browse = nullptr;
                b->cancelled = true;
                b->cancelledAt = now;
                lock.unlock();
                DnsServiceBrowseCancel(&b->cancel);
                lock.lock();
                judge(answered);
                nextBrowse = browseOpened + interval;
            }
            // time for the next one
            if (!browse && now >= nextBrowse) {
                st.answers = 0;
                lock.unlock();
                Op* b = startBrowse();
                lock.lock();
                now = Clock::now();
                if (b) {
                    browse = b;
                    browseOpened = now;
                } else {
                    judge(false);
                    nextBrowse = now + interval;
                }
            }

            // resolve the instances that answered, a few at a time
            std::size_t pending = 0;
            std::set<std::wstring> pendingKeys;
            for (const auto& op : st.ops)
                if (op->resolve && !op->finished) {
                    ++pending;
                    pendingKeys.insert(op->key);
                }
            std::vector<std::pair<std::wstring, std::wstring>> toResolve;
            for (auto it = st.seen.begin(); it != st.seen.end();) {
                const auto& [key, name] = *it;
                const auto last = st.lastResolve.find(key);
                if (st.selfKeys.count(key) || pendingKeys.count(key) ||
                    (last != st.lastResolve.end() && now - last->second < kResolveEvery)) {
                    it = st.seen.erase(it);
                    continue;
                }
                if (pending + toResolve.size() >= kMaxResolves) break; // the rest wait for a free place
                st.lastResolve[key] = now;
                toResolve.emplace_back(key, name);
                it = st.seen.erase(it);
            }
            if (!toResolve.empty()) {
                lock.unlock();
                for (const auto& [key, name] : toResolve) startResolve(key, name);
                lock.lock();
            }

            // cancel slow resolves, stop waiting for operations whose cancel never completed, free finished ones
            std::vector<Op*> toCancel;
            for (auto it = st.ops.begin(); it != st.ops.end();) {
                Op& op = **it;
                if (op.finished) {
                    if (now - op.finishedAt >= kFreeAfter) {
                        it = st.ops.erase(it);
                        continue;
                    }
                } else if (op.cancelled) {
                    if (now - op.cancelledAt >= kAbandon) {
                        (void)it->release(); // left allocated: dnsapi may still call back with it
                        it = st.ops.erase(it);
                        ++abandoned;
                        continue;
                    }
                } else if (op.resolve && now - op.started >= kResolveTimeout) {
                    op.cancelled = true;
                    op.cancelledAt = now;
                    toCancel.push_back(&op);
                    ++timeouts;
                }
                ++it;
            }
            if (!toCancel.empty()) {
                lock.unlock();
                for (Op* op : toCancel) DnsServiceResolveCancel(&op->cancel); // freed only by this thread
                lock.lock();
            }

            // forget peers that stopped answering, and old resolve times
            for (auto it = st.entries.begin(); it != st.entries.end();) {
                if (now - it->second.seen > kForget) {
                    it = st.entries.erase(it);
                    st.dirty = true;
                } else {
                    ++it;
                }
            }
            for (auto it = st.lastResolve.begin(); it != st.lastResolve.end();)
                it = now - it->second > kReportEvery ? st.lastResolve.erase(it) : std::next(it);
            if (st.dirty) {
                st.dirty = false;
                std::vector<DiscoveredPeer> list;
                for (const auto& [id, e] : st.entries) list.push_back(e.peer);
                lock.unlock();
                if (onChange_) onChange_(std::move(list));
                lock.lock();
            }

            if (now >= nextReport) {
                if (timeouts || abandoned)
                    logLine(std::to_string(timeouts) + " resolves cancelled after " +
                            std::to_string(std::chrono::duration_cast<std::chrono::seconds>(kResolveTimeout).count()) +
                            " s, " + std::to_string(abandoned) + " requests Windows never finished (last " +
                            std::to_string(std::chrono::duration_cast<std::chrono::minutes>(kReportEvery).count()) + " min)");
                timeouts = abandoned = 0;
                nextReport = now + kReportEvery;
            }
            st.cv.wait_for(lock, 500ms);
        }

        // stopping: cancel what is still open (a late callback finds the state gone, see Op)
        std::vector<Op*> open;
        for (auto& op : st.ops)
            if (!op->finished && !op->cancelled) {
                op->cancelled = true;
                op->cancelledAt = Clock::now();
                open.push_back(op.get());
            }
        lock.unlock();
        for (Op* op : open) {
            if (op->resolve) DnsServiceResolveCancel(&op->cancel);
            else DnsServiceBrowseCancel(&op->cancel);
        }
    }

    Service self_;
    std::function<void(std::vector<DiscoveredPeer>)> onChange_;
    std::mutex regMutex_;
    Registration* reg_ = nullptr; // the current registration (regMutex_)
    std::shared_ptr<State> st_;
    std::atomic<bool> running_{false};
    std::thread thread_;
};

} // namespace

std::unique_ptr<Discovery> makeDiscovery() { return std::make_unique<WinDiscovery>(); }

std::string computerName() {
    wchar_t buf[256]{};
    DWORD n = 256;
    if (!GetComputerNameExW(ComputerNameDnsHostname, buf, &n)) return "mixd";
    return narrow(buf);
}

#else

std::unique_ptr<Discovery> makeDiscovery() { return nullptr; }

std::string computerName() {
    char buf[256]{};
    if (gethostname(buf, sizeof buf - 1) != 0) return "mixd";
    return buf;
}

#endif

} // namespace dc::mixd
