// SPDX-License-Identifier: AGPL-3.0-only
#include "check.h"
#include <algorithm>
#include <cmath>
#include <random>
#include <oss/arith.h>
#include <oss/protocol.h>

using oss::cfloat;

TEST(messageHeaderIsEightBytesAndComesBack)
{
    uint8_t p[8];
    oss::writeMsgHeader(p, oss::Msg::Iq, 0x00020304);
    CHECK(p[0] == 'O' && p[1] == 'S' && p[2] == 3 && p[3] == 0);
    CHECK(p[4] == 0x04 && p[5] == 0x03 && p[6] == 0x02 && p[7] == 0x00);     // little-endian
    oss::MsgHeader h{};
    CHECK(oss::readMsgHeader(p, 8, h) == oss::Parse::Ok);
    CHECK(h.type == oss::Msg::Iq && h.length == 0x00020304);
}

TEST(messageHeaderNeedsAllItsBytes)
{
    uint8_t p[8];
    oss::writeMsgHeader(p, oss::Msg::Info, 5);
    oss::MsgHeader h{};
    for (size_t n = 0; n < 8; n++) CHECK(oss::readMsgHeader(p, n, h) == oss::Parse::NeedMore);
}

TEST(messageHeaderRefusesWhatIsNotOurs)
{
    oss::MsgHeader h{};
    uint8_t spy[8] = {0xa4, 0x06, 0x00, 0x02, 0, 0, 0, 0};            // how a SpyServer message starts
    CHECK(oss::readMsgHeader(spy, 8, h) == oss::Parse::Bad);
    uint8_t p[8];
    oss::writeMsgHeader(p, oss::Msg::Iq, oss::MaxPayload + 1);         // a length no message has
    CHECK(oss::readMsgHeader(p, 8, h) == oss::Parse::Bad);
    // one wrong byte is enough to tell, before all eight have arrived
    CHECK(oss::readMsgHeader(spy, 1, h) == oss::Parse::Bad);
}

TEST(messageIsHeaderThenPayload)
{
    const char body[] = "abc";
    auto m = oss::message(oss::Msg::Notice, body, 3);
    CHECK(m.size() == 11);
    if (m.size() != 11) return;
    oss::MsgHeader h{};
    CHECK(oss::readMsgHeader(m.data(), m.size(), h) == oss::Parse::Ok && h.type == oss::Msg::Notice && h.length == 3);
    CHECK(m[8] == 'a' && m[10] == 'c');
}

TEST(fieldsComeBackAsSent)
{
    oss::Fields f = {{"centre_hz", "7200000"}, {"device", "Airspy HF+ Discovery"}, {"empty", ""}, {"formula", "a=b=c"}};
    CHECK(oss::encodeFields(f) == "centre_hz=7200000\ndevice=Airspy HF+ Discovery\nempty=\nformula=a=b=c\n");
    CHECK(oss::parseFields(oss::encodeFields(f)) == f);
}

TEST(fieldsParsePutsUpWithUntidyText)
{
    auto f = oss::parseFields("a=1\r\n\nnot a field\nb=two words\nc=3");       // CR LF, an empty line, no '=', no final line break
    CHECK(f.size() == 3);
    CHECK(f[0] == std::make_pair(std::string("a"), std::string("1")));
    CHECK(f[1].second == "two words" && f[2].second == "3");
}

TEST(fieldsValueCannotBreakTheLine)
{
    auto f = oss::parseFields(oss::encodeFields({{"text", "one\ntwo=three"}}));
    CHECK(f.size() == 1 && f[0].second == "one two=three");
}

TEST(findGivesTheLastValueOfAKey)
{
    oss::Fields f = {{"rate", "1"}, {"gain", "2"}, {"rate", "3"}};
    CHECK(oss::find(f, "rate") && *oss::find(f, "rate") == "3");
    CHECK(oss::find(f, "none") == nullptr);
}

static oss::IqHeader sampleHeader()
{
    oss::IqHeader h;
    h.sampleIndex = 0x0102030405060708ull; h.timeNs = 1796847502'123456789ll; h.epoch = 7; h.count = 3;
    h.step = 0.00125f; h.floorDb = -71.5f; h.clipped = 2; h.lostBefore = 4096; h.flags = oss::IqGap | oss::IqDeviceOverrun;
    return h;
}

TEST(iqHeaderComesBackAsSent)
{
    uint8_t p[oss::IqHeaderSize];
    const auto h = sampleHeader();
    oss::writeIqHeader(p, h);
    CHECK(p[0] == 0x08 && p[7] == 0x01);                               // little-endian, sample index first
    oss::IqHeader g;
    CHECK(oss::readIqHeader(p, sizeof p, g));
    CHECK(g.sampleIndex == h.sampleIndex && g.timeNs == h.timeNs && g.epoch == 7 && g.count == 3);
    CHECK(g.step == h.step && g.floorDb == h.floorDb && g.clipped == 2 && g.lostBefore == 4096);
    CHECK(g.codec == oss::CodecRice && g.flags == (oss::IqGap | oss::IqDeviceOverrun));
    CHECK(!oss::readIqHeader(p, sizeof p - 1, g));
}

TEST(iqMessageGivesTheSamplesBackWithinHalfAStep)
{
    std::mt19937 g(1);
    std::normal_distribution<float> d(0, 0.01f);
    std::vector<cfloat> x(4096);
    for (auto& s : x) s = {d(g), d(g)};
    oss::IqHeader h = sampleHeader();
    h.count = uint32_t(x.size()); h.step = 0.01f;
    const auto m = oss::encodeIq(h, x.data());
    oss::MsgHeader mh{};
    CHECK(oss::readMsgHeader(m.data(), m.size(), mh) == oss::Parse::Ok && mh.type == oss::Msg::Iq);
    if (mh.type != oss::Msg::Iq) return;
    CHECK(mh.length == m.size() - oss::MsgHeaderSize);
    oss::IqHeader back;
    std::vector<cfloat> y;
    CHECK(oss::decodeIq(m.data() + oss::MsgHeaderSize, mh.length, back, y));
    CHECK(back.sampleIndex == h.sampleIndex && back.count == x.size() && y.size() == x.size());
    float worst = 0;
    for (size_t i = 0; i < x.size() && i < y.size(); i++) worst = std::max({worst, std::abs(x[i].real() - y[i].real()), std::abs(x[i].imag() - y[i].imag())});
    CHECK_MSG(worst <= 0.005f * 1.0001f, "worst error %g", worst);
    // noise at one step a sigma: about five bits a sample, not thirty-two
    CHECK_MSG(m.size() < x.size() * 5.2 / 8 + 100, "%zu bytes for %zu samples", m.size(), x.size());
}

TEST(iqDecodeRefusesMalformedPayloads)
{
    std::vector<cfloat> x(100, cfloat(0.1f, -0.1f)), y;
    oss::IqHeader h; h.count = 100; h.step = 0.01f;
    auto m = oss::encodeIq(h, x.data());
    const uint8_t* payload = m.data() + oss::MsgHeaderSize;
    const size_t n = m.size() - oss::MsgHeaderSize;
    oss::IqHeader back;
    CHECK(oss::decodeIq(payload, n, back, y));
    CHECK(!oss::decodeIq(payload, oss::IqHeaderSize - 1, back, y));          // not even a header
    CHECK(!oss::decodeIq(payload, n - 3, back, y));                         // the code ends early
    auto bad = m;
    bad[oss::MsgHeaderSize + 40] = 99;                                       // a codec nobody knows
    CHECK(!oss::decodeIq(bad.data() + oss::MsgHeaderSize, n, back, y));
    bad = m;
    const uint32_t huge = oss::MaxBlockSamples + 1;                          // a count no block has (and no memory for)
    std::memcpy(&bad[oss::MsgHeaderSize + 20], &huge, 4);
    CHECK(!oss::decodeIq(bad.data() + oss::MsgHeaderSize, n, back, y));
    bad = m;
    const float zero = 0;                                                    // a step of nothing
    std::memcpy(&bad[oss::MsgHeaderSize + 24], &zero, 4);
    CHECK(!oss::decodeIq(bad.data() + oss::MsgHeaderSize, n, back, y));
}

TEST(dropNoticeComesBackAsSent)
{
    uint8_t p[oss::DropNoticeSize];
    oss::DropNotice d; d.firstIndex = 123456789012ull; d.count = 1843750; d.epoch = 4;
    oss::writeDropNotice(p, d);
    oss::DropNotice e;
    CHECK(oss::readDropNotice(p, sizeof p, e));
    CHECK(e.firstIndex == d.firstIndex && e.count == d.count && e.epoch == 4 && e.cause == oss::DropQueue);
    CHECK(!oss::readDropNotice(p, sizeof p - 1, e));
}

// ---- the two codings of a block
static std::vector<cfloat> noiseBlock(size_t n, float sigma, unsigned seed)
{
    std::mt19937 g(seed);
    std::normal_distribution<float> d(0, sigma);
    std::vector<cfloat> x(n);
    for (auto& s : x) s = {d(g), d(g)};
    return x;
}
struct Decoded { oss::IqHeader h; std::vector<cfloat> y; size_t bytes = 0; bool ok = false; };
static Decoded through(const std::vector<cfloat>& x, float step, oss::Coding coding)
{
    oss::IqHeader h; h.count = uint32_t(x.size()); h.step = step; h.sampleIndex = 77;
    const auto m = oss::encodeIq(h, x.data(), coding);
    Decoded d;
    d.bytes = m.size();
    d.ok = m.size() > oss::MsgHeaderSize && oss::decodeIq(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, d.h, d.y) && d.y.size() == x.size();
    return d;
}
static double errorRms(const std::vector<cfloat>& x, const std::vector<cfloat>& y)
{
    double e = 0;
    for (size_t i = 0; i < x.size() && i < y.size(); i++) e += std::norm(x[i] - y[i]);
    return std::sqrt(e / double(2 * x.size()));                      // of I or Q alone
}

TEST(transformCodingAddsOnlyTheRoundingNoiseOfItsStep)
{
    // noise and a strong carrier; the error is that of rounding to the step: step / sqrt(12) in I and in Q
    auto x = noiseBlock(8192, 0.01f, 21);
    for (size_t i = 0; i < x.size(); i++) x[i] += std::polar(0.5f, float(2 * M_PI * 0.1234 * double(i)));
    const float step = 0.01f;
    const auto d = through(x, step, oss::Coding::Transform);
    CHECK(d.ok && d.h.codec == oss::CodecTransformRice && d.h.transformLog2 == 11 && d.h.sampleIndex == 77);
    if (!d.ok) return;
    const double e = errorRms(x, d.y);
    CHECK_MSG(std::abs(e / (step / std::sqrt(12.0)) - 1) < 0.1, "error %g against %g", e, step / std::sqrt(12.0));
    // and it is spread evenly through the block, not gathered anywhere
    double first = 0, last = 0;
    for (size_t i = 0; i < 1024; i++) { first += std::norm(x[i] - d.y[i]); last += std::norm(x[7168 + i] - d.y[7168 + i]); }
    CHECK_MSG(first / last > 0.7 && first / last < 1.4, "first eighth against last eighth: %g", first / last);
}

TEST(transformCodingIsFarSmallerWhereACarrierStandsOverTheNoise)
{
    // a carrier 47 dB over the noise, between two of the transform's frequencies (where it spreads the most)
    auto x = noiseBlock(8192, 0.001f, 22);
    for (size_t i = 0; i < x.size(); i++) x[i] += std::polar(0.3f, float(2 * M_PI * 0.2 * double(i)));
    const auto t = through(x, 0.001f, oss::Coding::Transform), s = through(x, 0.001f, oss::Coding::Samples);
    CHECK(t.ok && s.ok);
    CHECK_MSG(double(t.bytes) < 0.6 * double(s.bytes), "transform %zu bytes, samples %zu", t.bytes, s.bytes);
    // and exactly on one of its frequencies the carrier costs next to nothing: the block costs what its noise costs
    auto y = noiseBlock(8192, 0.001f, 22);
    for (size_t i = 0; i < y.size(); i++) y[i] += std::polar(0.3f, float(2 * M_PI * std::fmod(410.0 / 2048 * double(i), 1.0)));
    const auto u = through(y, 0.001f, oss::Coding::Transform);
    CHECK_MSG(u.ok && double(u.bytes) < 8192 * 5.6 / 8, "%zu bytes", u.bytes);
}

TEST(autoCodingTakesTheTransformForCarriersAndTheSamplesForPulses)
{
    auto carrier = noiseBlock(8192, 0.001f, 23);
    for (size_t i = 0; i < carrier.size(); i++) carrier[i] += std::polar(0.3f, float(2 * M_PI * 0.2 * double(i)));
    auto pulses = noiseBlock(8192, 0.001f, 24);
    for (size_t i = 100; i < pulses.size(); i += 700) pulses[i] = {0.9f, -0.8f};                             // sharp, far over the noise
    const auto a = through(carrier, 0.001f, oss::Coding::Auto), b = through(pulses, 0.001f, oss::Coding::Auto);
    CHECK(a.ok && a.h.codec == oss::CodecTransformRice);
    CHECK(b.ok && b.h.codec == oss::CodecRice);
    // and in each case it is the smaller of the two
    CHECK(a.bytes <= through(carrier, 0.001f, oss::Coding::Samples).bytes);
    CHECK(b.bytes <= through(pulses, 0.001f, oss::Coding::Transform).bytes);
}

TEST(blocksThatCannotBeTransformedAreCodedAsSamples)
{
    for (size_t n : {size_t(0), size_t(100), size_t(255), size_t(3000), size_t(8191)}) {
        const auto d = through(noiseBlock(n, 0.01f, 25), 0.01f, oss::Coding::Transform);
        CHECK_MSG(d.ok && d.h.codec == oss::CodecRice, "%zu samples", n);
    }
    const auto d = through(noiseBlock(256, 0.01f, 26), 0.01f, oss::Coding::Transform);
    CHECK(d.ok && d.h.codec == oss::CodecTransformRice && d.h.transformLog2 == 8);
    const auto e = through(noiseBlock(3 * 1024, 0.01f, 26), 0.01f, oss::Coding::Transform);       // three pieces of 1024
    CHECK(e.ok && e.h.codec == oss::CodecTransformRice && e.h.transformLog2 == 10);
}

TEST(transformDecodeRefusesPiecesThatDoNotFillTheBlock)
{
    const auto x = noiseBlock(1024, 0.01f, 27);
    oss::IqHeader h; h.count = 1024; h.step = 0.01f;
    const auto m = oss::encodeIq(h, x.data(), oss::Coding::Transform);
    oss::IqHeader back;
    std::vector<cfloat> y;
    auto bad = m;
    const uint32_t odd = 1000;                                     // not a whole number of 1024-sample pieces
    std::memcpy(&bad[oss::MsgHeaderSize + 20], &odd, 4);
    CHECK(!oss::decodeIq(bad.data() + oss::MsgHeaderSize, bad.size() - oss::MsgHeaderSize, back, y));
    for (uint8_t size : {uint8_t(0), uint8_t(7), uint8_t(17), uint8_t(200)}) {       // sizes no transform has
        bad = m;
        bad[oss::MsgHeaderSize + 42] = size;
        CHECK_MSG(!oss::decodeIq(bad.data() + oss::MsgHeaderSize, bad.size() - oss::MsgHeaderSize, back, y), "size 2^%d", size);
    }
}

// ---- packing: representation, integer coder, wrapper
static uint64_t fnv1a(const std::vector<uint8_t>& b)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint8_t c : b) h = (h ^ c) * 0x100000001b3ull;
    return h;
}

// Input for golden bytes: the standard fixes what mt19937 produces, and each I and Q follows from it exactly. (What
// std::normal_distribution makes of it differs from one standard library to another.)
static std::vector<cfloat> goldenBlock(size_t n, unsigned seed)
{
    std::mt19937 g(seed);
    auto next = [&g] { return float(int32_t(g() >> 16) - 32768) * 0x1p-21f; };
    std::vector<cfloat> x(n);
    for (auto& s : x) { const float i = next(); const float q = next(); s = {i, q}; }
    return x;
}

TEST(todaysBlocksAreUnchanged)
{
    const auto x = goldenBlock(8192, 7);
    oss::IqHeader h; h.count = 8192; h.step = 1.0f / 1024;
    // size and FNV-1a 64 hash of each whole message, recorded before the header could name a coder or a wrapper.
    // Auto and Transform give a transform block here, so their bytes also depend on the FFT's floating-point result.
    struct Was { oss::Coding coding; size_t bytes; uint64_t hash; };
    for (const auto& was : {Was{oss::Coding::Auto, 11081, 0x334354a765a908d4ull},
                            Was{oss::Coding::Samples, 11348, 0x54bda9d279a4a7f7ull},
                            Was{oss::Coding::Transform, 11081, 0x334354a765a908d4ull}}) {
        const auto m = oss::encodeIq(h, x.data(), was.coding);
        CHECK_MSG(m.size() == was.bytes && fnv1a(m) == was.hash, "coding %d: %zu bytes", int(was.coding), m.size());
        CHECK(m == oss::packIq(oss::quantiseIq(h, x.data(), was.coding)));
        CHECK(m.size() > oss::MsgHeaderSize + oss::IqHeaderSize);
        if (m.size() <= oss::MsgHeaderSize + oss::IqHeaderSize) continue;
        for (size_t at : {45, 46, 47}) CHECK(m[oss::MsgHeaderSize + at] == 0);
    }
}

TEST(headerCarriesCoderAndWrap)
{
    auto h = sampleHeader();
    h.coder = oss::CoderArith;
    h.wrap = oss::WrapXz;
    uint8_t p[oss::IqHeaderSize];
    oss::writeIqHeader(p, h);
    CHECK(p[45] == 1 && p[46] == 2 && p[47] == 0);
    oss::IqHeader back;
    CHECK(oss::readIqHeader(p, sizeof p, back));
    CHECK(back.coder == oss::CoderArith && back.wrap == oss::WrapXz);
}

static bool decodes(const std::vector<uint8_t>& m, const oss::Packing* packing = nullptr)
{
    oss::IqHeader h;
    std::vector<cfloat> y;
    return oss::decodeIq(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, h, y, packing);
}

TEST(unknownCoderOrWrapIsRejected)
{
    const auto x = noiseBlock(1024, 0.01f, 31);
    oss::IqHeader h; h.count = 1024; h.step = 0.01f;
    const auto m = oss::encodeIq(h, x.data());
    CHECK(decodes(m));
    auto bad = m; bad[oss::MsgHeaderSize + 45] = 7;
    CHECK(!decodes(bad));
    bad = m; bad[oss::MsgHeaderSize + 46] = 9;
    CHECK(!decodes(bad));
    bad = m; bad[oss::MsgHeaderSize + 46] = 1;
    CHECK(!decodes(bad));
    const oss::Packing none;
    CHECK(!decodes(bad, &none));
}

TEST(decodeIqIntsGivesTheRoundedNumbers)
{
    const auto x = noiseBlock(2048, 0.01f, 32);
    oss::IqHeader h; h.count = 2048; h.step = 0.001f;
    for (auto coding : {oss::Coding::Samples, oss::Coding::Transform}) {
        const auto q = oss::quantiseIq(h, x.data(), coding);
        CHECK(q.ints.size() == 4096 && q.header.coder == oss::CoderRice && q.header.wrap == oss::WrapNone);
        const auto m = oss::packIq(q);
        oss::IqHeader back;
        std::vector<int32_t> ints;
        CHECK(oss::decodeIqInts(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, back, ints));
        CHECK(ints == q.ints && back.codec == q.header.codec);
    }
}

// a stand-in wrapper: runs of equal bytes as (count, byte). It shrinks the code of a block of zeros and grows noise.
static bool runsCompress(const uint8_t* in, size_t n, std::vector<uint8_t>& out)
{
    out.clear();
    for (size_t i = 0; i < n;) {
        size_t j = i + 1;
        while (j < n && j - i < 255 && in[j] == in[i]) j++;
        out.push_back(uint8_t(j - i));
        out.push_back(in[i]);
        i = j;
    }
    return true;
}
static bool runsDecompress(const uint8_t* in, size_t n, uint8_t* out, size_t outLen)
{
    size_t at = 0;
    for (size_t i = 0; i + 1 < n; i += 2) {
        if (in[i] > outLen - at) return false;
        std::memset(out + at, in[i + 1], in[i]);
        at += in[i];
    }
    return n % 2 == 0 && at == outLen;
}

TEST(wrappedPayloadCarriesItsLengthAndComesBack)
{
    const oss::Packing packing{{{oss::WrapZstd, "runs", runsCompress, runsDecompress}}};
    oss::IqHeader h; h.count = 4096; h.step = 0.01f;
    const auto q = oss::quantiseIq(h, std::vector<cfloat>(4096).data(), oss::Coding::Samples);
    const auto plain = oss::packIq(q);
    const auto m = oss::packIq(q, oss::CoderRice, oss::WrapZstd, &packing);
    const size_t at = oss::MsgHeaderSize + oss::IqHeaderSize;
    CHECK(m.size() < plain.size() && m.size() > at + 4 && m[oss::MsgHeaderSize + 46] == oss::WrapZstd);
    if (!(m.size() > at + 4)) return;
    uint32_t len = 0;
    std::memcpy(&len, &m[at], 4);
    CHECK(len == plain.size() - at);
    oss::IqHeader back;
    std::vector<int32_t> ints;
    CHECK(oss::decodeIqInts(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, back, ints, &packing));
    CHECK(ints == q.ints && back.wrap == oss::WrapZstd);
    for (uint32_t lie : {uint32_t(0), len - 1, len + 1, uint32_t(oss::maxCoderBytes(4096) + 1), uint32_t(0xffffffffu)}) {
        auto bad = m;
        std::memcpy(&bad[at], &lie, 4);
        CHECK_MSG(!decodes(bad, &packing), "length %u", lie);
    }
    for (size_t keep = 0; keep < 4; keep++) {          // too short to hold the length
        const std::vector<uint8_t> bad(m.begin(), m.begin() + long(at + keep));
        CHECK(!decodes(bad, &packing));
    }
}

TEST(packingFallsBackWhenItCannotHelp)
{
    const oss::Packing packing{{{oss::WrapZstd, "runs", runsCompress, runsDecompress}}};
    const auto x = noiseBlock(1024, 0.01f, 33);
    oss::IqHeader h; h.count = 1024; h.step = 0.001f;
    const auto q = oss::quantiseIq(h, x.data());
    const auto plain = oss::packIq(q);
    CHECK(oss::packIq(q, 7) == plain);
    CHECK(oss::packIq(q, oss::CoderRice, oss::WrapZstd) == plain);                    // no packing
    CHECK(oss::packIq(q, oss::CoderRice, oss::WrapXz, &packing) == plain);            // not in it
    CHECK(oss::packIq(q, oss::CoderRice, oss::WrapZstd, &packing) == plain);          // it would be bigger
}


// packs q asking for the arithmetic coder, and says whether the block names expectCoder and gives back q's numbers
static bool packsAsArith(const oss::QuantisedBlock& q, uint8_t expectCoder)
{
    const auto m = oss::packIq(q, oss::CoderArith);
    if (m.size() <= oss::MsgHeaderSize + oss::IqHeaderSize || m[oss::MsgHeaderSize + 45] != expectCoder) return false;
    oss::IqHeader h;
    std::vector<int32_t> ints;
    return oss::decodeIqInts(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, h, ints)
        && h.coder == expectCoder && ints == q.ints;
}

TEST(arithBlocksDecodeThroughDecodeIq)
{
    const auto x = noiseBlock(4096, 0.01f, 18);
    oss::IqHeader h; h.count = 4096; h.step = 0.004f;
    for (auto coding : {oss::Coding::Samples, oss::Coding::Transform}) {
        const auto q = oss::quantiseIq(h, x.data(), coding);
        CHECK(packsAsArith(q, oss::CoderArith));
        // byte 42 means nothing in a samples block: the neighbours must not depend on it
        if (coding == oss::Coding::Samples) {
            auto m = oss::packIq(q, oss::CoderArith);
            m[oss::MsgHeaderSize + 42] = 11;
            oss::IqHeader back;
            std::vector<int32_t> ints;
            CHECK(oss::decodeIqInts(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, back, ints) && ints == q.ints);
        }
    }
}

TEST(arithFallsBackToRiceWhenItWouldBeTooBig)
{
    // no known input reaches maxCoderBytes, so the limit is lowered to just under what this block takes
    const auto x = noiseBlock(1024, 0.01f, 19);
    oss::IqHeader h; h.count = 1024; h.step = 0.001f;
    const auto q = oss::quantiseIq(h, x.data(), oss::Coding::Samples);
    std::vector<uint8_t> code;
    oss::arithEncode(q.ints.data(), q.ints.size(), 0, code);
    const auto fits = oss::detail::packIqLimited(q, oss::CoderArith, oss::WrapNone, nullptr, code.size());
    CHECK(fits == oss::packIq(q, oss::CoderArith) && fits[oss::MsgHeaderSize + 45] == oss::CoderArith);
    const auto m = oss::detail::packIqLimited(q, oss::CoderArith, oss::WrapNone, nullptr, code.size() - 1);
    CHECK(m[oss::MsgHeaderSize + 45] == oss::CoderRice);
    CHECK(m == oss::packIq(q, oss::CoderRice));
    oss::IqHeader back;
    std::vector<int32_t> ints;
    CHECK(oss::decodeIqInts(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, back, ints) && ints == q.ints);
}

TEST(arithIsNotUsedForNumbersItCannotCode)
{
    for (int32_t v : {oss::MaxQuantised + 5, -oss::MaxQuantised - 5, INT32_MIN}) {
        oss::QuantisedBlock q;
        q.header.count = 16; q.header.step = 0.01f;
        q.ints.assign(32, 3);
        q.ints[17] = v;
        const auto m = oss::packIq(q, oss::CoderArith);
        oss::IqHeader h;
        std::vector<int32_t> ints, clamped = q.ints;
        clamped[17] = std::clamp(v, -oss::MaxQuantised, oss::MaxQuantised);      // as Rice sends it
        CHECK_MSG(m[oss::MsgHeaderSize + 45] == oss::CoderRice, "%d", v);
        CHECK_MSG(oss::decodeIqInts(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, h, ints) && ints == clamped, "%d", v);
    }
}

TEST(packingNamesAndListsOfThem)
{
    for (uint8_t id : {oss::CoderRice, oss::CoderArith}) CHECK(oss::coderId(oss::coderName(id)) == id);
    for (uint8_t id : {oss::WrapNone, oss::WrapZstd, oss::WrapXz}) CHECK(oss::wrapId(oss::wrapName(id)) == id);
    CHECK(std::string(oss::coderName(oss::CoderArith)) == "arith" && std::string(oss::wrapName(oss::WrapXz)) == "xz");
    CHECK(!oss::coderId("zstd") && !oss::wrapId("rice") && !oss::coderId(""));
    CHECK((oss::parseList(" rice, arith ,,\tx ") == std::vector<std::string>{"rice", "arith", "x"}));
    CHECK(oss::parseList("").empty() && oss::parseList(" , ").empty());
}

TEST(protocolNegotiationSupportsV1FallbackV2AndRejectsMismatch)
{
    // v1 client omits proto_max -> pinned to proto=1, caps=0
    const auto v1 = oss::negotiateProtocol({{"name", "legacy"}}, 1, 2, oss::CapTlv | oss::CapPing);
    CHECK(v1.ok && v1.proto == 1 && v1.caps == 0);

    // v2 client negotiates intersection of capabilities
    const auto v2 = oss::negotiateProtocol(
        {{"name", "modern"}, {"proto_min", "1"}, {"proto_max", "2"}, {"caps", "0x1f"}},
        1, 2, oss::CapTlv | oss::CapPing);
    CHECK(v2.ok && v2.proto == 2 && v2.caps == (oss::CapTlv | oss::CapPing));

    // incompatible version range fails with human-readable error
    const auto bad = oss::negotiateProtocol(
        {{"proto_min", "5"}, {"proto_max", "6"}}, 1, 2, oss::CapTlv);
    CHECK(!bad.ok && !bad.error.empty());
}

TEST(tlvFramingRoundTripsAndRejectsTruncation)
{
    std::vector<oss::Tlv> tlvs = {
        {0x0001, {'a', 'b', 'c'}},
        {0x0002, {0x10, 0x20}},
    };
    const char body[] = "hello";
    const auto frame = oss::messageWithTlv(oss::Msg::Set, tlvs, body, 5);
    oss::MsgHeader mh{};
    CHECK(oss::readMsgHeader(frame.data(), frame.size(), mh) == oss::Parse::Ok);
    CHECK(mh.type == oss::Msg::Set && (mh.flags & oss::MsgFlagHasTlv));

    std::vector<oss::Tlv> out;
    size_t consumed = 0;
    CHECK(oss::decodeTlvBlock(frame.data() + oss::MsgHeaderSize, mh.length, out, consumed));
    CHECK(out.size() == 2 && out[0].tag == 0x0001 && out[0].value.size() == 3);
    CHECK(out[1].tag == 0x0002 && out[1].value.size() == 2);
    CHECK(mh.length - consumed == 5);
    CHECK(std::memcmp(frame.data() + oss::MsgHeaderSize + consumed, "hello", 5) == 0);

    // truncated TLV block must fail cleanly
    CHECK(!oss::decodeTlvBlock(frame.data() + oss::MsgHeaderSize, consumed - 1, out, consumed));
}
