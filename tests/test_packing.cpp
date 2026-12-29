// SPDX-License-Identifier: AGPL-3.0-only
// The zstd and xz wrappers of oss_packing. A build without one of them skips the tests that need it.
#include "check.h"
#include <cmath>
#include <cstring>
#include <random>
#include <oss/packing.h>

using oss::cfloat;

static constexpr size_t At = oss::MsgHeaderSize + oss::IqHeaderSize;     // where a message's coded bytes begin

static bool have(uint8_t id)
{
    if (oss::systemPacking().find(id)) return true;
    std::printf("    skipped: this build has no %s\n", id == oss::WrapZstd ? "zstd" : "xz");
    return false;
}

// a tone that repeats every 16 samples: its code repeats too, so every wrapper shrinks it
static oss::QuantisedBlock toneBlock(oss::Coding coding)
{
    std::vector<cfloat> x(4096);
    for (size_t i = 0; i < x.size(); i++) {
        const float a = float(i % 16) * 0.39269908f;
        x[i] = {0.5f * std::cos(a), 0.5f * std::sin(a)};
    }
    oss::IqHeader h; h.count = uint32_t(x.size()); h.step = 0.001f;
    return oss::quantiseIq(h, x.data(), coding);
}

static oss::QuantisedBlock noiseBlock(oss::Coding coding)
{
    std::mt19937 g(5);
    std::normal_distribution<float> d(0, 0.01f);
    std::vector<cfloat> x(4096);
    for (auto& s : x) s = {d(g), d(g)};
    oss::IqHeader h; h.count = uint32_t(x.size()); h.step = 0.01f;
    return oss::quantiseIq(h, x.data(), coding);
}

static bool decodeInts(const std::vector<uint8_t>& m, std::vector<int32_t>& ints)
{
    oss::IqHeader h;
    return oss::decodeIqInts(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, h, ints, &oss::systemPacking());
}

static std::vector<uint8_t> wrapped(const oss::QuantisedBlock& q, uint8_t wrap)
{
    return oss::packIq(q, oss::CoderRice, wrap, &oss::systemPacking());
}

TEST(everyCoderAndWrapperGivesBackTheSameNumbers)
{
    for (auto coding : {oss::Coding::Samples, oss::Coding::Transform}) {
        for (const auto& q : {toneBlock(coding), noiseBlock(coding)}) {
            std::vector<cfloat> first;
            for (uint8_t coder : {oss::CoderRice, oss::CoderArith}) {
                for (uint8_t wrap : {oss::WrapNone, oss::WrapZstd, oss::WrapXz}) {
                    if (wrap != oss::WrapNone && !have(wrap)) continue;
                    const auto m = oss::packIq(q, coder, wrap, &oss::systemPacking());
                    std::vector<int32_t> ints;
                    CHECK_MSG(decodeInts(m, ints) && ints == q.ints, "coder %d wrap %d", coder, wrap);
                    oss::IqHeader h;
                    std::vector<cfloat> y;
                    CHECK(oss::decodeIq(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, h, y, &oss::systemPacking()));
                    if (first.empty()) first = y;
                    CHECK_MSG(y.size() == first.size() && !std::memcmp(y.data(), first.data(), y.size() * sizeof(cfloat)), "coder %d wrap %d", coder, wrap);
                }
            }
        }
    }
}

TEST(aWrapperIsUsedWhereItHelps)
{
    for (uint8_t wrap : {oss::WrapZstd, oss::WrapXz}) {
        if (!have(wrap)) continue;
        for (auto coding : {oss::Coding::Samples, oss::Coding::Transform}) {
            const auto q = toneBlock(coding);
            const auto m = wrapped(q, wrap);
            CHECK(m.size() < oss::packIq(q).size());
            CHECK_MSG(m[oss::MsgHeaderSize + 46] == wrap, "wrap %d", wrap);
        }
    }
}

TEST(aWrapperThatDoesNotHelpIsLeftOff)
{
    if (!have(oss::WrapZstd)) return;
    std::mt19937 g(6);
    auto q = noiseBlock(oss::Coding::Samples);
    for (auto& v : q.ints) v = int32_t(g() >> 2) - (1 << 29);
    const auto m = wrapped(q, oss::WrapZstd);
    CHECK(m[oss::MsgHeaderSize + 46] == oss::WrapNone);
    CHECK(m == oss::packIq(q));
}

TEST(codingOnceAndWrappingItGivesTheSameBytes)
{
    for (const auto& q : {toneBlock(oss::Coding::Samples), noiseBlock(oss::Coding::Transform)})
        for (uint8_t coder : {oss::CoderRice, oss::CoderArith}) {
            const auto coded = oss::packIq(q, coder);
            for (uint8_t wrap : {oss::WrapNone, oss::WrapZstd, oss::WrapXz, uint8_t(9)}) {
                const auto m = oss::wrapIq(coded, wrap, &oss::systemPacking());
                CHECK_MSG(m == oss::packIq(q, coder, wrap, &oss::systemPacking()), "coder %d wrap %d", coder, wrap);
                CHECK(oss::wrapIq(m, oss::WrapZstd, &oss::systemPacking()) == (m[oss::MsgHeaderSize + 46] ? m : oss::packIq(q, coder, oss::WrapZstd, &oss::systemPacking())));
            }
            CHECK(oss::wrapIq(coded, oss::WrapZstd, nullptr) == coded);
        }
}

// PROTOCOL.md: a zstd frame that states its content size; an .xz stream with a CRC32 check
TEST(theWrappedBytesAreTheFormatsNamed)
{
    const auto q = toneBlock(oss::Coding::Samples);
    if (have(oss::WrapZstd)) {
        const auto m = wrapped(q, oss::WrapZstd);
        CHECK(m.size() > At + 4 + 6 && !std::memcmp(&m[At + 4], "\x28\xb5\x2f\xfd", 4));
        const uint8_t descriptor = m[At + 4 + 4];
        CHECK((descriptor & 0x20) || (descriptor >> 6));     // the content size is there
        CHECK(descriptor & 0x04);                            // and a content checksum
    }
    if (have(oss::WrapXz)) {
        const auto m = wrapped(q, oss::WrapXz);
        CHECK(m.size() > At + 4 + 12 && !std::memcmp(&m[At + 4], "\xfd" "7zXZ\0\0\x01", 8));
    }
}

// without its checksum a frame is still good zstd, and damage to it would go unseen
TEST(aZstdFrameWithoutAChecksumIsRejected)
{
    if (!have(oss::WrapZstd)) return;
    const auto q = toneBlock(oss::Coding::Samples);
    auto m = wrapped(q, oss::WrapZstd);
    CHECK(m[oss::MsgHeaderSize + 46] == oss::WrapZstd);
    m[At + 4 + 4] &= uint8_t(~0x04);
    m.erase(m.end() - 4, m.end());                           // the checksum is the frame's last four bytes
    std::vector<int32_t> ints;
    CHECK(!decodeInts(m, ints));
}

// a preset above 6 is taken as 6: the encoder's memory, allocated for every block, grows with it
TEST(theHighestLevelsStillDecode)
{
    oss::setPackingLevels(22, 9);
    const auto q = toneBlock(oss::Coding::Samples);
    for (uint8_t wrap : {oss::WrapZstd, oss::WrapXz}) {
        if (!have(wrap)) continue;
        const auto m = wrapped(q, wrap);
        std::vector<int32_t> ints;
        CHECK_MSG(m[oss::MsgHeaderSize + 46] == wrap && decodeInts(m, ints) && ints == q.ints, "wrap %d", wrap);
        // the first block header of an .xz stream names the dictionary: 22 is preset 6's 8 MiB
        if (wrap == oss::WrapXz) {
            size_t i = At + 4 + 14;                                                  // past the sizes the header may state
            while (i + 3 < m.size() && !(m[i] == 0x21 && m[i + 1] == 0x01)) i++;     // the LZMA2 filter and its one byte
            CHECK_MSG(i + 3 < m.size() && m[i + 2] == 22, "dictionary %d", m[i + 2]);
        }
    }
    oss::setPackingLevels(3, 1);
}

TEST(wrappedLengthsThatLieAreRejected)
{
    const auto q = toneBlock(oss::Coding::Samples);
    for (uint8_t wrap : {oss::WrapZstd, oss::WrapXz}) {
        if (!have(wrap)) continue;
        const auto m = wrapped(q, wrap);
        CHECK(m[oss::MsgHeaderSize + 46] == wrap);
        uint32_t len = 0;
        std::memcpy(&len, &m[At], 4);
        for (uint32_t lie : {uint32_t(0), uint32_t(oss::maxCoderBytes(q.header.count) + 1), len - 1, len + 1}) {
            auto bad = m;
            std::memcpy(&bad[At], &lie, 4);
            std::vector<int32_t> ints;
            CHECK_MSG(!decodeInts(bad, ints), "wrap %d length %u", wrap, lie);
        }
    }
}

TEST(brokenWrappedPayloadsAreRejected)
{
    const auto q = toneBlock(oss::Coding::Samples);
    for (uint8_t wrap : {oss::WrapZstd, oss::WrapXz}) {
        if (!have(wrap)) continue;
        const auto m = wrapped(q, wrap);
        CHECK(m[oss::MsgHeaderSize + 46] == wrap);
        std::vector<int32_t> ints;
        for (size_t keep = At; keep < m.size(); keep++) {
            const std::vector<uint8_t> bad(m.begin(), m.begin() + long(keep));      // its own buffer, so a read past it is seen
            CHECK_MSG(!decodeInts(bad, ints), "wrap %d cut to %zu", wrap, keep);
        }
        auto longer = m;                                     // one frame or stream, and nothing after it
        longer.insert(longer.end(), m.begin() + long(At + 4), m.end());
        CHECK_MSG(!decodeInts(longer, ints), "wrap %d twice", wrap);
        std::mt19937 g(7);
        for (int i = 0; i < 500; i++) {
            auto bad = m;
            const size_t where = At + g() % (m.size() - At);
            bad[where] ^= uint8_t(1 + g() % 255);
            const bool ok = decodeInts(bad, ints);
            CHECK_MSG(!ok || ints == q.ints, "wrap %d byte %zu", wrap, where - At);       // both formats carry a checksum
        }
    }
}
