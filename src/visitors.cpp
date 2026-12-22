// SPDX-License-Identifier: AGPL-3.0-only
#include "visitors.h"
#include <algorithm>
#include <sstream>

namespace oss {

const char* toString(Visitors::Kind k)
{
    switch (k) {
    case Visitors::Kind::Client: return "client";
    case Visitors::Kind::Refused: return "refused";
    case Visitors::Kind::Web: return "web";
    case Visitors::Kind::Unknown: return "unknown";
    case Visitors::Kind::Silent: break;
    }
    return "silent";
}

void Visitors::connected(const std::string& ip, int64_t now)
{
    if (all_.size() >= MaxAddresses && !all_.count(ip))     // the least interesting makes room, of those the one gone longest
        all_.erase(std::min_element(all_.begin(), all_.end(), [](const auto& a, const auto& b) {
            return a.second.kind != b.second.kind ? a.second.kind < b.second.kind : a.second.last() < b.second.last();
        }));
    auto& hours = all_[ip].hours;
    if (hours.empty() || hours.back().first / 3600 != now / 3600) hours.push_back({now, now, 0});
    hours.back().last = now;
    hours.back().count++;
    while (hours.size() > 25) hours.pop_front();
}

void Visitors::became(const std::string& ip, Kind kind, const std::string& name)
{
    const auto it = all_.find(ip);
    if (it == all_.end()) return;
    it->second.kind = std::max(it->second.kind, kind);
    if (name.empty()) return;
    it->second.name.clear();
    for (const char ch : name.substr(0, 64)) it->second.name += uint8_t(ch) < 32 ? ' ' : ch;
}

void Visitors::prune(int64_t now)
{
    for (auto it = all_.begin(); it != all_.end();) {
        auto& hours = it->second.hours;
        while (!hours.empty() && hours.front().last <= now - Window) hours.pop_front();
        it = hours.empty() ? all_.erase(it) : std::next(it);
    }
}

/// A line for each address: address, kind, number of hours, then first, last and count of each, then the name.
std::string Visitors::save() const
{
    std::string s;
    for (const auto& [ip, v] : all_) {
        s += ip + " " + std::to_string(int(v.kind)) + " " + std::to_string(v.hours.size());
        for (const Hour& h : v.hours) s += " " + std::to_string(h.first) + " " + std::to_string(h.last) + " " + std::to_string(h.count);
        s += " " + v.name + "\n";
    }
    return s;
}

void Visitors::load(std::string_view text)
{
    all_.clear();
    std::istringstream in{std::string(text)};
    for (std::string line; all_.size() < MaxAddresses && std::getline(in, line);) {
        std::istringstream row(line);
        std::string ip;
        int kind = 0;
        size_t n = 0;
        if (!(row >> ip >> kind >> n) || kind < 0 || kind > int(Kind::Client) || n < 1 || n > 25) continue;
        Visitor v;
        v.kind = Kind(kind);
        for (Hour h; v.hours.size() < n && row >> h.first >> h.last >> h.count;) v.hours.push_back(h);
        if (v.hours.size() != n) continue;
        row.get();
        std::getline(row, v.name);
        all_[ip] = std::move(v);
    }
}

} // namespace oss
