#pragma once

#include "dc/protocol/codec.hpp"
#include "dc/protocol/meter.hpp"
#include "dc/protocol/param_store.hpp"

#include <asio.hpp>

#include <chrono>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace dc::control {

struct ClientInfo {
    std::uint64_t connectionId = 0;
    std::string name;
    proto::ClientRole role = proto::ClientRole::Local;
    std::string address;
    bool loopback = true;
    std::string clientId; // Hello.client_id
};

// Answer of ControlServer::Options::authorize for a non-loopback client.
struct AuthDecision {
    bool allowed = false;
    std::string message; // why not (sent with the unauthorized error)
    std::string token;   // issued by a successful pairing, returned in Welcome.token
};

class ControlServer;

struct CallContext {
    const proto::Call& call;
    const ClientInfo& client;
    ControlServer& server;

    // A handler that answers later (it waits for another process or a slow request on another thread)
    // calls defer() and keeps the function it returns; what the handler returns is then not sent. The
    // function may be called from any thread, once; the answer is dropped if the client went away.
    // Without a client to answer (callLocal), it does nothing.
    std::function<void(proto::Result)> defer() {
        deferred = true;
        return responder ? responder : [](proto::Result) {};
    }
    bool deferred = false;
    std::function<void(proto::Result)> responder; // set by the server
};

// TCP control server shared by the engine (mixd) and the mock server. Runs entirely on the thread
// that runs the given io_context; only publish(), sendMeters(), broadcastEvent() and stop() may be
// called from other threads.
class ControlServer {
public:
    struct Options {
        std::string bindAddress = "127.0.0.1";
        std::uint16_t port = 0; // 0 = pick a free port (tests)
        std::string serverName = "mixd";
        std::string serverId;
        std::uint64_t sessionId = 0;
        bool allowRemote = false;            // accept any non-loopback client without pairing (development)
        // Pairing check for non-loopback clients (role Remote or Peer; other roles are refused). Called on
        // the network thread with the Hello. Without it, non-loopback clients are refused unless
        // allowRemote is set.
        std::function<AuthDecision(const proto::Hello&, const ClientInfo&)> authorize;
        std::size_t maxRemoteClients = 4;
        std::chrono::milliseconds idleTimeout{15000};
        // Optional log hook: every decoded client message (after Hello) and connection changes.
        std::function<void(const ClientInfo&, const std::string& text)> log;
        // Optional hook: every Delta applied to the store (client Set or engine publish), called on the
        // network thread right after it was broadcast. The engine uses it to follow parameter changes.
        std::function<void(const proto::Delta&)> onDelta;
        // Optional hook: a client finished its Hello (connected = true) or a ready client went away
        // (false). Network thread. The engine uses it to follow capd (role Service).
        std::function<void(const ClientInfo&, bool connected)> onClient;
    };

    // Returns the Result to send. Handlers may call publishNow() to change the tree; those deltas
    // are broadcast before the Result.
    using CallHandler = std::function<proto::Result(CallContext&)>;

    ControlServer(asio::io_context& io, proto::ParamStore& store, Options options);
    ~ControlServer();

    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;

    // Method patterns use "#" for index segments, e.g. "/track/#/fx/add".
    void registerMethod(const std::string& pattern, CallHandler handler);

    void start();
    void stop();

    std::uint16_t port() const { return port_; }
    std::size_t clientCount() const;

    // Network-thread only: closes the connections the predicate selects (after a Bye with the reason).
    void disconnectIf(const std::function<bool(const ClientInfo&)>& which, const std::string& reason);
    // Network-thread only: the ready connections.
    std::vector<ClientInfo> clients() const;

    // Network-thread only: apply an engine-side change and broadcast the delta immediately.
    void publishNow(const std::vector<proto::Change>& changes, const std::vector<std::string>& removed = {},
                    std::uint64_t originId = 0, const std::string& originClient = {});
    void broadcastEventNow(const proto::Event& ev);

    // Network-thread only: a Set or a method call made inside the engine on behalf of a local input
    // (hotkeys, MIDI). Checked exactly like a client's; the deltas are broadcast as usual.
    proto::Result applyLocalSet(const proto::Set& set, const std::string& clientName);
    proto::Result callLocal(const proto::Call& call, const ClientInfo& client);

    // Thread-safe wrappers that post to the network thread.
    void publish(std::vector<proto::Change> changes, std::vector<std::string> removed = {});
    void broadcastEvent(proto::Event ev);
    void sendMeters(proto::MeterPacket packet);

    proto::ParamStore& store() { return store_; }

private:
    class Session;
    friend class Session;

    void accept();
    void onMessage(const std::shared_ptr<Session>& s, proto::Message msg);
    void handleHello(const std::shared_ptr<Session>& s, const proto::Hello& hello);
    void handleCall(const std::shared_ptr<Session>& s, const proto::Call& call);
    void broadcast(const proto::Message& msg);
    void emitDelta(const proto::Delta& delta);
    void removeSession(std::uint64_t id);
    const CallHandler* findHandler(const std::string& method) const;

    asio::io_context& io_;
    proto::ParamStore& store_;
    Options options_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::udp::socket meterSocket_;
    std::uint16_t port_ = 0;
    std::uint64_t nextSessionId_ = 1;
    std::atomic<std::size_t> readyClients_{0};
    std::unordered_map<std::uint64_t, std::shared_ptr<Session>> sessions_;
    std::unordered_map<std::string, CallHandler> handlers_;
};

} // namespace dc::control
