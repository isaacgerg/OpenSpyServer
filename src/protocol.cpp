#include <oss/protocol.h>

#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>

namespace oss {

namespace {
inline void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = uint8_t(v >> (8 * i)); }
inline void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = uint8_t(v >> (8 * i)); }
inline uint32_t get32(const uint8_t* p) { uint32_t v = 0; for (int i = 0; i < 4; i++) v |= uint32_t(p[i]) << (8 * i); return v; }
inline uint64_t get64(const uint8_t* p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v |= uint64_t(p[i]) << (8 * i); return v; }
inline void putFloat(uint8_t* p, float f) { uint32_t v; std::memcpy(&v, &f, 4); put32(p, v); }
inline float getFloat(const uint8_t* p) { const uint32_t v = get32(p); float f; std::memcpy(&f, &v, 4); return f; }
}

void writeMsgHeader(uint8_t* p, Msg type, uint32_t length)
{
    p[0] = 'O'; p[1] = 'S'; p[2] = uint8_t(type); p[3] = 0;
    put32(p + 4, length);
}

Parse readMsgHeader(const uint8_t* p, size_t n, MsgHeader& h)
{
    if ((n >= 1 && p[0] != 'O') || (n >= 2 && p[1] != 'S')) return Parse::Bad;
    if (n < MsgHeaderSize) return Parse::NeedMore;
    const uint32_t length = get32(p + 4);
    if (length > MaxPayload) return Parse::Bad;
    h.type = Msg(p[2]);
    h.length = length;
    return Parse::Ok;
}

std::vector<uint8_t> message(Msg type, const void* payload, size_t n)
{
    std::vector<uint8_t> m(MsgHeaderSize + n);
    writeMsgHeader(m.data(), type, uint32_t(n));
    if (n) std::memcpy(m.data() + MsgHeaderSize, payload, n);
    return m;
}

std::string encodeFields(const Fields& f)
{
    std::string s;
    for (const auto& [key, value] : f) {
        s += key; s += '=';
        for (char c : value) s += (c == '\n' || c == '\r') ? ' ' : c;
        s += '\n';
    }
    return s;
}

Fields parseFields(std::string_view text)
{
    Fields f;
    while (!text.empty()) {
        const size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        f.emplace_back(std::string(line.substr(0, eq)), std::string(line.substr(eq + 1)));
    }
    return f;
}

const std::string* find(const Fields& f, std::string_view key)
{
    for (auto it = f.rbegin(); it != f.rend(); ++it) if (it->first == key) return &it->second;
    return nullptr;
}

std::vector<uint8_t> textMessage(Msg type, const Fields& f)
{
    const std::string s = encodeFields(f);
    return message(type, s.data(), s.size());
}

void writeIqHeader(uint8_t* p, const IqHeader& h)
{
    std::memset(p, 0, IqHeaderSize);
    put64(p, h.sampleIndex);
    put64(p + 8, uint64_t(h.timeNs));
    put32(p + 16, h.epoch);
    put32(p + 20, h.count);
    putFloat(p + 24, h.step);
    putFloat(p + 28, h.floorDb);
    put32(p + 32, h.clipped);
    put32(p + 36, h.lostBefore);
    p[40] = h.codec;
    p[41] = h.flags;
    p[42] = h.transformLog2;
}

bool readIqHeader(const uint8_t* p, size_t n, IqHeader& h)
{
    if (n < IqHeaderSize) return false;
    h.sampleIndex = get64(p);
    h.timeNs = int64_t(get64(p + 8));
    h.epoch = get32(p + 16);
    h.count = get32(p + 20);
    h.step = getFloat(p + 24);
    h.floorDb = getFloat(p + 28);
    h.clipped = get32(p + 32);
    h.lostBefore = get32(p + 36);
    h.codec = p[40];
    h.flags = p[41];
    h.transformLog2 = p[42];
    return true;
}

namespace {
/// The transform of one size, made once for each thread that uses it.
const Fft& fftFor(size_t n)
{
    thread_local std::map<size_t, std::unique_ptr<Fft>> made;
    auto& f = made[n];
    if (!f) f = std::make_unique<Fft>(n);
    return *f;
}
/// The size of transform a block of n samples is coded with, as a power of two: the preferred size, or the largest
/// smaller one that divides the block. 0: the block cannot be transformed.
uint8_t transformLog2For(size_t n)
{
    if (n == 0 || n > MaxBlockSamples) return 0;
    for (uint8_t log2 = PreferredTransformLog2; log2 >= MinTransformLog2; log2--)
        if (n % (size_t(1) << log2) == 0) return log2;
    return 0;
}
/// Each piece of `size` samples of w, transformed in place (forward or back) and scaled by 1/sqrt(size): so scaled,
/// rounding a transform to the step adds the same noise as rounding the samples to it would.
void transformPieces(std::vector<std::complex<double>>& w, size_t size, bool inverse)
{
    const Fft& fft = fftFor(size);
    const double scale = 1.0 / std::sqrt(double(size));
    for (size_t at = 0; at + size <= w.size(); at += size) {
        if (inverse) fft.inverse(w.data() + at); else fft.forward(w.data() + at);
        for (size_t i = 0; i < size; i++) w[at + i] *= scale;
    }
}
/// What a run of rounded numbers will cost to code, near enough to compare two runs: the sum of their lengths in bits.
uint64_t sizeOf(const std::vector<int32_t>& q)
{
    uint64_t bits = 0;
    for (int32_t v : q) bits += uint64_t(std::bit_width((uint32_t(v) << 1) ^ uint32_t(v >> 31)));
    return bits;
}
}

std::vector<uint8_t> encodeIq(const IqHeader& h, const cfloat* x, Coding coding)
{
    const size_t n = h.count;
    const uint8_t log2 = transformLog2For(n);
    std::vector<int32_t> q;
    IqHeader out = h;
    out.codec = CodecRice;
    out.transformLog2 = 0;
    if (coding != Coding::Transform || !log2) {
        q.resize(2 * n);
        quantise(x, n, h.step, q.data());
    }
    if (log2 && coding != Coding::Samples) {
        std::vector<std::complex<double>> w(x, x + n);
        transformPieces(w, size_t(1) << log2, false);
        std::vector<int32_t> transformed(2 * n);
        quantise(w.data(), n, h.step, transformed.data());
        if (coding == Coding::Transform || sizeOf(transformed) < sizeOf(q)) { q.swap(transformed); out.codec = CodecTransformRice; out.transformLog2 = log2; }
    }
    std::vector<uint8_t> m(MsgHeaderSize + IqHeaderSize);
    m.reserve(m.size() + n * 2);
    writeIqHeader(m.data() + MsgHeaderSize, out);
    riceEncode(q.data(), q.size(), m);
    writeMsgHeader(m.data(), Msg::Iq, uint32_t(m.size() - MsgHeaderSize));
    return m;
}

bool decodeIq(const uint8_t* payload, size_t n, IqHeader& h, std::vector<cfloat>& samples)
{
    if (!readIqHeader(payload, n, h)) return false;
    if (h.count > MaxBlockSamples || !std::isfinite(h.step) || !(h.step > 0)) return false;
    if (h.codec == CodecTransformRice) {
        if (h.transformLog2 < MinTransformLog2 || h.transformLog2 > MaxTransformLog2 || h.count % (uint32_t(1) << h.transformLog2) != 0) return false;
    } else if (h.codec != CodecRice) return false;
    std::vector<int32_t> q(2 * size_t(h.count));
    if (!riceDecode(payload + IqHeaderSize, n - IqHeaderSize, q.data(), q.size())) return false;
    samples.resize(h.count);
    if (h.codec == CodecRice) {
        dequantise(q.data(), h.count, h.step, samples.data());
    } else {
        std::vector<std::complex<double>> w(h.count);
        dequantise(q.data(), h.count, h.step, w.data());
        transformPieces(w, size_t(1) << h.transformLog2, true);
        for (size_t i = 0; i < w.size(); i++) samples[i] = cfloat(float(w[i].real()), float(w[i].imag()));
    }
    return true;
}

void writeDropNotice(uint8_t* p, const DropNotice& d)
{
    std::memset(p, 0, DropNoticeSize);
    put64(p, d.firstIndex);
    put64(p + 8, d.count);
    put32(p + 16, d.epoch);
    p[20] = d.cause;
}

bool readDropNotice(const uint8_t* p, size_t n, DropNotice& d)
{
    if (n < DropNoticeSize) return false;
    d.firstIndex = get64(p);
    d.count = get64(p + 8);
    d.epoch = get32(p + 16);
    d.cause = p[20];
    return true;
}

} // namespace oss
