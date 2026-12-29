// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Where an IPv4 address is, from a city database in the MaxMind DB format (such as DB-IP's free "IP to City Lite").
// Nothing is asked of any other computer. The file is not trusted: a damaged one gives no answer, never a crash.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace oss {

struct Place {
    double latitude = 0, longitude = 0;
    std::string city, region, country;      ///< in English; any may be empty
};

class GeoDb {
public:
    GeoDb() = default;
    ~GeoDb() { close(); }
    GeoDb(const GeoDb&) = delete;
    GeoDb& operator=(const GeoDb&) = delete;

    bool open(const std::string& path);                 ///< maps the file into memory; replaces the one open before
    bool openMemory(const uint8_t* data, size_t size);  ///< the caller keeps the data
    bool isOpen() const { return data_ != nullptr; }
    std::optional<Place> find(const std::string& ip) const;    ///< an IPv4 address, or an IPv6 one in a file that has them

private:
    void close();
    uint32_t record(uint32_t node, int bit) const;
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    void* map_ = nullptr;
    size_t mapSize_ = 0;
    uint32_t nodes_ = 0, recordBits_ = 0, ipv4Start_ = 0;
    bool ipv6_ = false;
    size_t treeBytes_ = 0;
};

} // namespace oss
