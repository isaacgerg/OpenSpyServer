// SPDX-License-Identifier: AGPL-3.0-only
#include "check.h"
#include <algorithm>
#include <cmath>
#include <random>
#include <oss/arith.h>
#include <oss/codec.h>
#include <oss/protocol.h>

using oss::cfloat;

static std::vector<int32_t> gaussianInts(size_t n, double sigma, unsigned seed)
{
    std::mt19937 g(seed);
    std::normal_distribution<double> d(0, sigma);
    std::vector<int32_t> v(n);
    for (auto& x : v) x = int32_t(std::lrint(d(g)));
    return v;
}

static bool roundTrips(const std::vector<int32_t>& v, size_t* bytes = nullptr)
{
    std::vector<uint8_t> code;
    oss::riceEncode(v.data(), v.size(), code);
    if (bytes) *bytes = code.size();
    std::vector<int32_t> back(v.size(), 12345);
    return oss::riceDecode(code.data(), code.size(), back.data(), back.size()) && back == v;
}

TEST(riceGivesBackNoiseOfEverySize)
{
    for (double sigma : {0.3, 1.0, 2.0, 37.0, 900.0, 250000.0})
        CHECK_MSG(roundTrips(gaussianInts(10007, sigma, 1)), "sigma %g", sigma);
}

TEST(riceGivesBackTheLargestAndSmallestNumbers)
{
    std::vector<int32_t> v = {0, 1, -1, oss::MaxQuantised, -oss::MaxQuantised, 7, -8, 1 << 20, -(1 << 20), 0, 0, 3};
    CHECK(roundTrips(v));
    // a pulse far above its neighbours (the escape in the code)
    auto w = gaussianInts(1000, 1.0, 2);
    w[500] = 123456789; w[501] = -98765432;
    CHECK(roundTrips(w));
}

TEST(riceGivesBackLengthsThatAreNotWholeChunks)
{
    for (size_t n : {size_t(0), size_t(1), size_t(2), size_t(255), size_t(256), size_t(257), size_t(513)})
        CHECK_MSG(roundTrips(gaussianInts(n, 3.0, 3)), "n %zu", n);
}

TEST(riceSpendsCloseToTheEntropyOnNoise)
{
    // Noise rounded to a step of one sigma has an entropy of 2.10 bits a number; half a sigma, 3.05.
    size_t bytes = 0;
    CHECK(roundTrips(gaussianInts(200000, 1.0, 4), &bytes));
    const double bits1 = 8.0 * double(bytes) / 200000;
    CHECK_MSG(bits1 < 2.45, "%.3f bits a number at one sigma", bits1);
    CHECK(roundTrips(gaussianInts(200000, 2.0, 5), &bytes));
    const double bits2 = 8.0 * double(bytes) / 200000;
    CHECK_MSG(bits2 < 3.40, "%.3f bits a number at half a sigma", bits2);
}

TEST(riceFollowsALevelThatChanges)
{
    // quiet, then loud, then quiet: each stretch must cost what it would alone, give or take
    auto v = gaussianInts(4096, 1.0, 6);
    auto loud = gaussianInts(4096, 4000.0, 7);
    v.insert(v.end(), loud.begin(), loud.end());
    auto quiet = gaussianInts(4096, 1.0, 8);
    v.insert(v.end(), quiet.begin(), quiet.end());
    size_t bytes = 0;
    CHECK(roundTrips(v, &bytes));
    const double expected = 4096 * (2.3 + 14.1 + 2.3) / 8;     // 14.1: log2(4000 * 4.13) + a little
    CHECK_MSG(double(bytes) < expected * 1.05, "%zu bytes against about %.0f", bytes, expected);
}

TEST(riceDecodeRefusesDataThatEndsEarly)
{
    auto v = gaussianInts(3000, 50.0, 9);
    std::vector<uint8_t> code;
    oss::riceEncode(v.data(), v.size(), code);
    std::vector<int32_t> back(v.size());
    for (size_t cut : {size_t(0), size_t(1), code.size() / 2, code.size() - 1})
        CHECK_MSG(!oss::riceDecode(code.data(), cut, back.data(), back.size()), "cut at %zu of %zu", cut, code.size());
}

TEST(riceDecodeSurvivesNonsense)
{
    // Whatever the bytes are, the decoder says yes or no and stays inside them (run under the address sanitiser).
    std::mt19937 g(10);
    std::vector<int32_t> back(5000);
    for (int trial = 0; trial < 200; trial++) {
        std::vector<uint8_t> junk(size_t(g() % 4000));
        for (auto& b : junk) b = uint8_t(g());
        oss::riceDecode(junk.data(), junk.size(), back.data(), back.size());
    }
    std::vector<uint8_t> ones(1000, 0xFF);
    CHECK(!oss::riceDecode(ones.data(), ones.size(), back.data(), back.size()));
}

TEST(quantiseErrsByAtMostHalfAStep)
{
    std::mt19937 g(11);
    std::normal_distribution<float> d(0, 0.02f);
    std::vector<cfloat> x(5000), y(5000);
    for (auto& s : x) s = {d(g), d(g)};
    for (float step : {1.0f / 32768, 0.003f, 0.02f}) {
        std::vector<int32_t> q(2 * x.size());
        oss::quantise(x.data(), x.size(), step, q.data());
        oss::dequantise(q.data(), x.size(), step, y.data());
        float worst = 0;
        for (size_t i = 0; i < x.size(); i++)
            worst = std::max({worst, std::abs(x[i].real() - y[i].real()), std::abs(x[i].imag() - y[i].imag())});
        CHECK_MSG(worst <= 0.5f * step * 1.0001f, "step %g: worst error %g", step, worst);
    }
}

TEST(quantiseClampsWhatIsTooLargeAndZeroesWhatIsNotANumber)
{
    const float nan = std::nanf(""), inf = INFINITY;
    std::vector<cfloat> x = {{1e30f, -1e30f}, {nan, 0.5f}, {inf, -inf}};
    std::vector<int32_t> q(6);
    oss::quantise(x.data(), x.size(), 1e-6f, q.data());
    CHECK(q[0] == oss::MaxQuantised && q[1] == -oss::MaxQuantised);
    CHECK(q[2] == 0 && q[3] == 500000);
    CHECK(q[4] == oss::MaxQuantised && q[5] == -oss::MaxQuantised);
}

TEST(fftPutsAToneInItsBinAndInverseUndoesIt)
{
    const size_t n = 256;
    oss::Fft f(n);
    std::vector<std::complex<double>> x(n), original;
    std::mt19937 g(12);
    std::normal_distribution<double> d(0, 1);
    for (size_t i = 0; i < n; i++) x[i] = std::polar(1.0, 2 * M_PI * 5 * double(i) / n);
    f.forward(x.data());
    for (size_t k = 0; k < n; k++) CHECK_MSG(std::abs(std::abs(x[k]) - (k == 5 ? double(n) : 0.0)) < 1e-9, "bin %zu is %g", k, std::abs(x[k]));
    for (auto& v : x) v = {d(g), d(g)};
    original = x;
    f.forward(x.data());
    f.inverse(x.data());
    double worst = 0;
    for (size_t i = 0; i < n; i++) worst = std::max(worst, std::abs(x[i] / double(n) - original[i]));
    CHECK_MSG(worst < 1e-12, "worst %g", worst);
}

// ---- the arithmetic coder (coder 1)
static bool arithRoundTrips(const std::vector<int32_t>& v, uint32_t pieceLog2, size_t* bytes = nullptr)
{
    std::vector<uint8_t> code;
    oss::arithEncode(v.data(), v.size(), pieceLog2, code);
    if (bytes) *bytes = code.size();
    std::vector<int32_t> back(v.size(), 12345);
    return oss::arithDecode(code.data(), code.size(), back.data(), back.size(), pieceLog2) && back == v;
}

TEST(arithGivesBackNoiseOfEverySize)
{
    for (double sigma : {0.3, 1.0, 2.0, 37.0, 900.0, 250000.0}) {
        CHECK_MSG(arithRoundTrips(gaussianInts(10007, sigma, 1), 0), "samples, sigma %g", sigma);
        CHECK_MSG(arithRoundTrips(gaussianInts(8192, sigma, 13), 11), "transform, sigma %g", sigma);
    }
}

TEST(arithGivesBackTheExtremes)
{
    const std::vector<int32_t> v = {0, 1, -1, oss::MaxQuantised, -oss::MaxQuantised, 7, -8, 1 << 20, -(1 << 20), 0, 0, 3};
    for (uint32_t log2 : {0u, 1u, 11u}) CHECK_MSG(arithRoundTrips(v, log2), "piece 2^%u", log2);
    for (uint32_t log2 : {0u, 8u, 11u}) {
        CHECK_MSG(arithRoundTrips(std::vector<int32_t>(4096, 0), log2), "zeros, piece 2^%u", log2);
        for (size_t n : {size_t(0), size_t(1), size_t(2)})
            CHECK_MSG(arithRoundTrips(gaussianInts(n, 3.0, 14), log2), "n %zu, piece 2^%u", n, log2);
    }
}

TEST(arithAppendsToWhatIsThere)
{
    const auto v = gaussianInts(1000, 5.0, 15);
    std::vector<uint8_t> alone, after = {1, 2, 3};
    oss::arithEncode(v.data(), v.size(), 0, alone);
    oss::arithEncode(v.data(), v.size(), 0, after);
    CHECK(after.size() == 3 + alone.size() && after[0] == 1 && after[2] == 3);
    CHECK(std::equal(alone.begin(), alone.end(), after.begin() + 3));
}

TEST(arithNeverReadsOutsideItsInput)
{
    const auto v = gaussianInts(8192, 2.0, 16);
    std::vector<uint8_t> code;
    oss::arithEncode(v.data(), v.size(), 11, code);
    std::vector<int32_t> back(v.size());
    // each truncation in its own allocation, so that the address sanitiser sees one byte too far
    for (size_t cut = 0; cut < code.size(); cut++) {
        const std::vector<uint8_t> part(code.begin(), code.begin() + long(cut));
        CHECK_MSG(!oss::arithDecode(part.data(), part.size(), back.data(), back.size(), 11), "cut at %zu of %zu", cut, code.size());
    }
    std::mt19937 g(17);
    // corrupted data may well decode to other numbers: this only checks that nothing crashes or reads outside (ASan)
    for (int trial = 0; trial < 2000; trial++) {
        auto bad = code;
        bad[g() % bad.size()] ^= uint8_t(1 + g() % 255);
        oss::arithDecode(bad.data(), bad.size(), back.data(), back.size(), 11);
    }
    auto bad = code; bad[0] = 1;                                        // the first byte is always 0
    CHECK(!oss::arithDecode(bad.data(), bad.size(), back.data(), back.size(), 11));
    const std::vector<uint8_t> ones = [] { std::vector<uint8_t> b(1000, 0xFF); b[0] = 0; return b; }();
    CHECK(!oss::arithDecode(ones.data(), ones.size(), back.data(), back.size(), 0));     // more than 29 prefix ones
}

TEST(arithBeatsRiceOnNoise)
{
    const auto v = gaussianInts(200000, 2.0, 5);
    std::vector<uint8_t> rice;
    oss::riceEncode(v.data(), v.size(), rice);
    for (uint32_t log2 : {0u, 11u}) {
        size_t bytes = 0;
        CHECK(arithRoundTrips(v, log2, &bytes));
        const double bits = 8.0 * double(bytes) / 200000, riceBits = 8.0 * double(rice.size()) / 200000;
        std::printf("    sigma 2, piece 2^%u: arith %.3f bits a value, Rice %.3f\n", log2, bits, riceBits);
        CHECK_MSG(double(bytes) < 0.99 * double(rice.size()), "%zu bytes against Rice's %zu", bytes, rice.size());
        CHECK_MSG(bits < 3.25, "%.3f bits a value", bits);
    }
}

TEST(arith2RoundTripsAndRejectsBadInput)
{
    for (uint32_t log2 : {0u, 8u, 11u}) {
        for (const auto& v : {gaussianInts(8192, 2.0, 21), std::vector<int32_t>(4096, 0),
                              std::vector<int32_t>{0, 1, -1, oss::MaxQuantised, -oss::MaxQuantised, 42, -99, 0}}) {
            std::vector<uint8_t> code;
            oss::arith2Encode(v.data(), v.size(), log2, code);
            std::vector<int32_t> back(v.size(), 12345);
            CHECK_MSG(oss::arith2Decode(code.data(), code.size(), back.data(), back.size(), log2), "decode failed log2=%u", log2);
            CHECK_MSG(back == v, "mismatch log2=%u", log2);
        }
    }
    const auto v = gaussianInts(4096, 2.0, 22);
    std::vector<uint8_t> code;
    oss::arith2Encode(v.data(), v.size(), 11, code);
    std::vector<int32_t> back(v.size());
    for (size_t cut = 0; cut < code.size(); cut += 17) {
        const std::vector<uint8_t> part(code.begin(), code.begin() + long(cut));
        CHECK(!oss::arith2Decode(part.data(), part.size(), back.data(), back.size(), 11));
    }
    auto bad = code; bad[0] = 1;
    CHECK(!oss::arith2Decode(bad.data(), bad.size(), back.data(), back.size(), 11));
}

TEST(pnsRoundTripsDeterministicallyAndCompresses)
{
    // 8192 samples: Gaussian noise floor + strong carrier at bin 200
    constexpr size_t N = 8192, FftN = 2048;
    std::mt19937 g(99);
    std::normal_distribution<float> nd(0.0f, 0.01f);
    std::vector<cfloat> x(N);
    for (size_t i = 0; i < N; i++) {
        const float ph = float(2.0 * M_PI * 200.0 * double(i) / double(FftN));
        x[i] = cfloat(nd(g) + 0.1f * std::cos(ph), nd(g) + 0.1f * std::sin(ph));
    }
    oss::IqHeader h;
    h.sampleIndex = 123456;
    h.count = N;
    h.step = 0.005f;
    h.floorDb = float(10.0 * std::log10(2.0 * 0.01 * 0.01));

    const auto tb = oss::transformIq(x.data(), x.size());
    const auto exact = oss::packIq(oss::quantiseIqFromTransform(h, x.data(), tb, oss::Coding::Transform), oss::CoderArith2);
    for (uint8_t coder : {oss::CoderRice, oss::CoderArith, oss::CoderArith2}) {
        const auto pns = oss::packPnsIq(h, tb, 5.0f, coder);
        CHECK_MSG(pns.size() < exact.size() / 2, "PNS (%zu) should be < half of exact (%zu)", pns.size(), exact.size());
        oss::IqHeader dh;
        std::vector<cfloat> y1, y2;
        CHECK(oss::decodeIq(pns.data() + oss::MsgHeaderSize, pns.size() - oss::MsgHeaderSize, dh, y1));
        CHECK(oss::decodeIq(pns.data() + oss::MsgHeaderSize, pns.size() - oss::MsgHeaderSize, dh, y2));
        CHECK(dh.codec == oss::CodecPns && dh.coder == coder && y1.size() == N);
        // Deterministic reconstruction from sampleIndex
        CHECK(y1 == y2);
        // Carrier bin 200 must be preserved accurately
        const auto tbOut = oss::transformIq(y1.data(), y1.size());
        const double origMag = std::abs(tb.bins[200]), outMag = std::abs(tbOut.bins[200]);
        CHECK_MSG(std::abs(origMag - outMag) < 0.05 * origMag, "carrier mag %.4f vs %.4f", outMag, origMag);
        // Truncated PNS payload must be rejected
        CHECK(!oss::decodeIq(pns.data() + oss::MsgHeaderSize, oss::IqHeaderSize + 10, dh, y2));
    }
}
