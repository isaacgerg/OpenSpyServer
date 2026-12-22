// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Listing the server in Airspy's public directory, as SpyServer's list_in_directory does. The request was observed on
// the wire from stock spyserver 2.0.1922: docs/SPYSERVER_WIRE.md. This file has the parts that need no sockets.
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace oss::directory {

/// What the owner says of the station. Every text may be empty; none is ever filled in from anywhere else.
struct Settings {
    bool enabled = false;
    std::string antenna, location, description, ownerName, ownerEmail;   ///< location: "latitude, longitude"
    int outsideMax = 1;          ///< listeners from outside the home network at a time
    bool outsideTune = false;    ///< whether they may tune the radio
    double outsideTunesPerSec = 5;   ///< and how many times a second; 0: as often as they like
    bool operator==(const Settings&) const = default;
};

/// What the server knows of itself.
struct Server {
    std::string operatingSystem, deviceType = "AirspyHF+", deviceSerial;
    int maxClients = 1, clients = 0, port = 5555, resolution = 16, fftFps = 15;
    bool fullControl = false;
    uint32_t centreHz = 0, minHz = 0, maxHz = 0, bandwidth = 0, rate = 0;
};

/// The whole HTTP request. Listeners' addresses are never in it (SpyServer sends them in CurrentClients).
std::string request(const Settings& s, const Server& v, const std::string& host, int port);

/// Control characters (line breaks above all, which would start a new field) become spaces; trimmed; at most 200 bytes.
std::string cleanText(std::string_view s);
/// "" or "latitude, longitude" in degrees and in range.
bool validLocation(std::string_view s);

/// Whether an IPv4 address belongs to the home network: private, link-local or loopback, and not one of `outside`
/// (the router's own address, under which some routers pass strangers on; a relay's address). Tailscale's 100.64/10
/// is not home.
bool isHomeAddress(const std::string& ip, const std::vector<std::string>& outside);
/// The default gateway from the text of /proc/net/route, or "".
std::string defaultGateway(std::string_view procNetRoute);

/// The status code of an HTTP reply, or 0.
int replyStatus(std::string_view reply);

} // namespace oss::directory
