// SPDX-License-Identifier: AGPL-3.0-only
#include "budget.h"
#include <algorithm>
#include <sstream>

namespace oss {

namespace { constexpr size_t MaxAddresses = 10000; }

bool DayBudget::spent(const std::string& ip) const
{
    const auto it = today_.find(ip);
    return daily > 0 && it != today_.end() && it->second.counted >= daily;
}

uint32_t DayBudget::freeStage(uint32_t rate) const
{
    uint32_t stage = 0;
    while (stage < 9 && wide(rate >> stage)) stage++;
    return stage;
}

bool DayBudget::setDay(const std::string& day)
{
    if (day == day_) return false;
    day_ = day;
    today_.clear();
    return true;
}

DayBudget::Use& DayBudget::entry(const std::string& ip)
{
    if (const auto it = today_.find(ip); it != today_.end()) return it->second;
    if (today_.size() >= MaxAddresses)          // make room at the cost of whoever used least
        today_.erase(std::min_element(today_.begin(), today_.end(), [](const auto& a, const auto& b) { return a.second.counted < b.second.counted; }));
    return today_[ip];
}

void DayBudget::seen(const std::string& ip, const std::string& name, bool outside, int64_t now)
{
    Use& u = entry(ip);
    u.name.clear();
    for (const char ch : name.substr(0, 64)) u.name += uint8_t(ch) < 32 ? ' ' : ch;
    u.outside = outside;
    u.lastSeen = now;
}

void DayBudget::add(const std::string& ip, uint64_t samples, bool counted, int64_t now)
{
    Use& u = entry(ip);
    u.samples += samples;
    if (counted) u.counted += samples;
    u.lastSeen = now;
}

void DayBudget::giveBack(const std::string& ip)
{
    if (const auto it = today_.find(ip); it != today_.end()) it->second.counted = 0;
}

std::string DayBudget::save() const
{
    std::string s = day_ + "\n";
    for (const auto& [ip, u] : today_)
        s += ip + " " + std::to_string(u.samples) + " " + std::to_string(u.counted) + " " + std::to_string(u.lastSeen) + (u.outside ? " 1 " : " 0 ") + u.name + "\n";
    return s;
}

void DayBudget::load(std::string_view text)
{
    std::istringstream in{std::string(text)};
    std::string line;
    if (!std::getline(in, line)) return;
    day_ = line;
    today_.clear();
    while (today_.size() < MaxAddresses && std::getline(in, line)) {
        std::istringstream row(line);
        std::string ip;
        Use u;
        if (!(row >> ip >> u.samples >> u.counted >> u.lastSeen >> u.outside)) continue;
        row.get();
        std::getline(row, u.name);
        today_[ip] = u;
    }
}

} // namespace oss
