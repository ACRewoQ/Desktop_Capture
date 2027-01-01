#include "dc/mediaclient/http.hpp"

#include <asio.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <memory>

namespace dc::mediaclient {

namespace {

using asio::ip::tcp;
using Clock = std::chrono::steady_clock;

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

// One request on its own io_context. Each step is an async operation run in short slices, so the
// deadline and the cancel flag are looked at at least every 50 ms.
class Exchange {
public:
    explicit Exchange(const HttpOptions& o) : o_(o), socket_(io_) {}

    bool connect(std::string* error) {
        bool done = false;
        asio::error_code result;
        const tcp::endpoint ep(asio::ip::make_address_v4("127.0.0.1"), o_.port);
        socket_.async_connect(ep, [&](asio::error_code ec) {
            result = ec;
            done = true;
        });
        if (!wait(done, o_.connectTimeout, error)) {
            // Nobody answering in time is the same as nobody listening. Windows retries a refused
            // connect to 127.0.0.1 for about 2 s before it reports it, so this is the usual way a
            // closed port shows up there.
            if (error && *error == "timeout") *error = "connect: timeout";
            return false;
        }
        if (result) {
            if (error) *error = result == asio::error::connection_refused ? "refused" : "connect: " + result.message();
            return false;
        }
        return true;
    }

    bool write(const std::string& data, std::string* error) {
        bool done = false;
        asio::error_code result;
        asio::async_write(socket_, asio::buffer(data), [&](asio::error_code ec, std::size_t) {
            result = ec;
            done = true;
        });
        if (!wait(done, o_.idleTimeout, error)) return false;
        if (result) {
            if (error) *error = "write: " + result.message();
            return false;
        }
        return true;
    }

    // Appends what arrives to buf_. False at the end of the stream (eof_ set) or on a failure.
    bool readSome(std::string* error) {
        bool done = false;
        asio::error_code result;
        std::size_t got = 0;
        socket_.async_read_some(asio::buffer(chunk_), [&](asio::error_code ec, std::size_t n) {
            result = ec;
            got = n;
            done = true;
        });
        if (!wait(done, o_.idleTimeout, error)) return false;
        buf_.append(chunk_.data(), got);
        if (result == asio::error::eof) {
            eof_ = true;
            return got > 0;
        }
        if (result) {
            if (error) *error = "read: " + result.message();
            return false;
        }
        return true;
    }

    std::string buf_;
    bool eof_ = false;

private:
    bool wait(bool& done, std::chrono::milliseconds timeout, std::string* error) {
        const auto deadline = Clock::now() + timeout;
        io_.restart();
        while (!done) {
            if (o_.cancel && o_.cancel->load(std::memory_order_relaxed)) {
                abort();
                if (error) *error = "cancelled";
                return false;
            }
            if (Clock::now() >= deadline) {
                abort();
                if (error) *error = "timeout";
                return false;
            }
            io_.run_for(std::chrono::milliseconds(50));
            if (io_.stopped()) io_.restart();
        }
        return true;
    }
    void abort() {
        asio::error_code ec;
        socket_.close(ec);
        io_.restart();
        io_.run_for(std::chrono::milliseconds(10)); // let the aborted handler run while its captures live
        io_.poll();
    }

    const HttpOptions& o_;
    asio::io_context io_;
    tcp::socket socket_;
    std::array<char, 16384> chunk_{};
};

} // namespace

std::string urlEncode(const std::string& s, bool keepSlash) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || (keepSlash && c == '/')) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

bool httpRequest(const std::string& method, const std::string& target,
                 const std::vector<std::pair<std::string, std::string>>& headers, const HttpOptions& options,
                 HttpResponse& out, std::string* error) {
    out = {};
    Exchange x(options);
    if (!x.connect(error)) return false;

    std::string req = method + " " + target + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(options.port) +
                      "\r\nConnection: close\r\nAccept-Encoding: identity\r\nUser-Agent: DesktopCapture\r\n";
    for (const auto& [k, v] : headers) req += k + ": " + v + "\r\n";
    req += "\r\n";
    if (!x.write(req, error)) return false;

    // status line and headers
    std::size_t headerEnd = std::string::npos;
    while ((headerEnd = x.buf_.find("\r\n\r\n")) == std::string::npos) {
        if (x.buf_.size() > 64 * 1024) {
            if (error) *error = "header too large";
            return false;
        }
        if (x.eof_ || !x.readSome(error)) {
            if (error && error->empty()) *error = "connection closed";
            if (error && x.eof_) *error = "connection closed";
            return false;
        }
    }
    const std::string head = x.buf_.substr(0, headerEnd);
    x.buf_.erase(0, headerEnd + 4);
    std::size_t lineEnd = head.find("\r\n");
    const std::string statusLine = head.substr(0, lineEnd);
    if (statusLine.rfind("HTTP/1.", 0) != 0 || statusLine.size() < 12) {
        if (error) *error = "not an HTTP answer";
        return false;
    }
    out.status = std::atoi(statusLine.c_str() + 9);
    while (lineEnd != std::string::npos) {
        const std::size_t start = lineEnd + 2;
        lineEnd = head.find("\r\n", start);
        const std::string line = head.substr(start, lineEnd == std::string::npos ? std::string::npos : lineEnd - start);
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        out.headers[lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }

    if (method == "HEAD" || out.status == 204 || out.status == 304 || (out.status >= 100 && out.status < 200)) return true;

    auto tooLarge = [&] {
        if (error) *error = "too large";
        return false;
    };

    if (lower(out.header("transfer-encoding")).find("chunked") != std::string::npos) {
        std::string body;
        while (true) {
            std::size_t le;
            while ((le = x.buf_.find("\r\n")) == std::string::npos) {
                if (x.eof_ || !x.readSome(error)) {
                    if (error && error->empty()) *error = "connection closed";
                    return false;
                }
            }
            const std::size_t size = std::strtoul(x.buf_.substr(0, le).c_str(), nullptr, 16);
            x.buf_.erase(0, le + 2);
            if (size == 0) break;
            if (body.size() + size > options.maxBody) return tooLarge();
            while (x.buf_.size() < size + 2) {
                if (x.eof_ || !x.readSome(error)) {
                    if (error && error->empty()) *error = "connection closed";
                    return false;
                }
            }
            body.append(x.buf_, 0, size);
            x.buf_.erase(0, size + 2);
        }
        out.body = std::move(body);
        return true;
    }

    const std::string cl = out.header("content-length");
    if (!cl.empty()) {
        const unsigned long long want = std::strtoull(cl.c_str(), nullptr, 10);
        if (want > options.maxBody) return tooLarge();
        x.buf_.reserve(static_cast<std::size_t>(want));
        while (x.buf_.size() < want) {
            if (x.eof_ || !x.readSome(error)) {
                if (error && (error->empty() || x.eof_)) *error = "connection closed";
                return false;
            }
        }
        x.buf_.resize(static_cast<std::size_t>(want));
        out.body = std::move(x.buf_);
        return true;
    }

    // no length: until the server closes
    while (!x.eof_) {
        if (x.buf_.size() > options.maxBody) return tooLarge();
        if (!x.readSome(error) && !x.eof_) return false;
    }
    if (x.buf_.size() > options.maxBody) return tooLarge();
    out.body = std::move(x.buf_);
    return true;
}

} // namespace dc::mediaclient
