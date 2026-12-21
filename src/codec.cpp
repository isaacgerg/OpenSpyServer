// SPDX-License-Identifier: AGPL-3.0-only
#include <oss/codec.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

namespace oss {

namespace {

constexpr size_t Chunk = 256;        // numbers that share one Rice parameter
constexpr unsigned ParamBits = 5;    // the parameter k, 0..30, is sent in this many bits
constexpr unsigned MaxParam = 30;
constexpr unsigned Escape = 24;      // this many 1 bits in a row: the number follows as 32 plain bits

inline uint32_t zigzag(int32_t v) { return (uint32_t(v) << 1) ^ uint32_t(v >> 31); }   // 0, -1, 1, -2 ... -> 0, 1, 2, 3 ...
inline int32_t unzigzag(uint32_t u) { return int32_t(u >> 1) ^ -int32_t(u & 1); }

class BitWriter {
public:
    explicit BitWriter(std::vector<uint8_t>& out) : out_(out) {}
    void put(uint32_t value, unsigned bits)          // the low `bits` bits of value, most significant first; bits <= 32
    {
        if (bits == 0) return;
        const uint64_t mask = bits == 32 ? 0xFFFFFFFFull : (1ull << bits) - 1;
        acc_ = (acc_ << bits) | (uint64_t(value) & mask);
        n_ += bits;
        while (n_ >= 8) { out_.push_back(uint8_t(acc_ >> (n_ - 8))); n_ -= 8; }
    }
    void flush() { if (n_) { out_.push_back(uint8_t(acc_ << (8 - n_))); n_ = 0; } }   // the last byte is filled with 0 bits

private:
    std::vector<uint8_t>& out_;
    uint64_t acc_ = 0;
    unsigned n_ = 0;
};

class BitReader {
public:
    BitReader(const uint8_t* p, size_t bytes) : p_(p), end_(p + bytes) {}
    bool ok() const { return ok_; }
    uint32_t get(unsigned bits)                      // bits <= 32
    {
        if (bits == 0) return 0;
        if (n_ < bits) { fill(); if (n_ < bits) { ok_ = false; return 0; } }
        const uint32_t v = uint32_t(acc_ >> (64 - bits));
        acc_ <<= bits; n_ -= bits;
        return v;
    }
    /// The number of 1 bits before the next 0 bit, which is taken too; at most limit, and then no 0 bit is taken.
    unsigned ones(unsigned limit)
    {
        unsigned count = 0;
        for (;;) {
            if (n_ == 0) { fill(); if (n_ == 0) { ok_ = false; return count; } }
            const unsigned lead = unsigned(std::countl_one(acc_));       // bits past n_ are 0, so lead <= n_
            const unsigned take = std::min(lead, limit - count);
            acc_ = take == 64 ? 0 : acc_ << take;
            n_ -= take; count += take;
            if (count == limit) return count;
            if (n_ > 0) { acc_ <<= 1; n_ -= 1; return count; }           // the 0 bit that ends the run
        }
    }

private:
    void fill() { while (n_ <= 56 && p_ < end_) { acc_ |= uint64_t(*p_++) << (56 - n_); n_ += 8; } }
    const uint8_t* p_;
    const uint8_t* end_;
    uint64_t acc_ = 0;       // the next bits, from the top
    unsigned n_ = 0;         // how many of them are real
    bool ok_ = true;
};

inline uint64_t costOf(uint32_t u, unsigned k)
{
    const uint32_t q = u >> k;
    return q < Escape ? q + 1 + k : Escape + 32;
}

/// The parameter that codes these numbers in the fewest bits, looked for around the size of the middle number (so
/// that a few very large ones, which the escape takes care of, do not set it).
unsigned bestParam(const uint32_t* u, size_t n)
{
    unsigned lengths[33] = {};
    for (size_t i = 0; i < n; i++) lengths[std::bit_width(u[i])]++;
    unsigned median = 0;
    for (size_t seen = 0; median < 32; median++) { seen += lengths[median]; if (2 * seen >= n) break; }
    const unsigned lo = median > 2 ? median - 2 : 0, hi = std::min(median + 1, MaxParam);
    unsigned best = lo;
    uint64_t bestCost = ~0ull;
    for (unsigned k = lo; k <= hi; k++) {
        uint64_t c = 0;
        for (size_t i = 0; i < n; i++) c += costOf(u[i], k);
        if (c < bestCost) { bestCost = c; best = k; }
    }
    return best;
}

inline int32_t roundToStep(double v, double inverse)
{
    const double s = v * inverse;
    if (!(s == s)) return 0;
    if (s >= double(MaxQuantised)) return MaxQuantised;
    if (s <= -double(MaxQuantised)) return -MaxQuantised;
    return int32_t(std::lrint(s));
}

} // namespace

void quantise(const cfloat* x, size_t n, float step, int32_t* out)
{
    const double inverse = 1.0 / double(step);
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = roundToStep(x[i].real(), inverse);
        out[2 * i + 1] = roundToStep(x[i].imag(), inverse);
    }
}

void dequantise(const int32_t* q, size_t n, float step, cfloat* out)
{
    for (size_t i = 0; i < n; i++) out[i] = cfloat(float(q[2 * i]) * step, float(q[2 * i + 1]) * step);
}

void quantise(const std::complex<double>* x, size_t n, float step, int32_t* out)
{
    const double inverse = 1.0 / double(step);
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = roundToStep(x[i].real(), inverse);
        out[2 * i + 1] = roundToStep(x[i].imag(), inverse);
    }
}

void dequantise(const int32_t* q, size_t n, float step, std::complex<double>* out)
{
    for (size_t i = 0; i < n; i++) out[i] = std::complex<double>(double(q[2 * i]) * double(step), double(q[2 * i + 1]) * double(step));
}

Fft::Fft(size_t n) : n_(n), turns_(n / 2), reversed_(n)
{
    for (size_t k = 0; k < n / 2; k++) turns_[k] = std::polar(1.0, -2 * std::numbers::pi * double(k) / double(n));
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        reversed_[i] = uint32_t(j);
    }
}

void Fft::run(std::complex<double>* x, bool inverse) const
{
    for (size_t i = 1; i < n_; i++) if (i < reversed_[i]) std::swap(x[i], x[reversed_[i]]);
    for (size_t len = 2; len <= n_; len <<= 1) {
        const size_t half = len / 2, stride = n_ / len;
        for (size_t i = 0; i < n_; i += len)
            for (size_t k = 0; k < half; k++) {
                const std::complex<double> w = inverse ? std::conj(turns_[k * stride]) : turns_[k * stride];
                const std::complex<double> u = x[i + k];
                const std::complex<double> v(x[i + k + half].real() * w.real() - x[i + k + half].imag() * w.imag(),
                                             x[i + k + half].real() * w.imag() + x[i + k + half].imag() * w.real());
                x[i + k] = u + v;
                x[i + k + half] = u - v;
            }
    }
}

void riceEncode(const int32_t* v, size_t n, std::vector<uint8_t>& out)
{
    BitWriter w(out);
    uint32_t u[Chunk];
    for (size_t at = 0; at < n; at += Chunk) {
        const size_t m = std::min(Chunk, n - at);
        for (size_t i = 0; i < m; i++) u[i] = zigzag(std::clamp(v[at + i], -MaxQuantised, MaxQuantised));
        const unsigned k = bestParam(u, m);
        w.put(k, ParamBits);
        for (size_t i = 0; i < m; i++) {
            const uint32_t q = u[i] >> k;
            if (q < Escape) {
                w.put((1u << (q + 1)) - 2, q + 1);       // q ones and a zero
                w.put(u[i], k);
            } else {
                w.put((1u << Escape) - 1, Escape);
                w.put(u[i], 32);
            }
        }
    }
    w.flush();
}

bool riceDecode(const uint8_t* data, size_t bytes, int32_t* out, size_t n)
{
    BitReader r(data, bytes);
    constexpr uint64_t largest = 2ull * uint64_t(MaxQuantised) + 1;      // of a zigzagged number
    for (size_t at = 0; at < n; at += Chunk) {
        const size_t m = std::min(Chunk, n - at);
        const unsigned k = r.get(ParamBits);
        if (!r.ok() || k > MaxParam) return false;
        for (size_t i = 0; i < m; i++) {
            const unsigned q = r.ones(Escape);
            const uint64_t u = q == Escape ? r.get(32) : (uint64_t(q) << k) | r.get(k);
            if (!r.ok() || u > largest) return false;
            out[at + i] = unzigzag(uint32_t(u));
        }
    }
    return true;
}

} // namespace oss
