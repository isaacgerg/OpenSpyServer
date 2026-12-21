// SPDX-License-Identifier: AGPL-3.0-only
#include "floor.h"

#include <algorithm>
#include <cmath>

namespace oss {

namespace {
constexpr size_t Segments = 4;          // FFTs taken from each block
constexpr double Smoothing = 0.02;      // of each bin from block to block: about half a second of 10 ms blocks
constexpr double UsedBand = 0.8;        // the middle of the band; a radio's own filter shapes the rest
constexpr double Quietest = 0.10;       // the floor is the level this fraction of the used bins lie below
}

FloorEstimator::FloorEstimator(size_t fftSize) : n_(fftSize), window_(fftSize), power_(fftSize, 0.0), fft_(fftSize), work_(fftSize)
{
    for (size_t i = 0; i < n_; i++) {
        window_[i] = float(0.5 - 0.5 * std::cos(2 * M_PI * double(i) / double(n_)));     // Hann
        windowPower_ += double(window_[i]) * double(window_[i]);
    }
    sorted_.reserve(n_);
}

void FloorEstimator::reset()
{
    std::fill(power_.begin(), power_.end(), 0.0);
    blocks_ = 0;
    weightSquares_ = 0;
    floor_ = 0;
}

void FloorEstimator::add(const cfloat* x, size_t n)
{
    if (n < n_) return;
    const size_t segments = std::min(Segments, n / n_);
    const size_t spare = n - segments * n_;
    std::vector<double>& now = sorted_;                          // borrowed: this block's spectrum
    now.assign(n_, 0.0);
    for (size_t s = 0; s < segments; s++) {
        const size_t start = s * n_ + (segments > 1 ? s * spare / (segments - 1) : 0);
        for (size_t i = 0; i < n_; i++) work_[i] = std::complex<double>(x[start + i]) * double(window_[i]);
        fft_.forward(work_.data());
        for (size_t k = 0; k < n_; k++) now[k] += std::norm(work_[k]);
    }
    // so scaled, a bin holding only noise reads the power of one sample of that noise
    const double scale = 1.0 / (double(segments) * windowPower_);
    const double alpha = std::max(1.0 / double(blocks_ + 1), Smoothing);
    for (size_t k = 0; k < n_; k++) power_[k] += alpha * (now[k] * scale - power_[k]);
    blocks_++;
    // How many independent spectra each smoothed bin is now the mean of: it says how far below the mean level the
    // quietest tenth of equally noisy bins lies, which is taken out again below.
    weightSquares_ = (1 - alpha) * (1 - alpha) * weightSquares_ + alpha * alpha;
    const double spectra = double(segments) / weightSquares_;

    const size_t half = size_t(UsedBand / 2 * double(n_));       // bins 0..half and n-half..n-1 are the middle of the band
    sorted_.clear();
    for (size_t k = 0; k <= half; k++) sorted_.push_back(power_[k]);
    for (size_t k = n_ - half; k < n_; k++) sorted_.push_back(power_[k]);
    const size_t at = size_t(Quietest * double(sorted_.size()));
    std::nth_element(sorted_.begin(), sorted_.begin() + long(at), sorted_.end());
    // The tenth-of-the-way point of a mean of that many spectra, relative to its mean (Wilson and Hilferty's
    // approximation, with -1.2816 the normal deviate for one tenth).
    const double spread = 1.0 / (9 * spectra);
    const double low = std::pow(1 - spread - 1.2816 * std::sqrt(spread), 3);
    floor_ = sorted_[at] / low;
}

} // namespace oss
