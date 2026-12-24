// SPDX-License-Identifier: AGPL-3.0-only
#include "logfile.h"
#include "platform.h"
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace oss {

namespace fs = std::filesystem;

bool LogFile::append()
{
    std::error_code e;
    file_ = std::fopen(path_.c_str(), "ab");
    if (!file_) return false;
    fs::permissions(path_, fs::perms::owner_read | fs::perms::owner_write, e);      // it has the addresses of visitors
    const auto n = fs::file_size(path_, e);
    size_ = e ? 0 : uint64_t(n);
    return true;
}

bool LogFile::open(const std::string& path, std::string& error)
{
    close();
    std::lock_guard l(mu_);
    path_ = path;
    tryAgainAt_ = 0;
    std::error_code e;
    if (const auto folder = fs::path(path).parent_path(); !folder.empty()) fs::create_directories(folder, e);
    if (append()) return true;
    error = std::strerror(errno);
    return false;
}

void LogFile::close()
{
    std::lock_guard l(mu_);
    if (file_) std::fclose(file_);
    file_ = nullptr;
}

void LogFile::write(const std::string& line)
{
    std::lock_guard l(mu_);
    if (!file_) return;
    if (size_ > 0 && size_ + line.size() + 1 > fullBytes_ && size_ >= tryAgainAt_) {
        std::fclose(file_);                                                         // Windows renames no open file
        std::error_code e;
        for (int i = Kept - 1; i >= 1; i--) fs::rename(path_ + "." + std::to_string(i), path_ + "." + std::to_string(i + 1), e);
        fs::rename(path_, path_ + ".1", e);
        if (!append()) return;
        tryAgainAt_ = e ? size_ + fullBytes_ / 10 : 0;                              // another program holds it: go on, and try again later
    }
    if (std::fwrite((line + "\n").data(), 1, line.size() + 1, file_) == line.size() + 1) size_ += line.size() + 1;
    std::fflush(file_);
}

std::string logTime(int64_t unixNs)
{
    const time_t t = time_t(unixNs / 1'000'000'000);
    const tm p = platform::localTime(t);
    const long zone = long(platform::fromUtc(p) - t) / 60, off = zone < 0 ? -zone : zone;
    char b[96];
    std::snprintf(b, sizeof b, "%04d-%02d-%02d %02d:%02d:%02d.%03d %c%02ld:%02ld", p.tm_year + 1900, p.tm_mon + 1, p.tm_mday,
                  p.tm_hour, p.tm_min, p.tm_sec, int(unixNs / 1'000'000 % 1000), zone < 0 ? '-' : '+', off / 60, off % 60);
    return b;
}

std::string defaultLogPath(int port)
{
    auto from = [](const char* name) { const char* v = std::getenv(name); return std::string(v ? v : ""); };
    const std::string file = "openspyserver-" + std::to_string(port) + ".log";
#ifdef _WIN32
    const std::string home = from("LOCALAPPDATA");
    return home.empty() ? "" : home + "\\OpenSpyServer\\" + file;
#else
    for (const char* given : {"LOGS_DIRECTORY", "STATE_DIRECTORY"})                 // from systemd; the first, if there are several
        if (const std::string v = from(given); !v.empty()) return v.substr(0, v.find(':')) + "/" + file;
    const std::string home = from("HOME");
#ifdef __APPLE__
    return home.empty() ? "" : home + "/Library/Logs/OpenSpyServer/" + file;
#else
    if (platform::isRoot()) return "/var/log/openspyserver/" + file;
    if (const std::string v = from("XDG_STATE_HOME"); !v.empty()) return v + "/openspyserver/" + file;
    return home.empty() ? "" : home + "/.local/state/openspyserver/" + file;
#endif
#endif
}

} // namespace oss
