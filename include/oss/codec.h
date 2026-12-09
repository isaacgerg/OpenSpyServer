#pragma once
// The sample coder: IQ samples are rounded to whole multiples of a step, and the whole numbers are packed with an
// adaptive Golomb-Rice code. docs/PROTOCOL.md describes the bits exactly.
#include <complex>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace oss {

using cfloat = std::complex<float>;

/// The largest magnitude a rounded sample may have; larger ones are clamped to it.
constexpr int32_t MaxQuantised = (1 << 30) - 1;

/// Rounds each I and Q to the nearest whole multiple of step: out[2i] = I, out[2i+1] = Q (2n numbers).
/// A sample that is not a number becomes 0.
void quantise(const cfloat* x, size_t n, float step, int32_t* out);

/// The samples back: (q[2i] + j q[2i+1]) * step.
void dequantise(const int32_t* q, size_t n, float step, cfloat* out);
/// The same two for numbers held more finely (the transform's).
void quantise(const std::complex<double>* x, size_t n, float step, int32_t* out);
void dequantise(const int32_t* q, size_t n, float step, std::complex<double>* out);

/// Appends the Rice code of v[0..n) to out.
void riceEncode(const int32_t* v, size_t n, std::vector<uint8_t>& out);

/// Reads n numbers from a Rice code. false when the data ends early or is not a valid code. Never reads outside
/// data[0..bytes), whatever the data holds.
bool riceDecode(const uint8_t* data, size_t bytes, int32_t* out, size_t n);

/// A fast Fourier transform of one size (a power of two), without scaling: forward is sum x[n] e^(-2 pi j k n / N).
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
