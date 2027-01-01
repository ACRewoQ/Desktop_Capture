#pragma once

// A small JSON reader for the media client's answers (and a string escaper for the JSON that mixd
// builds). Numbers are doubles; objects keep their keys in order. Not meant for untrusted megabytes:
// nesting is limited to 64 levels and the callers bound the body size.

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dc::mediaclient {

class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Json() = default;
    static Json boolean(bool b);
    static Json number(double d);
    static Json string(std::string s);
    static Json array();
    static Json object();

    Type type() const { return type_; }
    bool isNull() const { return type_ == Type::Null; }
    bool isObject() const { return type_ == Type::Object; }
    bool isArray() const { return type_ == Type::Array; }
    bool isString() const { return type_ == Type::String; }
    bool isNumber() const { return type_ == Type::Number; }
    bool isBool() const { return type_ == Type::Bool; }

    // Lookups that never throw: a missing key or a wrong type gives a null value / the fallback.
    const Json& operator[](const std::string& key) const;
    const Json& operator[](std::size_t i) const;
    std::size_t size() const; // array items or object members
    const std::vector<std::pair<std::string, Json>>& members() const { return members_; }
    const std::vector<Json>& items() const { return items_; }

    std::string str(const std::string& fallback = {}) const { return type_ == Type::String ? s_ : fallback; }
    double num(double fallback = 0) const { return type_ == Type::Number ? d_ : fallback; }
    bool flag(bool fallback = false) const { return type_ == Type::Bool ? b_ : fallback; }

    void push(Json v) { items_.push_back(std::move(v)); }
    void set(const std::string& key, Json v);

    std::string dump() const;

private:
    Type type_ = Type::Null;
    bool b_ = false;
    double d_ = 0;
    std::string s_;
    std::vector<Json> items_;
    std::vector<std::pair<std::string, Json>> members_;
};

// nullopt on a syntax error (error says where).
std::optional<Json> parseJson(const std::string& text, std::string* error = nullptr);

// "..." with the JSON escapes (control characters as \u00XX; UTF-8 is kept as is).
std::string jsonQuote(const std::string& s);

} // namespace dc::mediaclient
