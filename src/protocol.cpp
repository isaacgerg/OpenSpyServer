// SPDX-License-Identifier: AGPL-3.0-only
#include <oss/protocol.h>
#include <oss/arith.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>

namespace oss {

namespace {
inline void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v & 0xff); p[1] = uint8_t((v >> 8) & 0xff); }
inline uint16_t get16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
inline void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = uint8_t(v >> (8 * i)); }
inline void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = uint8_t(v >> (8 * i)); }
inline uint32_t get32(const uint8_t* p) { uint32_t v = 0; for (int i = 0; i < 4; i++) v |= uint32_t(p[i]) << (8 * i); return v; }
inline uint64_t get64(const uint8_t* p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v |= uint64_t(p[i]) << (8 * i); return v; }
inline void putFloat(uint8_t* p, float f) { uint32_t v; std::memcpy(&v, &f, 4); put32(p, v); }
inline float getFloat(const uint8_t* p) { const uint32_t v = get32(p); float f; std::memcpy(&f, &v, 4); return f; }
}

void writeMsgHeader(uint8_t* p, Msg type, uint32_t length, uint8_t flags)
{
    p[0] = 'O'; p[1] = 'S'; p[2] = uint8_t(type); p[3] = flags;
    put32(p + 4, length);
}

Parse readMsgHeader(const uint8_t* p, size_t n, MsgHeader& h)
{
    if ((n >= 1 && p[0] != 'O') || (n >= 2 && p[1] != 'S')) return Parse::Bad;
    if (n < MsgHeaderSize) return Parse::NeedMore;
    const uint32_t length = get32(p + 4);
    if (length > MaxPayload) return Parse::Bad;
    h.type = Msg(p[2]);
    h.flags = p[3];
    h.length = length;
    return Parse::Ok;
}

std::vector<uint8_t> message(Msg type, const void* payload, size_t n, uint8_t flags)
{
    std::vector<uint8_t> m(MsgHeaderSize + n);
    writeMsgHeader(m.data(), type, uint32_t(n), flags);
    if (n) std::memcpy(m.data() + MsgHeaderSize, payload, n);
    return m;
}

std::vector<uint8_t> encodeTlvBlock(const std::vector<Tlv>& tlvs)
{
    size_t extLen = 0;
    for (const auto& t : tlvs) extLen += 4 + t.value.size();
    if (extLen > 0xFFFFu) return {};
    std::vector<uint8_t> out(2 + extLen);
    put16(out.data(), uint16_t(extLen));
    size_t pos = 2;
    for (const auto& t : tlvs) {
        if (t.value.size() > 0xFFFFu) return {};
        put16(out.data() + pos, t.tag);
        put16(out.data() + pos + 2, uint16_t(t.value.size()));
        pos += 4;
        if (!t.value.empty()) {
            std::memcpy(out.data() + pos, t.value.data(), t.value.size());
            pos += t.value.size();
        }
    }
    return out;
}

bool decodeTlvBlock(const uint8_t* payload, size_t n, std::vector<Tlv>& tlvs, size_t& consumed)
{
    tlvs.clear();
    consumed = 0;
    if (n < 2) return false;
    const uint16_t extLen = get16(payload);
    if (size_t(2) + extLen > n) return false;
    size_t pos = 2;
    const size_t end = 2 + extLen;
    while (pos < end) {
        if (pos + 4 > end) return false;
        const uint16_t tag = get16(payload + pos);
        const uint16_t len = get16(payload + pos + 2);
        pos += 4;
        if (pos + len > end) return false;
        Tlv t;
        t.tag = tag;
        t.value.assign(payload + pos, payload + pos + len);
        tlvs.push_back(std::move(t));
        pos += len;
    }
    consumed = end;
    return true;
}

std::vector<uint8_t> messageWithTlv(Msg type, const std::vector<Tlv>& tlvs, const void* payload, size_t n)
{
    if (tlvs.empty()) return message(type, payload, n, 0);
    const auto block = encodeTlvBlock(tlvs);
    std::vector<uint8_t> m(MsgHeaderSize + block.size() + n);
    writeMsgHeader(m.data(), type, uint32_t(block.size() + n), MsgFlagHasTlv);
    std::memcpy(m.data() + MsgHeaderSize, block.data(), block.size());
    if (n) std::memcpy(m.data() + MsgHeaderSize + block.size(), payload, n);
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

namespace {
constexpr const char* CoderNames[] = {"rice", "arith", "arith2"};          // by id
constexpr const char* WrapNames[] = {"none", "zstd", "xz"};
template <size_t N> std::optional<uint8_t> idOf(const char* const (&names)[N], std::string_view name)
{
    for (size_t i = 0; i < N; i++) if (name == names[i]) return uint8_t(i);
    return std::nullopt;
}
}

const char* coderName(uint8_t id) { return id < std::size(CoderNames) ? CoderNames[id] : "unknown"; }
const char* wrapName(uint8_t id) { return id < std::size(WrapNames) ? WrapNames[id] : "unknown"; }
const char* lossyName(uint8_t id) { return id == 0 ? "none" : id == CodecPns ? "pns" : "unknown"; }
std::optional<uint8_t> coderId(std::string_view name) { return idOf(CoderNames, name); }
std::optional<uint8_t> wrapId(std::string_view name) { return idOf(WrapNames, name); }
std::optional<uint8_t> lossyId(std::string_view name)
{
    if (name == "none") return uint8_t(0);
    if (name == "pns") return CodecPns;
    return std::nullopt;
}

std::vector<std::string> parseList(std::string_view text)
{
    std::vector<std::string> items;
    while (!text.empty()) {
        const size_t comma = text.find(',');
        std::string_view item = text.substr(0, comma);
        text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
        const size_t first = item.find_first_not_of(" \t\r\n");
        if (first == std::string_view::npos) continue;
        items.emplace_back(item.substr(first, item.find_last_not_of(" \t\r\n") - first + 1));
    }
    return items;
}

std::vector<uint8_t> textMessage(Msg type, const Fields& f)
{
    const std::string s = encodeFields(f);
    return message(type, s.data(), s.size());
}

std::string formatHexCaps(uint64_t caps)
{
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(caps));
    return buf;
}

bool parseHexCaps(std::string_view text, uint64_t& out)
{
    if (text.empty()) return false;
    std::string s(text);
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 0);
    if (!end || end != s.c_str() + s.size()) return false;
    out = uint64_t(v);
    return true;
}

Negotiation negotiateProtocol(const Fields& clientFields, int serverMin, int serverMax, uint64_t serverCaps)
{
    Negotiation n;
    const auto* maxField = find(clientFields, "proto_max");
    if (!maxField) {
        n.ok = true;
        n.proto = 1;
        n.caps = 0;
        return n;
    }
    auto parseInt = [](const std::string& s, int& out) {
        if (s.empty()) return false;
        char* end = nullptr;
        const long v = std::strtol(s.c_str(), &end, 10);
        if (!end || end != s.c_str() + s.size() || v < 0 || v > 1000000) return false;
        out = int(v);
        return true;
    };
    int clientMax = 0, clientMin = 1;
    if (!parseInt(*maxField, clientMax)) {
        n.ok = false;
        n.error = "invalid proto_max value: " + *maxField;
        return n;
    }
    if (const auto* minField = find(clientFields, "proto_min")) {
        if (!parseInt(*minField, clientMin)) {
            n.ok = false;
            n.error = "invalid proto_min value: " + *minField;
            return n;
        }
    }
    if (clientMin > clientMax) {
        n.ok = false;
        n.error = "client protocol range [" + std::to_string(clientMin) + ", " + std::to_string(clientMax) + "] is empty";
        return n;
    }
    const int chosen = std::min(clientMax, serverMax);
    const int floorMin = std::max(clientMin, serverMin);
    if (chosen < floorMin) {
        n.ok = false;
        n.error = "incompatible protocol version: client supports [" + std::to_string(clientMin) + ", " +
                  std::to_string(clientMax) + "], server supports [" + std::to_string(serverMin) + ", " +
                  std::to_string(serverMax) + "]";
        return n;
    }
    uint64_t clientCaps = 0;
    if (const auto* capsField = find(clientFields, "caps")) {
        if (!parseHexCaps(*capsField, clientCaps)) clientCaps = 0;
    }
    n.ok = true;
    n.proto = chosen;
    n.caps = clientCaps & serverCaps;
    return n;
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
    put16(p + 43, h.channelId);
    p[45] = h.coder;
    p[46] = h.wrap;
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
    h.channelId = get16(p + 43);
    h.coder = p[45];
    h.wrap = p[46];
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
/// The piece size the arithmetic coder takes its neighbours from. A samples block has none, whatever byte 42 says.
uint32_t pieceLog2Of(const IqHeader& h) { return h.codec == CodecTransformRice ? h.transformLog2 : 0; }
/// What a run of rounded numbers will cost to code, near enough to compare two runs: the sum of their lengths in bits.
uint64_t sizeOf(const std::vector<int32_t>& q)
{
    uint64_t bits = 0;
    for (int32_t v : q) bits += uint64_t(std::bit_width((uint32_t(v) << 1) ^ uint32_t(v >> 31)));
    return bits;
}
}

const Wrapper* Packing::find(uint8_t id) const
{
    for (const auto& w : wrappers) if (w.id == id) return &w;
    return nullptr;
}

TransformedBlock transformIq(const cfloat* x, size_t n)
{
    TransformedBlock tb;
    tb.transformLog2 = transformLog2For(n);
    if (!tb.transformLog2) return tb;
    tb.bins.assign(x, x + n);
    transformPieces(tb.bins, size_t(1) << tb.transformLog2, false);
    return tb;
}

QuantisedBlock quantiseIqFromTransform(const IqHeader& h, const cfloat* x, const TransformedBlock& tb, Coding coding)
{
    const size_t n = h.count;
    const uint8_t log2 = tb.transformLog2;
    QuantisedBlock block{h, {}};
    IqHeader& out = block.header;
    std::vector<int32_t>& q = block.ints;
    out.codec = CodecRice;
    out.transformLog2 = 0;
    out.coder = CoderRice;
    out.wrap = WrapNone;
    if (coding != Coding::Transform || !log2) {
        q.resize(2 * n);
        quantise(x, n, h.step, q.data());
    }
    if (log2 && coding != Coding::Samples && tb.bins.size() == n) {
        std::vector<int32_t> transformed(2 * n);
        quantise(tb.bins.data(), n, h.step, transformed.data());
        if (coding == Coding::Transform || sizeOf(transformed) < sizeOf(q)) { q.swap(transformed); out.codec = CodecTransformRice; out.transformLog2 = log2; }
    }
    return block;
}

QuantisedBlock quantiseIq(const IqHeader& h, const cfloat* x, Coding coding)
{
    TransformedBlock tb;
    if (coding != Coding::Samples) tb = transformIq(x, h.count);
    return quantiseIqFromTransform(h, x, tb, coding);
}

namespace {
/// Deterministic SplitMix64 step for PNS noise synthesis.
inline uint64_t splitMix64(uint64_t& state)
{
    uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
/// Approximate unit-variance Gaussian via sum of 4 uniforms in [-1, 1] (Irwin-Hall, variance = 4/3).
inline double pnsGauss(uint64_t& state)
{
    const uint64_t r = splitMix64(state);
    // 4 x 16-bit signed uniforms in [-32768, 32767]
    const double s = double(int16_t(r & 0xFFFFu)) + double(int16_t((r >> 16) & 0xFFFFu))
                   + double(int16_t((r >> 32) & 0xFFFFu)) + double(int16_t((r >> 48) & 0xFFFFu));
    // Each 16-bit uniform has std = 65536 / sqrt(12); sum of 4 has std = 65536 / sqrt(3) = 37837.226668...
    return s * (1.0 / 37837.22666886872);
}
} // namespace

std::vector<uint8_t> packPnsIq(const IqHeader& h, const TransformedBlock& tb, float threshDb,
                               uint8_t coder, uint8_t wrap, const Packing* packing)
{
    const size_t n = h.count;
    if (!tb.transformLog2 || tb.bins.size() != n || !std::isfinite(h.floorDb) || h.floorDb <= -190.0f) {
        QuantisedBlock fb{h, {}};
        fb.header.codec = CodecTransformRice;
        fb.header.transformLog2 = tb.transformLog2;
        fb.ints.resize(2 * n);
        if (tb.transformLog2 && tb.bins.size() == n) quantise(tb.bins.data(), n, h.step, fb.ints.data());
        return packIq(fb, coder, wrap, packing);
    }
    const size_t N = size_t(1) << tb.transformLog2;
    const size_t P = n / N;
    const uint8_t nBands = uint8_t(std::min<size_t>(64, N));
    const size_t bandW = N / nBands;
    const double floorLin = std::pow(10.0, double(h.floorDb) / 10.0);
    const double threshLin = floorLin * std::pow(10.0, double(threshDb) / 10.0);

    // 1. Per-bin average power across the P pieces
    std::vector<double> binPwr(N, 0.0);
    for (size_t p = 0; p < P; p++)
        for (size_t k = 0; k < N; k++)
            binPwr[k] += std::norm(tb.bins[p * N + k]);
    for (size_t k = 0; k < N; k++) binPwr[k] /= double(P);

    // 2. Active mask with 1-bin neighbor dilation so narrowband/SSB sidebands are not clipped
    std::vector<uint8_t> active(N, 0);
    for (size_t k = 0; k < N; k++) {
        if (binPwr[k] > threshLin) {
            active[k] = 1;
            active[(k + N - 1) & (N - 1)] = 1;
            active[(k + 1) & (N - 1)] = 1;
        }
    }

    // 3. 64-band quantized noise power (in 0.5 dB steps relative to h.floorDb; -128 = silent)
    std::vector<int8_t> bandDb(nBands, int8_t(-128));
    for (size_t b = 0; b < nBands; b++) {
        double sum = 0.0;
        size_t cnt = 0;
        for (size_t k = b * bandW; k < (b + 1) * bandW; k++) {
            if (!active[k]) { sum += binPwr[k]; cnt++; }
        }
        if (cnt > 0 && sum > 0.0) {
            const double relDb = 10.0 * std::log10((sum / double(cnt)) / floorLin);
            const long q = std::lround(relDb * 2.0);
            bandDb[b] = int8_t(std::clamp<long>(q, -127, 127));
        }
    }

    // 4. Collect active bin values across all P pieces
    std::vector<size_t> activeIdx;
    activeIdx.reserve(N / 4);
    for (size_t k = 0; k < N; k++) if (active[k]) activeIdx.push_back(k);
    const size_t K = activeIdx.size();
    std::vector<int32_t> activeInts(2 * P * K);
    const double inv = 1.0 / double(h.step);
    size_t outAt = 0;
    for (size_t p = 0; p < P; p++) {
        for (size_t k : activeIdx) {
            const auto& v = tb.bins[p * N + k];
            const double sr = v.real() * inv, si = v.imag() * inv;
            activeInts[outAt++] = !std::isfinite(sr) ? 0 : int32_t(std::clamp<double>(std::rint(sr), -double(MaxQuantised), double(MaxQuantised)));
            activeInts[outAt++] = !std::isfinite(si) ? 0 : int32_t(std::clamp<double>(std::rint(si), -double(MaxQuantised), double(MaxQuantised)));
        }
    }

    // 5. Encode mask + active integers
    std::vector<uint8_t> maskBytes;
    arithMaskEncode(active.data(), N, maskBytes);

    constexpr size_t at = MsgHeaderSize + IqHeaderSize;
    IqHeader outH = h;
    outH.codec = CodecPns;
    outH.transformLog2 = tb.transformLog2;
    outH.coder = (coder == CoderArith || coder == CoderArith2) ? coder : CoderRice;
    outH.wrap = WrapNone;

    std::vector<uint8_t> m(at + 2 + nBands + 2 + maskBytes.size());
    size_t pos = at;
    m[pos++] = nBands;
    m[pos++] = 0; // flags
    std::memcpy(m.data() + pos, bandDb.data(), nBands); pos += nBands;
    put16(m.data() + pos, uint16_t(maskBytes.size())); pos += 2;
    std::memcpy(m.data() + pos, maskBytes.data(), maskBytes.size()); pos += maskBytes.size();

    if (!activeInts.empty()) {
        const size_t bodyStart = m.size();
        const size_t limit = maxCoderBytes(h.count);
        if (outH.coder == CoderArith2) arith2Encode(activeInts.data(), activeInts.size(), 0, m);
        else if (outH.coder == CoderArith) arithEncode(activeInts.data(), activeInts.size(), 0, m);
        if (outH.coder != CoderRice && m.size() - at > limit) {
            m.resize(bodyStart);
            outH.coder = CoderRice;
        }
        if (outH.coder == CoderRice) riceEncode(activeInts.data(), activeInts.size(), m);
    }

    writeIqHeader(m.data() + MsgHeaderSize, outH);
    writeMsgHeader(m.data(), Msg::Iq, uint32_t(m.size() - MsgHeaderSize));
    return wrap == WrapNone ? m : wrapIq(m, wrap, packing);
}

std::vector<uint8_t> packIq(const QuantisedBlock& q, uint8_t coder, uint8_t wrap, const Packing* packing)
{
    return detail::packIqLimited(q, coder, wrap, packing, maxCoderBytes(q.header.count));
}

std::vector<uint8_t> detail::packIqLimited(const QuantisedBlock& q, uint8_t coder, uint8_t wrap, const Packing* packing, size_t coderLimit)
{
    constexpr size_t at = MsgHeaderSize + IqHeaderSize;
    IqHeader h = q.header;
    h.coder = CoderRice;
    h.wrap = WrapNone;
    std::vector<uint8_t> m(at);
    m.reserve(at + size_t(h.count) * 2);
    // the arithmetic coders cannot code larger numbers (quantiseIq makes none); Rice clamps them, so the block still decodes
    const bool arithCanCode = std::all_of(q.ints.begin(), q.ints.end(), [](int32_t v) { return v >= -MaxQuantised && v <= MaxQuantised; });
    if ((coder == CoderArith || coder == CoderArith2) && arithCanCode) {
        if (coder == CoderArith2) arith2Encode(q.ints.data(), q.ints.size(), pieceLog2Of(h), m);
        else arithEncode(q.ints.data(), q.ints.size(), pieceLog2Of(h), m);
        if (m.size() - at <= coderLimit) h.coder = coder;
        else m.resize(at);
    }
    if (h.coder == CoderRice) riceEncode(q.ints.data(), q.ints.size(), m);
    writeIqHeader(m.data() + MsgHeaderSize, h);
    writeMsgHeader(m.data(), Msg::Iq, uint32_t(m.size() - MsgHeaderSize));
    return wrap == WrapNone ? m : wrapIq(m, wrap, packing);
}

std::vector<uint8_t> wrapIq(const std::vector<uint8_t>& coded, uint8_t wrap, const Packing* packing)
{
    constexpr size_t at = MsgHeaderSize + IqHeaderSize;
    const Wrapper* w = packing && wrap != WrapNone ? packing->find(wrap) : nullptr;
    IqHeader h;
    if (!w || coded.size() < at || !readIqHeader(coded.data() + MsgHeaderSize, coded.size() - MsgHeaderSize, h) || h.wrap != WrapNone) return coded;
    const size_t length = coded.size() - at;
    std::vector<uint8_t> packed;
    if (length > maxCoderBytes(h.count) || !w->compress(coded.data() + at, length, packed) || 4 + packed.size() >= length) return coded;
    h.wrap = wrap;
    std::vector<uint8_t> m(at + 4);
    put32(m.data() + at, uint32_t(length));
    m.insert(m.end(), packed.begin(), packed.end());
    writeIqHeader(m.data() + MsgHeaderSize, h);
    writeMsgHeader(m.data(), Msg::Iq, uint32_t(m.size() - MsgHeaderSize));
    return m;
}

std::vector<uint8_t> encodeIq(const IqHeader& h, const cfloat* x, Coding coding)
{
    return packIq(quantiseIq(h, x, coding));
}

bool decodeIqInts(const uint8_t* payload, size_t n, IqHeader& h, std::vector<int32_t>& ints, const Packing* packing)
{
    if (!readIqHeader(payload, n, h)) return false;
    if (h.count > MaxBlockSamples || !std::isfinite(h.step) || !(h.step > 0)) return false;
    if (h.codec == CodecTransformRice) {
        if (h.transformLog2 < MinTransformLog2 || h.transformLog2 > MaxTransformLog2 || h.count % (uint32_t(1) << h.transformLog2) != 0) return false;
    } else if (h.codec != CodecRice) return false;
    if (h.coder != CoderRice && h.coder != CoderArith && h.coder != CoderArith2) return false;

    const uint8_t* data = payload + IqHeaderSize;
    size_t bytes = n - IqHeaderSize;
    std::vector<uint8_t> unwrapped;
    if (h.wrap != WrapNone) {
        const Wrapper* w = packing ? packing->find(h.wrap) : nullptr;
        if (!w || bytes < 4) return false;
        const size_t length = get32(data);
        if (length == 0 || length > maxCoderBytes(h.count)) return false;
        unwrapped.resize(length);
        if (!w->decompress(data + 4, bytes - 4, unwrapped.data(), length)) return false;
        data = unwrapped.data();
        bytes = length;
    }
    ints.resize(2 * size_t(h.count));
    if (h.coder == CoderArith2) return arith2Decode(data, bytes, ints.data(), ints.size(), pieceLog2Of(h));
    if (h.coder == CoderArith) return arithDecode(data, bytes, ints.data(), ints.size(), pieceLog2Of(h));
    return riceDecode(data, bytes, ints.data(), ints.size());
}

bool decodeIq(const uint8_t* payload, size_t n, IqHeader& h, std::vector<cfloat>& samples, const Packing* packing)
{
    if (!readIqHeader(payload, n, h)) return false;
    if (h.codec == CodecPns) {
        if (h.count == 0 || h.count > MaxBlockSamples || !std::isfinite(h.step) || !(h.step > 0) || !std::isfinite(h.floorDb)) return false;
        if (h.transformLog2 < MinTransformLog2 || h.transformLog2 > MaxTransformLog2) return false;
        const size_t N = size_t(1) << h.transformLog2;
        if (h.count % N != 0) return false;
        if (h.coder != CoderRice && h.coder != CoderArith && h.coder != CoderArith2) return false;

        const uint8_t* data = payload + IqHeaderSize;
        size_t bytes = n - IqHeaderSize;
        std::vector<uint8_t> unwrapped;
        if (h.wrap != WrapNone) {
            const Wrapper* w = packing ? packing->find(h.wrap) : nullptr;
            if (!w || bytes < 4) return false;
            const size_t length = get32(data);
            if (length == 0 || length > maxCoderBytes(h.count)) return false;
            unwrapped.resize(length);
            if (!w->decompress(data + 4, bytes - 4, unwrapped.data(), length)) return false;
            data = unwrapped.data();
            bytes = length;
        }
        if (bytes < 4) return false;
        const uint8_t nBands = data[0];
        if (nBands == 0 || (N % nBands) != 0) return false;
        const size_t bandW = N / nBands;
        if (bytes < size_t(2) + nBands + 2) return false;
        const int8_t* bandDb = reinterpret_cast<const int8_t*>(data + 2);
        const uint16_t maskLen = get16(data + 2 + nBands);
        const size_t maskOff = size_t(2) + nBands + 2;
        if (maskLen < 5 || maskOff + maskLen > bytes) return false;

        std::vector<uint8_t> active(N, 0);
        if (!arithMaskDecode(data + maskOff, maskLen, active.data(), N)) return false;

        std::vector<size_t> activeIdx;
        activeIdx.reserve(N / 4);
        for (size_t k = 0; k < N; k++) if (active[k]) activeIdx.push_back(k);

        const size_t P = h.count / N;
        const size_t K = activeIdx.size();
        std::vector<int32_t> activeInts(2 * P * K);
        if (!activeInts.empty()) {
            const uint8_t* body = data + maskOff + maskLen;
            const size_t bodyLen = bytes - (maskOff + maskLen);
            bool ok = false;
            if (h.coder == CoderArith2) ok = arith2Decode(body, bodyLen, activeInts.data(), activeInts.size(), 0);
            else if (h.coder == CoderArith) ok = arithDecode(body, bodyLen, activeInts.data(), activeInts.size(), 0);
            else ok = riceDecode(body, bodyLen, activeInts.data(), activeInts.size());
            if (!ok) return false;
        }

        // Reconstruct frequency-domain pieces: active bins exact, quiet bins synthesized per band
        std::vector<std::complex<double>> w(h.count, {0.0, 0.0});
        const double floorLin = std::pow(10.0, double(h.floorDb) / 10.0);
        std::vector<double> bandSigma(nBands, 0.0);
        for (size_t b = 0; b < nBands; b++) {
            if (bandDb[b] != -128)
                bandSigma[b] = std::sqrt(floorLin * std::pow(10.0, (double(bandDb[b]) * 0.5) / 10.0) * 0.5);
        }
        uint64_t rng = h.sampleIndex ^ 0x9E3779B97F4A7C15ull;
        for (size_t p = 0; p < P; p++) {
            for (size_t k = 0; k < N; k++) {
                if (!active[k]) {
                    const double sig = bandSigma[k / bandW];
                    if (sig > 0.0) w[p * N + k] = {sig * pnsGauss(rng), sig * pnsGauss(rng)};
                }
            }
        }
        size_t inAt = 0;
        for (size_t p = 0; p < P; p++) {
            for (size_t k : activeIdx) {
                w[p * N + k] = {double(activeInts[inAt]) * double(h.step), double(activeInts[inAt + 1]) * double(h.step)};
                inAt += 2;
            }
        }
        transformPieces(w, N, true);
        samples.resize(h.count);
        for (size_t i = 0; i < w.size(); i++) samples[i] = cfloat(float(w[i].real()), float(w[i].imag()));
        return true;
    }

    std::vector<int32_t> q;
    if (!decodeIqInts(payload, n, h, q, packing)) return false;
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
