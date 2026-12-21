// SPDX-License-Identifier: AGPL-3.0-only
#include "health.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#ifdef __linux__
#include <sys/timex.h>
#endif

namespace oss {

namespace {
bool firstLine(const char* path, std::string& line)
{
    std::ifstream f(path);
    return bool(std::getline(f, line));
}
std::string number(double v, const char* format = "%.1f")
{
    char b[32];
    std::snprintf(b, sizeof b, format, v);
    return b;
}
}

void addHealth(Fields& f)
{
    std::string line;
    if (firstLine("/sys/class/thermal/thermal_zone0/temp", line)) {
        try { f.emplace_back("cpu_temp_c", number(std::stod(line) / 1000)); } catch (...) {}
    }
    if (firstLine("/sys/devices/platform/soc/soc:firmware/get_throttled", line) && !line.empty())
        f.emplace_back("throttled", line.rfind("0x", 0) == 0 ? line : "0x" + line);
    {
        // /proc/net/wireless: two heading lines, then "wlan0: 0000   61.  -49.  -256 ..." (status, link, level, noise)
        std::ifstream w("/proc/net/wireless");
        std::string heading;
        std::getline(w, heading); std::getline(w, heading);
        if (std::getline(w, line)) {
            std::istringstream s(line);
            std::string name, status;
            double link = 0, level = 0;
            if (s >> name >> status >> link) { s.ignore(1, '.'); if (s >> level && level < 0) f.emplace_back("wifi_dbm", number(level, "%.0f")); }
        }
    }
#ifdef __linux__
    {
        timex t{};
        const int state = adjtimex(&t);
        if (state >= 0) {
            f.emplace_back("clock_synced", (t.status & STA_UNSYNC) || state == TIME_ERROR ? "0" : "1");
            f.emplace_back("clock_error_us", std::to_string(t.maxerror));
        }
    }
#endif
}

} // namespace oss
