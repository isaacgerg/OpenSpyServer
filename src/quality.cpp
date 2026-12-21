// SPDX-License-Identifier: AGPL-3.0-only
#include "quality.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace oss {

std::optional<Quality> parseQuality(std::string_view s)
{
    const size_t colon = s.find(':');
    if (colon == std::string_view::npos) return std::nullopt;
    const std::string kind(s.substr(0, colon)), number(s.substr(colon + 1));
    if (number.empty()) return std::nullopt;
    char* end = nullptr;
    const double v = std::strtod(number.c_str(), &end);
    if (end != number.c_str() + number.size() || !std::isfinite(v)) return std::nullopt;
    Quality q;
    q.value = v;
    if (kind == "floor") { q.kind = Quality::Floor; if (v < -6 || v > 40) return std::nullopt; }
    else if (kind == "bits") { q.kind = Quality::Bits; if (v < 4 || v > 24 || v != std::floor(v)) return std::nullopt; }
    else return std::nullopt;
    return q;
}

std::string toString(const Quality& q)
{
    char b[48];
    std::snprintf(b, sizeof b, "%s:%g", q.kind == Quality::Floor ? "floor" : "bits", q.value);
    return b;
}

float StepChooser::next(double floorPower)
{
    constexpr float sixteenBit = 1.0f / 32768, finest = 1.0f / float(1 << 23), coarsest = 1.0f / 16;
    if (q_.kind == Quality::Bits) return std::ldexp(1.0f, 1 - int(q_.value));
    if (!(floorPower > 0)) return sixteenBit;
    // the floor's sigma of I or Q alone, in dB of full scale, less the quality's margin
    const double wanted = std::clamp(10 * std::log10(floorPower / 2) - q_.value, 20 * std::log10(double(finest)), 20 * std::log10(double(coarsest)));
    if (step_ == 0 || std::abs(wanted - stepDb_) >= 1.0) {
        stepDb_ = std::round(wanted * 2) / 2;
        step_ = std::clamp(float(std::pow(10.0, stepDb_ / 20)), finest, coarsest);
    }
    return step_;
}

} // namespace oss
