// SPDX-License-Identifier: AGPL-3.0-only
// Integer coder 1. The model and the range coder here are normative: docs/PROTOCOL.md says the same in pseudocode,
// and a change to either needs a new coder id.
#include <oss/arith.h>
#include <algorithm>
#include <bit>

namespace oss {
namespace {

constexpr uint32_t Top = 1u << 24;                  // the range is kept at least this large
constexpr int ProbBits = 11, AdaptShift = 5;
constexpr uint16_t ProbOne = 1 << ProbBits;
constexpr int Classes = 16;
constexpr int Positions = 21;                       // prefix and mantissa positions of 20 and more share one
constexpr int MaxLength = 29;                       // bit_width(MaxQuantised) - 1

/// The probability that a bit is 0, out of ProbOne.
using Prob = uint16_t;
void adapt0(Prob& p) { p = Prob(p + ((ProbOne - p) >> AdaptShift)); }
void adapt1(Prob& p) { p = Prob(p - (p >> AdaptShift)); }

/// Every probability of one block, indexed [component][class] and then by position.
struct Model {
    Prob zero[2][Classes];
    Prob prefix[2][Classes][Positions];
    Prob mant[2][Classes][Positions];
    Model()
    {
        std::fill_n(&zero[0][0], 2 * Classes, Prob(ProbOne / 2));
        std::fill_n(&prefix[0][0][0], 2 * Classes * Positions, Prob(ProbOne / 2));
        std::fill_n(&mant[0][0][0], 2 * Classes * Positions, Prob(ProbOne / 2));
    }
};

/// The class of v[i]: the bit length of the sum of the magnitudes of two earlier numbers of the same component.
/// Reads only v[0..i).
int classOf(const int32_t* v, size_t i, uint32_t pieceLog2)
{
    const size_t j = i / 2;                         // the sample, or the bin counted through the block
    int64_t a = 0, b = 0;
    if (pieceLog2 == 0) {
        if (j >= 1) a = v[i - 2];
        if (j >= 2) b = v[i - 4];
    } else {
        const size_t size = size_t(1) << pieceLog2;
        const size_t k = j & (size - 1);
        if (k >= 1) a = v[i - 2];                   // the bin below
        if (j >= size) b = v[i - 2 * size];         // the same bin of the piece before
        else if (k >= 2) b = v[i - 4];              // the first piece: two bins below
    }
    const uint64_t sum = uint64_t(a < 0 ? -a : a) + uint64_t(b < 0 ? -b : b);
    return std::min(Classes - 1, int(std::bit_width(sum)));
}

/// LZMA's range coder.
class Encoder {
public:
    explicit Encoder(std::vector<uint8_t>& out) : out_(out) {}

    void bit(Prob& p, uint32_t b)
    {
        const uint32_t bound = (range_ >> ProbBits) * p;
        if (!b) { range_ = bound; adapt0(p); }
        else { low_ += bound; range_ -= bound; adapt1(p); }
        normalise();
    }
    /// A bit that is as likely 0 as 1.
    void direct(uint32_t b)
    {
        range_ >>= 1;
        if (b) low_ += range_;
        normalise();
    }
    void finish() { for (int i = 0; i < 5; i++) shiftLow(); }

private:
    void normalise() { while (range_ < Top) { range_ <<= 8; shiftLow(); } }
    /// Sends the top byte of low. A byte of 0xFF is held back (only counted): a carry could still change it.
    void shiftLow()
    {
        if (low_ < 0xFF000000u || low_ >= (uint64_t(1) << 32)) {
            const uint8_t carry = uint8_t(low_ >> 32);
            out_.push_back(uint8_t(cache_ + carry));
            while (--cacheSize_) out_.push_back(uint8_t(0xFF + carry));
            cache_ = uint8_t(low_ >> 24);
        }
        cacheSize_++;
        low_ = (low_ & 0x00FFFFFFu) << 8;
    }

    std::vector<uint8_t>& out_;
    uint64_t low_ = 0;
    uint32_t range_ = 0xFFFFFFFFu;
    uint8_t cache_ = 0;
    uint64_t cacheSize_ = 1;
};

class Decoder {
public:
    Decoder(const uint8_t* data, size_t bytes) : data_(data), bytes_(bytes)
    {
        ok_ = bytes >= 5 && data[0] == 0;
        for (int i = 0; i < 5; i++) code_ = (code_ << 8) | next();
    }
    /// False once the data has proved bad or too short. Bits asked for after that mean nothing.
    bool ok() const { return ok_; }

    uint32_t bit(Prob& p)
    {
        const uint32_t bound = (range_ >> ProbBits) * p;
        uint32_t b = 0;
        if (code_ < bound) { range_ = bound; adapt0(p); }
        else { code_ -= bound; range_ -= bound; adapt1(p); b = 1; }
        normalise();
        return b;
    }
    uint32_t direct()
    {
        range_ >>= 1;
        const uint32_t b = code_ >= range_;
        if (b) code_ -= range_;
        normalise();
        return b;
    }

private:
    uint8_t next()
    {
        if (at_ < bytes_) return data_[at_++];
        ok_ = false;
        return 0;
    }
    void normalise() { while (range_ < Top) { range_ <<= 8; code_ = (code_ << 8) | next(); } }

    const uint8_t* data_;
    size_t bytes_, at_ = 0;
    uint32_t range_ = 0xFFFFFFFFu, code_ = 0;
    bool ok_ = true;
};

} // namespace

void arithEncode(const int32_t* v, size_t n, uint32_t pieceLog2, std::vector<uint8_t>& out)
{
    Model model;
    Encoder coder(out);
    for (size_t i = 0; i < n; i++) {
        const int comp = int(i & 1), c = classOf(v, i, pieceLog2);
        coder.bit(model.zero[comp][c], v[i] != 0);
        if (v[i] == 0) continue;
        coder.direct(v[i] < 0);
        const uint32_t m = v[i] < 0 ? 0u - uint32_t(v[i]) : uint32_t(v[i]);
        const int length = int(std::bit_width(m)) - 1;              // the bits below the top one
        Prob* prefix = model.prefix[comp][c];
        for (int t = 0; t < length; t++) coder.bit(prefix[std::min(t, Positions - 1)], 1);
        coder.bit(prefix[std::min(length, Positions - 1)], 0);
        if (length == 0) continue;
        coder.bit(model.mant[comp][c][std::min(length, Positions - 1)], (m >> (length - 1)) & 1);
        for (int s = length - 2; s >= 0; s--) coder.direct((m >> s) & 1);
    }
    coder.finish();
}

bool arithDecode(const uint8_t* data, size_t bytes, int32_t* out, size_t n, uint32_t pieceLog2)
{
    Model model;
    Decoder coder(data, bytes);
    for (size_t i = 0; i < n && coder.ok(); i++) {
        const int comp = int(i & 1), c = classOf(out, i, pieceLog2);
        if (!coder.bit(model.zero[comp][c])) { out[i] = 0; continue; }
        const uint32_t negative = coder.direct();
        Prob* prefix = model.prefix[comp][c];
        int length = 0;
        while (coder.bit(prefix[std::min(length, Positions - 1)]))
            if (++length > MaxLength) return false;
        uint32_t m = 1;
        if (length > 0) {
            m = 2 | coder.bit(model.mant[comp][c][std::min(length, Positions - 1)]);
            for (int s = length - 2; s >= 0; s--) m = (m << 1) | coder.direct();
        }
        out[i] = negative ? -int32_t(m) : int32_t(m);
    }
    return coder.ok();
}

namespace {

/// Shared Re/Im probability model for coder 2 (arith2).
struct Model2 {
    Prob zero[Classes];
    Prob prefix[Classes][Positions];
    Prob mant[Classes][Positions];
    Model2()
    {
        std::fill_n(&zero[0], Classes, Prob(ProbOne / 2));
        std::fill_n(&prefix[0][0], Classes * Positions, Prob(ProbOne / 2));
        std::fill_n(&mant[0][0], Classes * Positions, Prob(ProbOne / 2));
    }
};

inline uint64_t abs64(int32_t x) { return x < 0 ? uint64_t(-int64_t(x)) : uint64_t(x); }

/// Complex-neighbor class for coder 2: pools |Re|+|Im| from already-decoded neighbors and uses Re[k] when coding Im[k].
int classOf2(const int32_t* v, size_t i, uint32_t pieceLog2)
{
    const size_t j = i >> 1;
    uint64_t sum = 0;
    unsigned cnt = 0;
    if (i & 1) {
        sum += abs64(v[i - 1]) * 2;
        cnt += 2;
    }
    if (pieceLog2 == 0) {
        if (j >= 1) { const size_t b = (j - 1) << 1; sum += abs64(v[b]) + abs64(v[b + 1]); cnt += 2; }
        if (j >= 2) { const size_t b = (j - 2) << 1; sum += abs64(v[b]) + abs64(v[b + 1]); cnt += 2; }
    } else {
        const size_t size = size_t(1) << pieceLog2;
        const size_t k = j & (size - 1);
        if (k >= 1) { const size_t b = (j - 1) << 1; sum += abs64(v[b]) + abs64(v[b + 1]); cnt += 2; }
        if (j >= size) {
            const size_t b = (j - size) << 1;
            sum += abs64(v[b]) + abs64(v[b + 1]);
            cnt += 2;
            if (j >= 2 * size) {
                const size_t b2 = (j - 2 * size) << 1;
                sum += abs64(v[b2]) + abs64(v[b2 + 1]);
                cnt += 2;
            }
        } else if (k >= 2) {
            const size_t b = (j - 2) << 1;
            sum += abs64(v[b]) + abs64(v[b + 1]);
            cnt += 2;
        }
    }
    if (cnt > 0) sum = (sum * 2 + (cnt >> 1)) / cnt;
    return std::min(Classes - 1, int(std::bit_width(sum)));
}

} // namespace

void arith2Encode(const int32_t* v, size_t n, uint32_t pieceLog2, std::vector<uint8_t>& out)
{
    Model2 model;
    Encoder coder(out);
    for (size_t i = 0; i < n; i++) {
        const int c = classOf2(v, i, pieceLog2);
        coder.bit(model.zero[c], v[i] != 0);
        if (v[i] == 0) continue;
        coder.direct(v[i] < 0);
        const uint32_t m = v[i] < 0 ? 0u - uint32_t(v[i]) : uint32_t(v[i]);
        const int length = int(std::bit_width(m)) - 1;
        Prob* prefix = model.prefix[c];
        for (int t = 0; t < length; t++) coder.bit(prefix[std::min(t, Positions - 1)], 1);
        coder.bit(prefix[std::min(length, Positions - 1)], 0);
        if (length == 0) continue;
        coder.bit(model.mant[c][std::min(length, Positions - 1)], (m >> (length - 1)) & 1);
        for (int s = length - 2; s >= 0; s--) coder.direct((m >> s) & 1);
    }
    coder.finish();
}

bool arith2Decode(const uint8_t* data, size_t bytes, int32_t* out, size_t n, uint32_t pieceLog2)
{
    Model2 model;
    Decoder coder(data, bytes);
    for (size_t i = 0; i < n && coder.ok(); i++) {
        const int c = classOf2(out, i, pieceLog2);
        if (!coder.bit(model.zero[c])) { out[i] = 0; continue; }
        const uint32_t negative = coder.direct();
        Prob* prefix = model.prefix[c];
        int length = 0;
        while (coder.bit(prefix[std::min(length, Positions - 1)]))
            if (++length > MaxLength) return false;
        uint32_t m = 1;
        if (length > 0) {
            m = 2 | coder.bit(model.mant[c][std::min(length, Positions - 1)]);
            for (int s = length - 2; s >= 0; s--) m = (m << 1) | coder.direct();
        }
        out[i] = negative ? -int32_t(m) : int32_t(m);
    }
    return coder.ok();
}

void arithMaskEncode(const uint8_t* bits, size_t n, std::vector<uint8_t>& out)
{
    Prob probs[4];
    std::fill_n(probs, 4, Prob(ProbOne / 2));
    Encoder coder(out);
    unsigned ctx = 0;
    for (size_t i = 0; i < n; i++) {
        const uint32_t b = bits[i] ? 1u : 0u;
        coder.bit(probs[ctx], b);
        ctx = ((ctx << 1) | b) & 3u;
    }
    coder.finish();
}

bool arithMaskDecode(const uint8_t* data, size_t bytes, uint8_t* out, size_t n)
{
    Prob probs[4];
    std::fill_n(probs, 4, Prob(ProbOne / 2));
    Decoder coder(data, bytes);
    unsigned ctx = 0;
    for (size_t i = 0; i < n && coder.ok(); i++) {
        const uint32_t b = coder.bit(probs[ctx]);
        out[i] = uint8_t(b);
        ctx = ((ctx << 1) | b) & 3u;
    }
    return coder.ok();
}

} // namespace oss
