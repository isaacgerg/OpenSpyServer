// SPDX-License-Identifier: AGPL-3.0-only
#include "directory.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace oss::directory {

std::string request(const Settings& s, const Server& v, const std::string& host, int port)
{
    std::string b;
    auto line = [&b](const char* key, const std::string& value) { b += key; b += '='; b += value; b += "\r\n"; };
    auto num = [](auto n) { return std::to_string(n); };
    line("ServerVersion", "2.0.1922");
    line("OperatingSystem", cleanText(v.operatingSystem));
    line("MaxClients", num(v.maxClients));
    line("CurrentClientCount", num(v.clients));
    line("CurrentClients", "");
    line("MaxSessionDuration", "0");
    line("StreamingPort", num(v.port));
    line("OwnerName", cleanText(s.ownerName));
    line("OwnerEmail", cleanText(s.ownerEmail));
    line("AntennaType", cleanText(s.antenna));
    line("AntennaLocation", cleanText(s.location));
    line("GeneralDescription", cleanText(s.description));
    line("DeviceType", v.deviceType);
    line("DeviceSerial", v.deviceSerial);
    line("DeviceResolution", num(v.resolution));
    line("FullControlAllowed", v.fullControl ? "Yes" : "No");
    line("CurrentCenterFrequency", num(v.centreHz));
    line("MinimumFrequency", num(v.minHz));
    line("MaximumFrequency", num(v.maxHz));
    line("MaximumDisplayedBandwidth", num(v.bandwidth));
    line("DisplayFPS", num(v.fftFps));
    line("MaximumStreamedBandwidth", num(v.bandwidth));
    line("MaximumIQSampleRate", num(v.rate));
    return "POST /register HTTP/1.1\r\nHost: " + host + ":" + std::to_string(port) +
           "\r\nUser-Agent: SpyServer/2.0\r\nContent-Type: application/x-sdr-server-status\r\nContent-Length: " +
           std::to_string(b.size()) + "\r\n\r\n" + b;
}

std::string cleanText(std::string_view s)
{
    std::string out;
    for (const char c : s) out += (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) ? ' ' : c;
    const size_t first = out.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    out = out.substr(first, out.find_last_not_of(' ') - first + 1);
    if (out.size() > 200) {
        size_t n = 200;
        while (n > 0 && (static_cast<unsigned char>(out[n]) & 0xC0) == 0x80) n--;   // not in the middle of a character
        out.resize(n);
    }
    return out;
}

bool validLocation(std::string_view s)
{
    const std::string t(s);
    if (t.empty()) return true;
    const char* p = t.c_str();
    char* end = nullptr;
    const double lat = std::strtod(p, &end);
    if (end == p) return false;
    while (*end == ' ') end++;
    if (*end != ',') return false;
    p = end + 1;
    const double lon = std::strtod(p, &end);
    if (end == p) return false;
    while (*end == ' ') end++;
    return *end == 0 && std::isfinite(lat) && std::isfinite(lon) && std::abs(lat) <= 90 && std::abs(lon) <= 180;
}

bool isHomeAddress(const std::string& ip, const std::vector<std::string>& outside)
{
    if (std::find(outside.begin(), outside.end(), ip) != outside.end()) return false;
    unsigned a = 0, b = 0, c = 0, d = 0;
    char extra = 0;
    if (std::sscanf(ip.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return false;
    return a == 127 || a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 169 && b == 254);
}

std::string defaultGateway(std::string_view text)
{
    size_t at = 0;
    while (at < text.size()) {
        const size_t nl = std::min(text.find('\n', at), text.size());
        const std::string row(text.substr(at, nl - at));
        at = nl + 1;
        char iface[64];
        unsigned long dest = 1, gw = 0;
        if (std::sscanf(row.c_str(), "%63s %lx %lx", iface, &dest, &gw) != 3 || dest != 0 || gw == 0) continue;
        return std::to_string(gw & 255) + "." + std::to_string((gw >> 8) & 255) + "." + std::to_string((gw >> 16) & 255) + "." +
               std::to_string((gw >> 24) & 255);
    }
    return {};
}

int replyStatus(std::string_view reply)
{
    int code = 0;
    return std::sscanf(std::string(reply.substr(0, 32)).c_str(), "HTTP/%*d.%*d %d", &code) == 1 ? code : 0;
}

} // namespace oss::directory
