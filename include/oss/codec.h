// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The sample codec: IQ samples are rounded to multiples of a step size, and the resulting integers are packed with
// an adaptive Golomb-Rice code. docs/PROTOCOL.md has the exact bit layout.
#include <complex>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace oss {

using cfloat = std::complex<float>;

/// Largest magnitude a quantised value can have. Anything larger is clamped.
constexpr int32_t MaxQuantised = (1 << 30) - 1;

/// Rounds each I and Q to the nearest multiple of step. Writes 2n integers: out[2i] = I, out[2i+1] = Q.
/// NaN samples become 0.
void quantise(const cfloat* x, size_t n, float step, int32_t* out);

/// The inverse: sample i = (q[2i] + j q[2i+1]) * step.
void dequantise(const int32_t* q, size_t n, float step, cfloat* out);
/// Double-precision versions of the same two, used for transform coefficients.
void quantise(const std::complex<double>* x, size_t n, float step, int32_t* out);
void dequantise(const int32_t* q, size_t n, float step, std::complex<double>* out);

/// Rice-codes v[0..n) and appends the bytes to out.
void riceEncode(const int32_t* v, size_t n, std::vector<uint8_t>& out);

/// Decodes n integers. Returns false if the data is truncated or invalid. Never reads outside data[0..bytes),
/// whatever the input contains.
bool riceDecode(const uint8_t* data, size_t bytes, int32_t* out, size_t n);

/// An unscaled FFT of a fixed power-of-two size. Forward computes sum x[n] e^(-2 pi j k n / N).
class Fft {
public:
    explicit Fft(size_t n);
    size_t size() const { return n_; }
    void forward(std::complex<double>* x) const { run(x, false); }
    void inverse(std::complex<double>* x) const { run(x, true); }

private:
    void run(std::complex<double>* x, bool inverse) const;
    size_t n_;
    std::vector<std::complex<double>> turns_;     // e^(-2 pi j k / N), k < N/2
    std::vector<uint32_t> reversed_;
};

} // namespace oss
