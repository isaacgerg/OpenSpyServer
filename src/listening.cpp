// SPDX-License-Identifier: AGPL-3.0-only
#include "listening.h"
#include <algorithm>
#include <sstream>

namespace oss {

void Listening::add(int64_t day, const What& what, uint32_t seconds)
{
    auto& d = days_[day];
    if (d.size() >= MaxPerDay && !d.count(what))        // the least listened to makes room
        d.erase(std::min_element(d.begin(), d.end(), [](const auto& a, const auto& b) { return a.second < b.second; }));
    d[what] += seconds;
}

void Listening::prune(int64_t today)
{
    while (!days_.empty() && days_.begin()->first <= today - KeepDays) days_.erase(days_.begin());
}

std::vector<Listening::Row> Listening::sums(int64_t today, int days, const ToUtc& toUtc, size_t most) const
{
    std::map<std::pair<What, int>, uint64_t> all;       // an hour is another one in UTC when the clocks have changed
    for (auto it = days_.upper_bound(today - days); it != days_.end(); ++it)
        for (const auto& [what, seconds] : it->second) all[{what, toUtc ? toUtc(it->first, what.hour) : what.hour}] += seconds;
    std::vector<Row> rows;
    for (const auto& [key, seconds] : all) rows.push_back({key.first, seconds, key.second});
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.seconds > b.seconds; });
    if (rows.size() > most) rows.resize(most);
    return rows;
}

/// A line for each: day, hour, kHz, rate, outside, seconds.
std::string Listening::save() const
{
    std::string s;
    for (const auto& [day, d] : days_)
        for (const auto& [w, seconds] : d)
            s += std::to_string(day) + " " + std::to_string(w.hour) + " " + std::to_string(w.khz) + " " + std::to_string(w.rate) + (w.outside ? " 1 " : " 0 ") + std::to_string(seconds) + "\n";
    return s;
}

void Listening::load(std::string_view text)
{
    days_.clear();
    std::istringstream in{std::string(text)};
    for (std::string line; std::getline(in, line);) {
        std::istringstream row(line);
        int64_t day = 0, seconds = 0;
        What w;
        if (!(row >> day >> w.hour >> w.khz >> w.rate >> w.outside >> seconds) || day < 0 || w.hour < 0 || w.hour > 23 || seconds <= 0 || seconds > 1'000'000'000) continue;
        if (!days_.count(day) && days_.size() >= size_t(KeepDays)) continue;
        auto& d = days_[day];
        if (d.size() < MaxPerDay) d[w] = uint64_t(seconds);
    }
}

uint32_t Dwell::tick(uint32_t khz, uint32_t rate, uint32_t seconds)
{
    if (khz != khz_ || rate != rate_) { khz_ = khz; rate_ = rate; seconds_ = 0; }
    const uint32_t before = seconds_;
    seconds_ += seconds;
    return seconds_ < Least ? 0 : before < Least ? seconds_ : seconds;
}

} // namespace oss
