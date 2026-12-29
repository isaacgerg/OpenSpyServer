// SPDX-License-Identifier: AGPL-3.0-only
// The published test vectors of tests/vectors (its README has the layout), and the arithmetic coder's target on the
// excerpt of a live 40 m capture. A build without zstd or xz skips the vectors that need it.
#include "check.h"
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <oss/packing.h>

using oss::cfloat;

namespace {
constexpr size_t At = oss::MsgHeaderSize + oss::IqHeaderSize;
constexpr uint32_t VectorSamples = 4096, VectorBlocks = 3;
const char* const Reps[] = {"samples", "transform"};

using Bytes = std::vector<uint8_t>;

Bytes readFile(const std::string& name)
{
    std::ifstream f(std::string(OSS_VECTORS_DIR) + "/" + name, std::ios::binary);
    Bytes b{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    CHECK_MSG(!b.empty(), "%s is missing or empty", name.c_str());
    return b;
}

uint32_t word(const Bytes& b, size_t i)
{
    const uint8_t* p = b.data() + 4 * i;
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

/// The messages of a .oss file, each with its 8-byte header.
std::vector<Bytes> readMessages(const std::string& name)
{
    const Bytes all = readFile(name);
    std::vector<Bytes> messages;
    size_t at = 0;
    while (at < all.size()) {
        oss::MsgHeader h;
        const bool whole = oss::readMsgHeader(all.data() + at, all.size() - at, h) == oss::Parse::Ok && h.type == oss::Msg::Iq
                           && h.length >= oss::IqHeaderSize && h.length <= all.size() - at - oss::MsgHeaderSize;
        CHECK_MSG(whole, "%s: no whole Iq message at byte %zu", name.c_str(), at);
        if (!whole) break;
        const size_t size = oss::MsgHeaderSize + h.length;
        messages.emplace_back(all.begin() + at, all.begin() + at + size);
        at += size;
    }
    return messages;
}

std::string vectorName(const char* rep, uint8_t coder, uint8_t wrap)
{
    return std::string(rep) + "-" + oss::coderName(coder) + "-" + oss::wrapName(wrap) + ".oss";
}
}

TEST(everyVectorDecodesToItsNumbers)
{
    for (size_t r = 0; r < std::size(Reps); r++) {
        const Bytes ints = readFile(std::string(Reps[r]) + ".ints"), cf32 = readFile(std::string(Reps[r]) + ".cf32");
        const size_t values = 2 * size_t(VectorSamples) * VectorBlocks;
        CHECK(ints.size() == 4 * values);
        CHECK(cf32.size() == 4 * values);
        if (ints.size() != 4 * values || cf32.size() != 4 * values) continue;
        for (uint8_t coder : {oss::CoderRice, oss::CoderArith}) {
            for (uint8_t wrap : {oss::WrapNone, oss::WrapZstd, oss::WrapXz}) {
                const std::string name = vectorName(Reps[r], coder, wrap);
                const auto messages = readMessages(name);
                CHECK_MSG(messages.size() == VectorBlocks, "%s", name.c_str());
                if (wrap != oss::WrapNone && !oss::systemPacking().find(wrap)) {
                    std::printf("    skipped %s: this build has no %s\n", name.c_str(), oss::wrapName(wrap));
                    continue;
                }
                size_t at = 0;       // in values
                for (const auto& m : messages) {
                    oss::IqHeader h;
                    std::vector<int32_t> q;
                    std::vector<cfloat> x;
                    const uint8_t* payload = m.data() + oss::MsgHeaderSize;
                    const size_t n = m.size() - oss::MsgHeaderSize;
                    const bool ok = oss::decodeIqInts(payload, n, h, q, &oss::systemPacking())
                                    && oss::decodeIq(payload, n, h, x, &oss::systemPacking());
                    CHECK_MSG(ok && h.count == VectorSamples, "%s", name.c_str());
                    if (!ok || h.count != VectorSamples || at + q.size() > values) break;
                    CHECK_MSG(h.codec == (r ? oss::CodecTransformRice : oss::CodecRice) && h.coder == coder && h.wrap == wrap,
                              "%s is packed %d/%d/%d", name.c_str(), h.codec, h.coder, h.wrap);
                    size_t wrongInts = 0, wrongSamples = 0;
                    const double tolerance = double(h.step) * 1e-4;
                    for (size_t i = 0; i < q.size(); i++) {
                        wrongInts += q[i] != int32_t(word(ints, at + i));
                        const uint32_t bits = word(cf32, at + i);
                        float want;
                        std::memcpy(&want, &bits, 4);
                        const float got = i % 2 ? x[i / 2].imag() : x[i / 2].real();
                        wrongSamples += !(std::fabs(double(got) - double(want)) <= tolerance);
                    }
                    CHECK_MSG(!wrongInts && !wrongSamples, "%s: %zu integers and %zu sample components differ", name.c_str(), wrongInts, wrongSamples);
                    at += q.size();
                }
                CHECK_MSG(at == values, "%s", name.c_str());
            }
        }
    }
}

TEST(ourCodersStillMakeTheSameBytes)
{
    for (const char* rep : Reps) {
        const Bytes ints = readFile(std::string(rep) + ".ints");
        for (uint8_t coder : {oss::CoderRice, oss::CoderArith}) {
            const std::string name = vectorName(rep, coder, oss::WrapNone);
            size_t at = 0;
            for (const auto& m : readMessages(name)) {
                oss::QuantisedBlock q;
                const bool ok = oss::readIqHeader(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, q.header)
                                && q.header.count == VectorSamples && ints.size() >= 4 * (at + 2 * size_t(VectorSamples));
                CHECK(ok);
                if (!ok) break;
                q.ints.resize(2 * size_t(VectorSamples));
                for (auto& v : q.ints) v = int32_t(word(ints, at++));
                CHECK_MSG(oss::packIq(q, coder) == m, "%s", name.c_str());
            }
            CHECK(at == 2 * size_t(VectorSamples) * VectorBlocks);
        }
    }
}

// also prints what every coder and wrapper costs on the capture
TEST(arithMeetsItsTargetOnThe40mCapture)
{
    const auto messages = readMessages("capture-40m.oss");
    CHECK(messages.size() == 32);
    size_t bytes[2][3] = {}, values = 0;
    for (const auto& m : messages) {
        oss::QuantisedBlock q;
        const bool ok = oss::decodeIqInts(m.data() + oss::MsgHeaderSize, m.size() - oss::MsgHeaderSize, q.header, q.ints);
        CHECK(ok && q.header.coder == oss::CoderRice && q.header.wrap == oss::WrapNone);
        if (!ok) return;
        values += q.ints.size();
        bytes[0][0] += m.size() - At;          // what the server sent
        for (uint8_t coder : {oss::CoderRice, oss::CoderArith}) {
            const Bytes coded = oss::packIq(q, coder);
            if (coder == oss::CoderArith) bytes[coder][0] += coded.size() - At;
            for (uint8_t wrap : {oss::WrapZstd, oss::WrapXz})
                bytes[coder][wrap] += oss::wrapIq(coded, wrap, &oss::systemPacking()).size() - At;
        }
    }
    if (!values) return;
    const auto bits = [&](size_t b) { return 8.0 * double(b) / double(values); };
    for (uint8_t coder : {oss::CoderRice, oss::CoderArith})
        for (uint8_t wrap : {oss::WrapNone, oss::WrapZstd, oss::WrapXz})
            if (wrap == oss::WrapNone || oss::systemPacking().find(wrap))
                std::printf("    %-5s %-4s %.4f bits a value\n", oss::coderName(coder), oss::wrapName(wrap), bits(bytes[coder][wrap]));
    CHECK_MSG(std::fabs(bits(bytes[0][0]) - 3.22) <= 0.03, "rice %.4f", bits(bytes[0][0]));
    // The design's 3.10 is for the whole capture, where arith spends 3.0970 (635 blocks). These first 32 blocks are a
    // little harder: arith 3.1034, Rice 3.2354.
    CHECK_MSG(bits(bytes[1][0]) <= 3.11, "arith %.4f", bits(bytes[1][0]));
    CHECK_MSG(bits(bytes[1][0]) <= 0.96 * bits(bytes[0][0]), "arith %.4f, rice %.4f", bits(bytes[1][0]), bits(bytes[0][0]));
}
