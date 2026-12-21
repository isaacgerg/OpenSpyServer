// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The band's noise floor, from the samples themselves: the quietest tenth of the spectrum, smoothed over about half
// a second. The sample coder's step is set from it (quality.h).
#include <cstddef>
#include <vector>
#include <oss/codec.h>

namespace oss {

class FloorEstimator {
public:
    explicit FloorEstimator(size_t fftSize = 1024);
    /// Looks at a block of samples (any length; blocks shorter than the FFT are ignored).
    void add(const cfloat* x, size_t n);
    /// The power of one complex sample of the floor: what E|x|^2 would be if the whole band were as quiet as its
    /// quietest tenth. 0 until a block has been looked at.
    double floorPower() const { return floor_; }
    void reset();

private:
    size_t n_;
    std::vector<float> window_;
    double windowPower_ = 0;
    std::vector<double> power_;      // each bin, smoothed
    Fft fft_;
    std::vector<std::complex<double>> work_;
    std::vector<double> sorted_;
    size_t blocks_ = 0;
    double weightSquares_ = 0;       // sum of the squared weights the blocks so far have in power_
    double floor_ = 0;
};

} // namespace oss
