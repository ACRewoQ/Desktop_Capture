#include "dc/mediaclient/fake_server.hpp"

#include "dc/mediaclient/http.hpp"
#include "dc/mediaclient/json.hpp"

#include <asio.hpp>

#include <array>
#include <chrono>
#include <cstdlib>
#include <set>

namespace dc::mediaclient {

using asio::ip::tcp;

struct FakeMediaServer::Impl {
    asio::io_context io;
    tcp::acceptor acceptor{io};
};

namespace {

std::string urlDecode(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            out += static_cast<char>(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

std::map<std::string, std::string> parseQuery(const std::string& q) {
    std::map<std::string, std::string> m;
    std::size_t start = 0;
    while (start < q.size()) {
        auto end = q.find('&', start);
        if (end == std::string::npos) end = q.size();
        const auto part = q.substr(start, end - start);
        const auto eq = part.find('=');
        if (eq != std::string::npos) m[part.substr(0, eq)] = urlDecode(part.substr(eq + 1));
        start = end + 1;
    }
    return m;
}

std::string answer(int status, const std::string& type, const std::string& body, bool head = false,
                   const std::string& extra = {}) {
    const char* reason = status == 200 ? "OK" : status == 206 ? "Partial Content" : status == 404 ? "Not Found" : "Error";
    std::string r = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nContent-Type: " + type +
                    "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n" + extra + "\r\n";
    if (!head) r += body;
    return r;
}

std::string jsonError(int status, const std::string& code) {
    return answer(status, "application/json", "{\"error\":\"" + code + "\",\"detail\":\"x\"}");
}

} // namespace

FakeMediaServer::FakeMediaServer() : impl_(std::make_unique<Impl>()) {
    tcp::endpoint ep(asio::ip::make_address_v4("127.0.0.1"), 0);
    impl_->acceptor.open(ep.protocol());
    impl_->acceptor.bind(ep);
    impl_->acceptor.listen();
    port_ = impl_->acceptor.local_endpoint().port();
    impl_->acceptor.non_blocking(true);
    thread_ = std::thread([this] { run(); });
}

FakeMediaServer::~FakeMediaServer() {
    stop_ = true;
    thread_.join();
}

void FakeMediaServer::addFile(const std::string& root, const std::string& path, std::string data, const std::string& metaJson) {
    std::lock_guard lock(mutex_);
    files_[root][path] = {std::move(data), metaJson};
}

void FakeMediaServer::run() {
    while (!stop_) {
        asio::error_code ec;
        tcp::socket s(impl_->io);
        impl_->acceptor.accept(s, ec);
        if (ec) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        s.non_blocking(false);
        std::string req;
        std::array<char, 4096> buf{};
        while (req.find("\r\n\r\n") == std::string::npos) {
            const auto n = s.read_some(asio::buffer(buf), ec);
            if (ec) break;
            req.append(buf.data(), n);
        }
        if (ec) continue;
        ++requests_;
        if (const int d = delayMs_.load(); d > 0) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(d);
            while (!stop_ && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        bool cut = false;
        const std::string out = handle(req, cut);
        if (cut) {
            const auto headerEnd = out.find("\r\n\r\n") + 4;
            asio::write(s, asio::buffer(out.data(), std::min(out.size(), headerEnd + cutAfter_.load())), ec);
        } else {
            asio::write(s, asio::buffer(out), ec);
        }
        s.shutdown(tcp::socket::shutdown_both, ec);
    }
}

std::string FakeMediaServer::handle(const std::string& request, bool& cut) {
    const auto lineEnd = request.find("\r\n");
    const std::string line = request.substr(0, lineEnd);
    const auto sp1 = line.find(' ');
    const auto sp2 = line.find(' ', sp1 + 1);
    const std::string method = line.substr(0, sp1);
    const std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    const bool head = method == "HEAD";
    if (request.find("\r\nHost: 127.0.0.1") == std::string::npos) return jsonError(403, "forbidden_host");
    const std::string prefix = "/api/v1";
    if (target.rfind(prefix, 0) != 0) return jsonError(404, "not_found");
    const auto qpos = target.find('?');
    const std::string path = target.substr(prefix.size(), qpos == std::string::npos ? std::string::npos : qpos - prefix.size());
    const auto q = parseQuery(qpos == std::string::npos ? "" : target.substr(qpos + 1));

    if (path == "/status")
        return answer(200, "application/json",
                      std::string("{\"app\":\"media-client\",\"version\":\"1.4.0\",\"api_version\":1,\"signed_in\":") +
                          (signedIn_ ? "true" : "false") + ",\"user\":\"reo\",\"server\":\"fake:8443\"}");
    if (path == "/roots")
        return answer(200, "application/json",
                      "{\"roots\":[{\"root\":\"music\",\"label\":\"音楽\"},{\"root\":\"video\",\"label\":\"動画\"},"
                      "{\"root\":\"photo\",\"label\":\"写真\"},{\"root\":\"files\",\"label\":\"ファイル\"}]}");
    if (!signedIn_) return jsonError(503, "signed_out");

    std::lock_guard lock(mutex_);
    if (path == "/list") {
        const auto root = q.count("root") ? q.at("root") : "";
        const auto dir = q.count("path") ? q.at("path") : "";
        if (!files_.count(root)) return jsonError(404, "not_found");
        Json items = Json::array();
        std::set<std::string> folders;
        for (const auto& [p, f] : files_[root]) {
            if (!dir.empty() && p.rfind(dir + "/", 0) != 0) continue;
            const std::string rest = dir.empty() ? p : p.substr(dir.size() + 1);
            const auto slash = rest.find('/');
            if (slash != std::string::npos) {
                folders.insert(rest.substr(0, slash));
                continue;
            }
            Json e = Json::object();
            e.set("name", Json::string(rest));
            e.set("type", Json::string("file"));
            e.set("size", Json::number(static_cast<double>(f.data.size())));
            e.set("modified", Json::string("2026-12-31T00:00:00Z"));
            e.set("has_thumb", Json::boolean(true));
            if (auto m = parseJson(f.meta)) e.set("meta", *m);
            e.set("secret_field", Json::string("not relayed"));
            items.push(std::move(e));
        }
        Json out = Json::object();
        Json folderItems = Json::array();
        for (const auto& name : folders) {
            Json e = Json::object();
            e.set("name", Json::string(name));
            e.set("type", Json::string("folder"));
            folderItems.push(std::move(e));
        }
        for (const auto& e : items.items()) folderItems.push(e);
        if (!dir.empty() && folderItems.size() == 0) return jsonError(404, "not_found"); // no such folder
        out.set("root", Json::string(root));
        out.set("path", Json::string(dir));
        out.set("items", folderItems);
        return answer(200, "application/json", out.dump());
    }
    if (path == "/search") {
        const auto needle = q.count("q") ? q.at("q") : "";
        Json items = Json::array();
        for (const auto& [root, files] : files_)
            for (const auto& [p, f] : files)
                if (!needle.empty() && p.find(needle) != std::string::npos) {
                    Json e = Json::object();
                    const auto slash = p.rfind('/');
                    e.set("root", Json::string(root));
                    e.set("path", Json::string(p));
                    e.set("name", Json::string(slash == std::string::npos ? p : p.substr(slash + 1)));
                    e.set("type", Json::string("file"));
                    e.set("size", Json::number(static_cast<double>(f.data.size())));
                    items.push(std::move(e));
                }
        Json out = Json::object();
        out.set("items", items);
        return answer(200, "application/json", out.dump());
    }
    if (path == "/thumb") {
        const auto root = q.count("root") ? q.at("root") : "";
        const auto p = q.count("path") ? q.at("path") : "";
        if (!files_.count(root) || !files_[root].count(p)) return jsonError(404, "not_found");
        return answer(200, "image/jpeg", std::string("\xFF\xD8\xFF\xE0thumb-of-") + p);
    }
    if (path.rfind("/file/", 0) == 0) {
        ++fileRequests_;
        const std::string rest = urlDecode(path.substr(6));
        const auto slash = rest.find('/');
        if (slash == std::string::npos) return jsonError(400, "bad_request");
        const std::string root = rest.substr(0, slash), p = rest.substr(slash + 1);
        if (!files_.count(root) || !files_[root].count(p)) return jsonError(404, "not_found");
        const std::string& data = files_[root][p].data;
        const auto rpos = request.find("\r\nRange: bytes=");
        if (rpos == std::string::npos) {
            cut = cutAfter_.load() > 0;
            return answer(200, "application/octet-stream", data, head, "Accept-Ranges: bytes\r\n");
        }
        const auto rend = request.find("\r\n", rpos + 2);
        const std::string spec = request.substr(rpos + 15, rend - rpos - 15);
        const auto dash = spec.find('-');
        const std::uint64_t a = std::strtoull(spec.substr(0, dash).c_str(), nullptr, 10);
        std::uint64_t b = dash + 1 < spec.size() ? std::strtoull(spec.substr(dash + 1).c_str(), nullptr, 10) : data.size() - 1;
        if (a >= data.size()) return jsonError(416, "range_not_satisfiable");
        if (b >= data.size()) b = data.size() - 1;
        cut = cutAfter_.load() > 0;
        return answer(206, "application/octet-stream", data.substr(a, b - a + 1), head,
                      "Accept-Ranges: bytes\r\nContent-Range: bytes " + std::to_string(a) + "-" + std::to_string(b) + "/" +
                          std::to_string(data.size()) + "\r\n");
    }
    return jsonError(404, "not_found");
}

} // namespace dc::mediaclient
