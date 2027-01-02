// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// How finely the samples are rounded: relative to the band's noise floor, or to a fixed number of bits.
#include <optional>
#include <string>
#include <string_view>

namespace oss {

struct Quality {
    enum Kind { Floor, Bits } kind = Floor;
    /// Floor: the step is this many dB below the floor's own sigma (of I or Q alone). 0 adds 0.35 dB of noise to
    /// the floor, 6 adds 0.09 dB. Bits: the step is that of a signed sample of this many bits.
    double value = 6;
    bool operator==(const Quality&) const = default;
};

/// "floor:6", "floor:0", "floor:-3", "bits:16". Floor -9..40, bits 4..24; nothing else.
std::optional<Quality> parseQuality(std::string_view s);
std::string toString(const Quality& q);

/// Chooses each block's step. For Floor the step follows the floor in half-dB stages, and only when the floor has
/// moved by a dB or more, so it is steady while the band is.
class StepChooser {
public:
    static constexpr float Finest = 1.0f / float(1 << 23);
    /// `finest`: a Floor step is never smaller. What is finer than the radio measures only costs bits.
    explicit StepChooser(Quality q = {}, float finest = Finest) : q_(q), finest_(finest) {}
    void setQuality(Quality q) { if (!(q == q_)) { q_ = q; step_ = 0; } }
    const Quality& quality() const { return q_; }
    /// floorPower: FloorEstimator::floorPower(); 0 (not known yet) gives the 16-bit step.
    float next(double floorPower);

private:
    Quality q_;
    float finest_;
    float step_ = 0;
    double stepDb_ = 0;
};

} // namespace oss
