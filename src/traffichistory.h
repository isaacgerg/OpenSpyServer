// SPDX-License-Identifier: AGPL-3.0-only
// What one client was sent over the last ten minutes, for the traffic graph of the status page.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>

namespace oss {

/// The mean rate in each interval of five seconds. The intervals lie on the clock, the same for every client, and each
/// is worked out once, when it is over: a point on the graph moves to the left and never changes.
class TrafficHistory {
public:
    static constexpr uint32_t StepSec = 5;
    static constexpr size_t Points = 600 / StepSec + 1;

    void start(double now) { from_ = now; interval_ = intervalOf(now); }

    /// To be called about once a second with all the bytes sent so far.
    void tick(double now, uint64_t sentBytes)
    {
        const int64_t interval = intervalOf(now);
        if (interval <= interval_) return;
        const auto missed = size_t(std::min<int64_t>(interval - interval_, int64_t(Points)));
        interval_ = interval;
        if (now - from_ < 1) return;             // it has only just connected: this goes with the next interval
        mbps_.insert(mbps_.end(), missed, 8e-6 * double(sentBytes - bytes_) / (now - from_));
        while (mbps_.size() > Points) mbps_.pop_front();
        from_ = now;
        bytes_ = sentBytes;
    }

    const std::deque<double>& mbps() const { return mbps_; }     // the oldest first

private:
    static int64_t intervalOf(double now) { return int64_t(std::floor(now / StepSec)); }
    double from_ = 0;
    int64_t interval_ = 0;
    uint64_t bytes_ = 0;
    std::deque<double> mbps_;
};

} // namespace oss
