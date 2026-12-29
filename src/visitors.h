// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Which addresses from outside the home network connected in the last 24 hours, and what became of them. Needs no
// sockets and no clock of its own.
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <string_view>

namespace oss {

class Visitors {
public:
    /// The most an address was in the window: a later, lesser visit does not change it.
    enum class Kind : int { Silent, Unknown, Web, Refused, Client };   ///< sent nothing; no known protocol; the web page; turned away; an SDR client

    struct Hour { int64_t first = 0, last = 0; uint32_t count = 0; };   ///< the connections that began in one clock hour
    struct Visitor {
        std::string name;                   ///< what an SDR client called itself
        Kind kind = Kind::Silent;
        std::deque<Hour> hours;             ///< oldest first, never empty
        int64_t first() const { return hours.front().first; }
        int64_t last() const { return hours.back().last; }
        uint32_t count() const { uint32_t n = 0; for (const Hour& h : hours) n += h.count; return n; }
    };

    /// The hours of v whose connections ended at or after t (empty when it has none), for a list since midnight.
    static Visitor since(const Visitor& v, int64_t t)
    {
        Visitor out{v.name, v.kind, {}};
        for (const Hour& h : v.hours) if (h.last >= t) out.hours.push_back(h);
        return out;
    }

    static constexpr int64_t Window = 24 * 3600;
    static constexpr size_t MaxAddresses = 2000;

    void connected(const std::string& ip, int64_t now);
    void became(const std::string& ip, Kind kind, const std::string& name = {});    ///< nothing for an address not here
    void prune(int64_t now);
    const std::map<std::string, Visitor>& all() const { return all_; }

    std::string save() const;
    void load(std::string_view text);

private:
    std::map<std::string, Visitor> all_;
};

/// The word for it in the page's data.
const char* toString(Visitors::Kind k);

} // namespace oss
