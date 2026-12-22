// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// How many samples each address has been sent today, and how much of its daily budget of wide streams is used. Narrow
// streams, up to freeRate, are never counted against the budget. Needs no sockets and no clock of its own.
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace oss {

class DayBudget {
public:
    struct Use {
        std::string name;                       ///< what the client last called itself
        uint64_t samples = 0, counted = 0;      ///< all samples, and those of wide streams
        int64_t lastSeen = 0;                   ///< unix time
        bool outside = false;                   ///< from outside the home network when last seen
    };

    uint64_t daily = 2'764'800'000;             ///< samples of wide streams an address may have in a day; 0 is no limit
    uint32_t freeRate = 48000;                  ///< samples per second up to which a stream is free

    bool wide(uint32_t rate) const { return rate > freeRate; }
    bool spent(const std::string& ip) const;
    /// The first decimation stage (rate halved that many times) that is free, at most 9.
    uint32_t freeStage(uint32_t rate) const;

    /// Starts the day anew if it is another one. True if it was.
    bool setDay(const std::string& day);
    void seen(const std::string& ip, const std::string& name, bool outside, int64_t now);
    void add(const std::string& ip, uint64_t samples, bool counted, int64_t now);
    void giveBack(const std::string& ip);       ///< the whole budget is there again
    const std::map<std::string, Use>& today() const { return today_; }
    Use of(const std::string& ip) const { const auto it = today_.find(ip); return it == today_.end() ? Use{} : it->second; }

    std::string save() const;
    void load(std::string_view text);

private:
    Use& entry(const std::string& ip);
    std::string day_;
    std::map<std::string, Use> today_;
};

} // namespace oss
