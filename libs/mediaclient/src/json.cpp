#include "dc/mediaclient/json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace dc::mediaclient {

namespace {

const Json& nullJson() {
    static const Json n;
    return n;
}

class Parser {
public:
    explicit Parser(const std::string& t) : t_(t) {}

    std::optional<Json> run(std::string* error) {
        Json v;
        bool ok = value(v, 0);
        if (ok) {
            ws();
            if (i_ != t_.size()) ok = fail("trailing characters");
        }
        if (!ok) {
            if (error) *error = err_ + " at " + std::to_string(i_);
            return std::nullopt;
        }
        return v;
    }

private:
    bool fail(const char* what) {
        if (err_.empty()) err_ = what;
        return false;
    }
    void ws() {
        while (i_ < t_.size() && (t_[i_] == ' ' || t_[i_] == '\t' || t_[i_] == '\n' || t_[i_] == '\r')) ++i_;
    }
    bool lit(const char* word) {
        std::size_t n = 0;
        while (word[n]) ++n;
        if (t_.compare(i_, n, word) != 0) return fail("bad literal");
        i_ += n;
        return true;
    }
    static void utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    bool hex4(std::uint32_t& v) {
        if (i_ + 4 > t_.size()) return fail("short \\u escape");
        v = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = t_[i_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return fail("bad \\u escape");
        }
        return true;
    }
    bool string(std::string& out) {
        ++i_; // opening quote
        while (true) {
            if (i_ >= t_.size()) return fail("unterminated string");
            const char c = t_[i_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return fail("control character in string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i_ >= t_.size()) return fail("unterminated escape");
            const char e = t_[i_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && i_ + 1 < t_.size() && t_[i_] == '\\' && t_[i_ + 1] == 'u') {
                        i_ += 2;
                        std::uint32_t lo = 0;
                        if (!hex4(lo)) return false;
                        if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else cp = 0xFFFD;
                    } else if (cp >= 0xD800 && cp < 0xE000) {
                        cp = 0xFFFD;
                    }
                    utf8(out, cp);
                    break;
                }
                default: return fail("bad escape");
            }
        }
    }
    bool value(Json& out, int depth) {
        if (depth > 64) return fail("nested too deeply");
        ws();
        if (i_ >= t_.size()) return fail("unexpected end");
        const char c = t_[i_];
        if (c == '{') {
            ++i_;
            out = Json::object();
            ws();
            if (i_ < t_.size() && t_[i_] == '}') {
                ++i_;
                return true;
            }
            while (true) {
                ws();
                if (i_ >= t_.size() || t_[i_] != '"') return fail("expected key");
                std::string key;
                if (!string(key)) return false;
                ws();
                if (i_ >= t_.size() || t_[i_] != ':') return fail("expected ':'");
                ++i_;
                Json v;
                if (!value(v, depth + 1)) return false;
                out.set(key, std::move(v));
                ws();
                if (i_ < t_.size() && t_[i_] == ',') {
                    ++i_;
                    continue;
                }
                if (i_ < t_.size() && t_[i_] == '}') {
                    ++i_;
                    return true;
                }
                return fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            ++i_;
            out = Json::array();
            ws();
            if (i_ < t_.size() && t_[i_] == ']') {
                ++i_;
                return true;
            }
            while (true) {
                Json v;
                if (!value(v, depth + 1)) return false;
                out.push(std::move(v));
                ws();
                if (i_ < t_.size() && t_[i_] == ',') {
                    ++i_;
                    continue;
                }
                if (i_ < t_.size() && t_[i_] == ']') {
                    ++i_;
                    return true;
                }
                return fail("expected ',' or ']'");
            }
        }
        if (c == '"') {
            std::string s;
            if (!string(s)) return false;
            out = Json::string(std::move(s));
            return true;
        }
        if (c == 't') {
            if (!lit("true")) return false;
            out = Json::boolean(true);
            return true;
        }
        if (c == 'f') {
            if (!lit("false")) return false;
            out = Json::boolean(false);
            return true;
        }
        if (c == 'n') {
            if (!lit("null")) return false;
            out = Json();
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const std::size_t start = i_;
            if (t_[i_] == '-') ++i_;
            while (i_ < t_.size() && ((t_[i_] >= '0' && t_[i_] <= '9') || t_[i_] == '.' || t_[i_] == 'e' ||
                                      t_[i_] == 'E' || t_[i_] == '+' || t_[i_] == '-'))
                ++i_;
            const std::string num = t_.substr(start, i_ - start);
            char* end = nullptr;
            const double d = std::strtod(num.c_str(), &end);
            if (!end || *end != '\0') return fail("bad number");
            out = Json::number(d);
            return true;
        }
        return fail("unexpected character");
    }

    const std::string& t_;
    std::size_t i_ = 0;
    std::string err_;
};

void dumpTo(const Json& j, std::string& out) {
    switch (j.type()) {
        case Json::Type::Null: out += "null"; break;
        case Json::Type::Bool: out += j.flag() ? "true" : "false"; break;
        case Json::Type::Number: {
            const double d = j.num();
            if (!std::isfinite(d)) {
                out += "null";
            } else if (d == std::floor(d) && std::fabs(d) < 9.0e15) {
                out += std::to_string(static_cast<long long>(d));
            } else {
                char buf[32];
                std::snprintf(buf, sizeof buf, "%.17g", d);
                out += buf;
            }
            break;
        }
        case Json::Type::String: out += jsonQuote(j.str()); break;
        case Json::Type::Array: {
            out += '[';
            bool first = true;
            for (const auto& v : j.items()) {
                if (!first) out += ',';
                first = false;
                dumpTo(v, out);
            }
            out += ']';
            break;
        }
        case Json::Type::Object: {
            out += '{';
            bool first = true;
            for (const auto& [k, v] : j.members()) {
                if (!first) out += ',';
                first = false;
                out += jsonQuote(k);
                out += ':';
                dumpTo(v, out);
            }
            out += '}';
            break;
        }
    }
}

} // namespace

Json Json::boolean(bool b) {
    Json j;
    j.type_ = Type::Bool;
    j.b_ = b;
    return j;
}
Json Json::number(double d) {
    Json j;
    j.type_ = Type::Number;
    j.d_ = d;
    return j;
}
Json Json::string(std::string s) {
    Json j;
    j.type_ = Type::String;
    j.s_ = std::move(s);
    return j;
}
Json Json::array() {
    Json j;
    j.type_ = Type::Array;
    return j;
}
Json Json::object() {
    Json j;
    j.type_ = Type::Object;
    return j;
}

const Json& Json::operator[](const std::string& key) const {
    if (type_ != Type::Object) return nullJson();
    for (const auto& [k, v] : members_)
        if (k == key) return v;
    return nullJson();
}

const Json& Json::operator[](std::size_t i) const {
    if (type_ != Type::Array || i >= items_.size()) return nullJson();
    return items_[i];
}

std::size_t Json::size() const {
    if (type_ == Type::Array) return items_.size();
    if (type_ == Type::Object) return members_.size();
    return 0;
}

void Json::set(const std::string& key, Json v) {
    for (auto& [k, old] : members_)
        if (k == key) {
            old = std::move(v);
            return;
        }
    members_.emplace_back(key, std::move(v));
}

std::string Json::dump() const {
    std::string out;
    dumpTo(*this, out);
    return out;
}

std::optional<Json> parseJson(const std::string& text, std::string* error) { return Parser(text).run(error); }

std::string jsonQuote(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out += '"';
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
    return out;
}

} // namespace dc::mediaclient
