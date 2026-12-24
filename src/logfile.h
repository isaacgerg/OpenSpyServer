// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

namespace oss {

/// The log on disk. A full file is put aside as PATH.1, what was PATH.1 becomes PATH.2, and so on; the oldest is deleted.
class LogFile {
public:
    static constexpr uint64_t FullBytes = 10'000'000;
    static constexpr int Kept = 5;

    explicit LogFile(uint64_t fullBytes = FullBytes) : fullBytes_(fullBytes) {}
    ~LogFile() { close(); }
    /// Goes on at the end of a file that is there, and makes the folder if it has to.
    bool open(const std::string& path, std::string& error);
    void close();
    void write(const std::string& line);            ///< without its line end; may be called from any thread

private:
    bool append();
    std::mutex mu_;
    std::string path_;
    std::FILE* file_ = nullptr;
    uint64_t size_ = 0, fullBytes_, tryAgainAt_ = 0;
};

/// "2026-12-24 16:46:13.827 -05:00", in this machine's time zone.
std::string logTime(int64_t unixNs);
/// Where the log goes unless told otherwise. The port is in the name, as two servers cannot share a file. Empty: no place known.
std::string defaultLogPath(int port);

}
