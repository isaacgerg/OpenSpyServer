// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Makes a small city database in the MaxMind DB format, for the tests.
#include <cstdint>
#include <cstring>
#include <string>

inline void put(std::string& s, uint64_t v, int bytes) { while (bytes--) s += char(v >> (8 * bytes)); }
inline std::string mmText(const std::string& t) { return char(0x40 | t.size()) + t; }
inline std::string mmMap(int n) { return std::string(1, char(0xe0 | n)); }
inline std::string mmReal(double d) { uint64_t v; std::memcpy(&v, &d, 8); std::string s(1, char(0x68)); put(s, v, 8); return s; }
inline std::string mmNumber(uint32_t v) { std::string s(1, char(0xc4)); put(s, v, 4); return s; }
inline std::string mmNames(const std::string& n) { return mmMap(1) + mmText("names") + mmMap(2) + mmText("de") + mmText("anders") + mmText("en") + mmText(n); }

/// A city database that knows the addresses that begin with `first` only.
inline std::string cityFile(int bits, int version, int first = 203)
{
    std::string path;
    if (version == 6) path.assign(96, '0');
    for (int i = 7; i >= 0; i--) path += char('0' + (first >> i & 1));
    const uint32_t n = uint32_t(path.size());
    // the country's name comes first and is pointed to, as real files do
    std::string data = mmText("Testland");
    const uint32_t start = uint32_t(data.size());
    data += mmMap(4) + mmText("city") + mmNames("Testville") + mmText("country") + mmMap(1) + mmText("names") + mmMap(1) + mmText("en") + std::string("\x20\x00", 2) +
            mmText("location") + mmMap(2) + mmText("latitude") + mmReal(-33.5) + mmText("longitude") + mmReal(151.25) +
            mmText("subdivisions") + std::string("\x01\x04", 2) + mmNames("Teststate");
    std::string f;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t on = i + 1 < n ? i + 1 : n + 16 + start, left = path[i] == '0' ? on : n, right = path[i] == '1' ? on : n;
        if (bits == 28) { put(f, left, 3); f += char((left >> 24) << 4 | right >> 24); put(f, right, 3); }
        else { put(f, left, bits / 8); put(f, right, bits / 8); }
    }
    f += std::string(16, '\0') + data + "\xab\xcd\xefMaxMind.com" + mmMap(4) + mmText("binary_format_major_version") + mmNumber(2) + mmText("ip_version") + mmNumber(uint32_t(version)) +
         mmText("node_count") + mmNumber(n) + mmText("record_size") + mmNumber(uint32_t(bits));
    return f;
}
