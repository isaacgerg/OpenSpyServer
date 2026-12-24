// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// How long which frequencies were listened to, by day and hour, for the chart of the web page. Holds no addresses.
// Needs no sockets and no clock of its own.
#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace oss {

class Listening {
public:
    struct What {
        int hour = 0;               ///< 0 to 23, the server's own time
        uint32_t khz = 0;           ///< the middle of the stream
        uint32_t rate = 0;          ///< its samples per second, which is its width
        bool outside = false;       ///< by somebody outside the home network
        auto operator<=>(const What&) const = default;
    };
    struct Row { What what; uint64_t seconds = 0; int utcHour = 0; };
    /// The hour in UTC of an hour of a day by the server's own time.
    using ToUtc = std::function<int(int64_t day, int hour)>;

    static constexpr int KeepDays = 90;
    static constexpr size_t MaxPerDay = 1000;

    /// `day` counts days, in any way that goes up by one each day.
    void add(int64_t day, const What& what, uint32_t seconds);
    void prune(int64_t today);
    /// The sums over the last `days` days, today included; the longest `most` of them.
    std::vector<Row> sums(int64_t today, int days, const ToUtc& toUtc = {}, size_t most = 5000) const;
    int64_t firstDay() const { return days_.empty() ? -1 : days_.begin()->first; }

    std::string save() const;
    void load(std::string_view text);

private:
    std::map<int64_t, std::map<What, uint64_t>> days_;
};

/// How long one client has stayed where it is. Time counts once it stayed for 10 seconds, those included, so that
/// tuning across a band does not.
class Dwell {
public:
    static constexpr uint32_t Least = 10;
    /// A second or so of listening. The seconds to count now, 0 while it has not stayed long enough.
    uint32_t tick(uint32_t khz, uint32_t rate, uint32_t seconds);
    void stop() { seconds_ = 0; }

private:
    uint32_t khz_ = 0, rate_ = 0, seconds_ = 0;
};

} // namespace oss
