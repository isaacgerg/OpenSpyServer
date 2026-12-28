// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// A small JSON value with a parser and a writer, for the MCP endpoint (nested objects, which the status page's flat
// parser does not take).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace oss::json {

struct Json;
using JsonArray = std::vector<Json>;
using JsonObject = std::vector<std::pair<std::string, Json>>;
struct Json {
    std::variant<std::nullptr_t, bool, double, std::string, std::shared_ptr<JsonArray>, std::shared_ptr<JsonObject>> v = nullptr;
    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : v(b) {}
    Json(double d) : v(d) {}
    Json(int i) : v(double(i)) {}
    Json(int64_t i) : v(double(i)) {}
    Json(uint64_t i) : v(double(i)) {}
    Json(const char* s) : v(std::string(s)) {}
    Json(std::string s) : v(std::move(s)) {}
    Json(JsonArray a) : v(std::make_shared<JsonArray>(std::move(a))) {}
    Json(JsonObject o) : v(std::make_shared<JsonObject>(std::move(o))) {}
    bool isNull() const { return std::holds_alternative<std::nullptr_t>(v); }
    bool isNumber() const { return std::holds_alternative<double>(v); }
    bool isString() const { return std::holds_alternative<std::string>(v); }
    bool isBool() const { return std::holds_alternative<bool>(v); }
    const JsonObject* object() const { auto p = std::get_if<std::shared_ptr<JsonObject>>(&v); return p ? p->get() : nullptr; }
    JsonObject* object() { auto p = std::get_if<std::shared_ptr<JsonObject>>(&v); return p ? p->get() : nullptr; }
    const JsonArray* array() const { auto p = std::get_if<std::shared_ptr<JsonArray>>(&v); return p ? p->get() : nullptr; }
    double number(double otherwise = 0) const { auto p = std::get_if<double>(&v); return p ? *p : otherwise; }
    std::string string() const { auto p = std::get_if<std::string>(&v); return p ? *p : std::string(); }
    bool boolean() const { auto p = std::get_if<bool>(&v); return p && *p; }
    const Json* get(const std::string& key) const
    {
        if (auto o = object()) for (auto& [k, x] : *o) if (k == key) return &x;
        return nullptr;
    }
    void erase(const std::string& key)
    {
        if (auto o = object()) o->erase(std::remove_if(o->begin(), o->end(), [&](auto& p) { return p.first == key; }), o->end());
    }
};

inline void dumpString(std::string& out, const std::string& s)
{
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); out += b; }
            else out += char(c);
        }
    }
    out += '"';
}

inline void dump(std::string& out, const Json& j)
{
    if (j.isNull()) out += "null";
    else if (j.isBool()) out += j.boolean() ? "true" : "false";
    else if (j.isNumber()) {
        const double d = j.number();
        char b[40];
        if (!std::isfinite(d)) std::snprintf(b, sizeof b, "null");
        else if (d == std::floor(d) && std::fabs(d) < 1e15) std::snprintf(b, sizeof b, "%.0f", d);
        else std::snprintf(b, sizeof b, "%.6g", d);
        out += b;
    } else if (j.isString()) dumpString(out, j.string());
    else if (auto a = j.array()) {
        out += '[';
        for (size_t i = 0; i < a->size(); i++) { if (i) out += ','; dump(out, (*a)[i]); }
        out += ']';
    } else if (auto o = j.object()) {
        out += '{';
        for (size_t i = 0; i < o->size(); i++) { if (i) out += ','; dumpString(out, (*o)[i].first); out += ':'; dump(out, (*o)[i].second); }
        out += '}';
    }
}
inline std::string dump(const Json& j) { std::string s; dump(s, j); return s; }

class JsonParser {
public:
    explicit JsonParser(const std::string& s) : s_(s) {}
    std::optional<Json> parse()
    {
        auto v = value(0);
        space();
        if (!v || i_ != s_.size()) return std::nullopt;
        return v;
    }

private:
    void space() { while (i_ < s_.size() && std::strchr(" \t\r\n", s_[i_])) i_++; }
    bool literal(const char* w) { const size_t n = std::strlen(w); if (s_.compare(i_, n, w) == 0) { i_ += n; return true; } return false; }
    std::optional<std::string> str()
    {
        if (i_ >= s_.size() || s_[i_] != '"') return std::nullopt;
        i_++;
        std::string out;
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '"') return out;
            if (c != '\\') { out += c; continue; }
            if (i_ >= s_.size()) return std::nullopt;
            const char e = s_[i_++];
            switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u': {
                if (i_ + 4 > s_.size()) return std::nullopt;
                unsigned cp = unsigned(std::strtoul(s_.substr(i_, 4).c_str(), nullptr, 16));
                i_ += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && s_.compare(i_, 2, "\\u") == 0 && i_ + 6 <= s_.size()) {
                    const unsigned lo = unsigned(std::strtoul(s_.substr(i_ + 2, 4).c_str(), nullptr, 16));
                    if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i_ += 6; }
                }
                if (cp < 0x80) out += char(cp);
                else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 63)); }
                else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
                else { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 63)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
                break;
            }
            default: out += e;
            }
        }
        return std::nullopt;
    }
    std::optional<Json> value(int depth)
    {
        if (depth > 64) return std::nullopt;
        space();
        if (i_ >= s_.size()) return std::nullopt;
        const char c = s_[i_];
        if (c == '{') {
            i_++;
            JsonObject o;
            space();
            if (i_ < s_.size() && s_[i_] == '}') { i_++; return Json(std::move(o)); }
            for (;;) {
                space();
                auto k = str();
                if (!k) return std::nullopt;
                space();
                if (i_ >= s_.size() || s_[i_++] != ':') return std::nullopt;
                auto v = value(depth + 1);
                if (!v) return std::nullopt;
                o.emplace_back(std::move(*k), std::move(*v));
                space();
                if (i_ < s_.size() && s_[i_] == ',') { i_++; continue; }
                if (i_ < s_.size() && s_[i_] == '}') { i_++; return Json(std::move(o)); }
                return std::nullopt;
            }
        }
        if (c == '[') {
            i_++;
            JsonArray a;
            space();
            if (i_ < s_.size() && s_[i_] == ']') { i_++; return Json(std::move(a)); }
            for (;;) {
                auto v = value(depth + 1);
                if (!v) return std::nullopt;
                a.push_back(std::move(*v));
                space();
                if (i_ < s_.size() && s_[i_] == ',') { i_++; continue; }
                if (i_ < s_.size() && s_[i_] == ']') { i_++; return Json(std::move(a)); }
                return std::nullopt;
            }
        }
        if (c == '"') { auto s = str(); if (!s) return std::nullopt; return Json(std::move(*s)); }
        if (literal("true")) return Json(true);
        if (literal("false")) return Json(false);
        if (literal("null")) return Json(nullptr);
        const char* start = s_.c_str() + i_;
        char* end = nullptr;
        const double d = std::strtod(start, &end);
        if (end == start) return std::nullopt;
        i_ += size_t(end - start);
        return Json(d);
    }
    const std::string& s_;
    size_t i_ = 0;
};

} // namespace oss::json
