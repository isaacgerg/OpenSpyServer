// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Sends the directory listing again and again on a thread of its own, so that a slow or dead directory never holds up
// the samples.
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace oss::directory {

class Announcer {
public:
    struct Status {
        bool ok = false;           ///< the last try reached the directory and was not turned down
        std::string text;          ///< the last try in words; empty: none yet
        int64_t unixTime = 0;      ///< when that was
        uint64_t sent = 0;         ///< tries that were ok since the listing was turned on
    };
    /// log is called on the announcer's thread, when the outcome changes.
    Announcer(std::string host, int port, double seconds, std::function<void(bool ok, const std::string&)> log);
    ~Announcer();
    /// The request to send from now on; "" stops. now: send it at once, not at the next turn.
    void set(std::string request, bool now);
    Status status() const;

private:
    void run();
    bool sendOnce(const std::string& request, std::string& outcome);
    const std::string host_;
    const int port_;
    const double seconds_;
    std::function<void(bool, const std::string&)> log_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::string request_;
    bool now_ = false, stop_ = false;
    Status status_;
    std::thread thread_;           // last: it uses everything above
};

} // namespace oss::directory
