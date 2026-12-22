// SPDX-License-Identifier: AGPL-3.0-only
// The format: https://maxmind.github.io/MaxMind-DB/ (a binary tree over the address bits, 16 zero bytes, the records,
// and at the end a marker and a map that describes the file).
#include "geodb.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace oss {

namespace {

/// One value of the file's data section, or none. Every read is checked against the section's end.
struct Value {
    const uint8_t* base = nullptr;          // the section
    size_t size = 0;
    int type = 0;                           // 2 text, 3 double, 5/6/9 unsigned, 7 map, 11 array
    size_t length = 0, at = 0;              // bytes, or entries; and where they begin
    explicit operator bool() const { return base != nullptr; }
    std::string_view text() const { return type == 2 ? std::string_view(reinterpret_cast<const char*>(base) + at, length) : std::string_view{}; }
    uint64_t number() const
    {
        uint64_t v = 0;
        if (type == 5 || type == 6 || type == 9) for (size_t i = 0; i < length; i++) v = v << 8 | base[at + i];
        return v;
    }
    std::optional<double> real() const
    {
        if (type != 3 || length != 8) return {};
        uint64_t v = 0;
        for (size_t i = 0; i < 8; i++) v = v << 8 | base[at + i];
        double d;
        std::memcpy(&d, &v, sizeof d);
        return d;
    }
    Value entry(std::string_view key) const;    // of a map
    Value first() const;                        // of an array
};

/// Reads the value at `at`, following one pointer (a pointer to a pointer is not allowed), and moves `at` past it.
Value readValue(const uint8_t* base, size_t size, size_t& at, bool mayPoint = true)
{
    auto left = [&](size_t n) { return at <= size && n <= size - at; };
    if (!left(1)) return {};
    const uint8_t control = base[at++];
    int type = control >> 5;
    if (type == 1) {
        const int more = (control >> 3 & 3) + 1;
        if (!mayPoint || !left(size_t(more))) return {};
        size_t to = more == 4 ? 0 : control & 7;
        for (int i = 0; i < more; i++) to = to << 8 | base[at++];
        to += more == 2 ? 2048 : more == 3 ? 526336 : 0;
        return readValue(base, size, to, false);
    }
    if (type == 0) {
        if (!left(1)) return {};
        type = base[at++] + 7;
    }
    size_t length = control & 31;
    if (length > 28) {
        const size_t more = length - 28;
        if (!left(more)) return {};
        size_t v = 0;
        for (size_t i = 0; i < more; i++) v = v << 8 | base[at++];
        length = v + (more == 1 ? 29 : more == 2 ? 285 : 65821);
    }
    const Value v{base, size, type, length, at};
    if (type != 7 && type != 11 && type != 14) {        // the length of a truth value is the value
        if (!left(length)) return {};
        at += length;
    }
    return v;
}

/// Moves `at` past a value and all that is in it. `budget` bounds the work a damaged file can cause.
bool skipValue(const uint8_t* base, size_t size, size_t& at, int depth, int& budget)
{
    if (depth > 16 || --budget < 0 || at >= size) return false;
    const bool pointer = base[at] >> 5 == 1;
    const Value v = readValue(base, size, at);
    if (!v) return false;
    if (pointer || (v.type != 7 && v.type != 11)) return true;
    const size_t n = v.type == 7 ? 2 * v.length : v.length;
    for (size_t i = 0; i < n; i++) if (!skipValue(base, size, at, depth + 1, budget)) return false;
    return true;
}

Value Value::entry(std::string_view key) const
{
    if (type != 7) return {};
    size_t pos = at;
    int budget = 2000;
    for (size_t i = 0; i < length; i++) {
        const Value k = readValue(base, size, pos);
        if (!k || k.type != 2) return {};
        if (k.text() == key) return readValue(base, size, pos);
        if (!skipValue(base, size, pos, 0, budget)) return {};
    }
    return {};
}

Value Value::first() const
{
    size_t pos = at;
    return type == 11 && length > 0 ? readValue(base, size, pos) : Value{};
}

} // namespace

bool GeoDb::open(const std::string& path)
{
    close();
#ifndef _WIN32
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    void* p = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 ? mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    ::close(fd);
    if (p == MAP_FAILED) return false;
    madvise(p, size_t(st.st_size), MADV_RANDOM);        // a search reads a few places far apart
    if (openMemory(static_cast<const uint8_t*>(p), size_t(st.st_size))) {
        map_ = p;
        mapSize_ = size_t(st.st_size);
        return true;
    }
    munmap(p, size_t(st.st_size));
#else
    (void)path;                                         // only the server uses this, and it is not built for Windows
#endif
    return false;
}

void GeoDb::close()
{
#ifndef _WIN32
    if (map_) munmap(map_, mapSize_);
#endif
    map_ = nullptr;
    data_ = nullptr;
    size_ = mapSize_ = 0;
}

bool GeoDb::openMemory(const uint8_t* data, size_t size)
{
    close();
    static constexpr std::string_view Marker = "\xab\xcd\xefMaxMind.com";
    const size_t from = size > 128 * 1024 ? size - 128 * 1024 : 0;
    const std::string_view tail(reinterpret_cast<const char*>(data) + from, size - from);
    const size_t mark = tail.rfind(Marker);
    if (mark == std::string_view::npos) return false;
    const size_t meta = from + mark + Marker.size();
    size_t at = 0;
    const Value about = readValue(data + meta, size - meta, at);
    const uint64_t nodes = about.entry("node_count").number(), bits = about.entry("record_size").number(), version = about.entry("ip_version").number();
    if (about.entry("binary_format_major_version").number() != 2 || nodes == 0 || nodes > UINT32_MAX / 2 ||
        (bits != 24 && bits != 28 && bits != 32) || (version != 4 && version != 6)) return false;
    const uint64_t tree = nodes * bits / 4;
    if (tree + 16 > from + mark) return false;
    data_ = data;
    size_ = from + mark;
    nodes_ = uint32_t(nodes);
    recordBits_ = uint32_t(bits);
    treeBytes_ = size_t(tree);
    ipv4Start_ = 0;
    if (version == 6) for (int i = 0; i < 96 && ipv4Start_ < nodes_; i++) ipv4Start_ = record(ipv4Start_, 0);      // ::a.b.c.d
    return true;
}

uint32_t GeoDb::record(uint32_t node, int bit) const
{
    const uint8_t* p = data_ + size_t(node) * (recordBits_ / 4);
    if (recordBits_ == 28) {
        const uint32_t high = bit ? p[3] & 15u : p[3] >> 4;
        if (bit) p += 4;
        return high << 24 | uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2];
    }
    const uint32_t bytes = recordBits_ / 8;
    if (bit) p += bytes;
    uint32_t v = 0;
    for (uint32_t i = 0; i < bytes; i++) v = v << 8 | p[i];
    return v;
}

std::optional<Place> GeoDb::find(const std::string& ipv4) const
{
    unsigned a, b, c, d;
    char rest;
    if (!data_ || std::sscanf(ipv4.c_str(), "%3u.%3u.%3u.%3u%c", &a, &b, &c, &d, &rest) != 4 || std::max({a, b, c, d}) > 255) return {};
    const uint32_t ip = a << 24 | b << 16 | c << 8 | d;
    uint32_t node = ipv4Start_;
    for (int i = 31; i >= 0 && node < nodes_; i--) node = record(node, int(ip >> i & 1));
    if (node <= nodes_ || size_t(node) - nodes_ < 16) return {};
    size_t at = size_t(node) - nodes_ - 16;
    const Value v = readValue(data_ + treeBytes_ + 16, size_ - treeBytes_ - 16, at);
    const Value where = v.entry("location");
    const auto lat = where.entry("latitude").real(), lon = where.entry("longitude").real();
    if (!lat || !lon || !(std::abs(*lat) <= 90) || !(std::abs(*lon) <= 180)) return {};
    Place p;
    p.latitude = *lat;
    p.longitude = *lon;
    p.city = v.entry("city").entry("names").entry("en").text();
    p.region = v.entry("subdivisions").first().entry("names").entry("en").text();
    p.country = v.entry("country").entry("names").entry("en").text();
    return p;
}

} // namespace oss
