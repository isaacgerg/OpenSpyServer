// SPDX-License-Identifier: AGPL-3.0-only
// Writes the test vectors of tests/vectors (its README has the layout):
//     oss-vectors DIR              the 12 combinations, and the integers and samples they decode to
//     oss-vectors DIR CAPTURE      also DIR/capture-40m.oss, from the first 32 blocks of a capture file
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <oss/packing.h>

using oss::cfloat;
using Bytes = std::vector<uint8_t>;

namespace {
constexpr uint32_t Count = 4096, Blocks = 3;
constexpr size_t At = oss::MsgHeaderSize + oss::IqHeaderSize;
constexpr float Step = 1.0f / 1024;
constexpr double Sigma = 2;       // of the noise in each of I and Q, in steps
constexpr double TwoPi = 6.283185307179586;

void put32(Bytes& b, uint32_t v)
{
    for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}

bool writeFile(const std::string& path, const Bytes& b)
{
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { std::perror(path.c_str()); return false; }
    const bool ok = std::fwrite(b.data(), 1, b.size(), f) == b.size();
    return std::fclose(f) == 0 && ok;
}

/// Noise with carriers 31 dB above, 12 dB above and 7 dB below its power; the last block is silent. The normal
/// numbers are made here (Box-Muller), because std::normal_distribution differs from one library to the next.
std::vector<cfloat> band()
{
    struct Carrier { double db, cyclesPerSample; };
    constexpr Carrier carriers[] = {{31, 0.1234}, {12, -0.2718}, {-7, 0.3721}};
    std::mt19937 g(2026);
    const double noisePower = 2 * Sigma * Sigma;
    std::vector<cfloat> x(size_t(Count) * Blocks);
    for (size_t n = 0; n < size_t(Count) * (Blocks - 1); n++) {
        const double u1 = (double(g()) + 1) / 4294967296.0, u2 = double(g()) / 4294967296.0;
        const double radius = Sigma * std::sqrt(-2 * std::log(u1));
        double re = radius * std::cos(TwoPi * u2), im = radius * std::sin(TwoPi * u2);
        for (const auto& c : carriers) {
            const double amplitude = std::sqrt(noisePower * std::pow(10.0, c.db / 10)), angle = TwoPi * c.cyclesPerSample * double(n);
            re += amplitude * std::cos(angle);
            im += amplitude * std::sin(angle);
        }
        x[n] = {float(re * Step), float(im * Step)};
    }
    return x;
}

/// coded (a message without a wrapper) in wrapper w. Unlike wrapIq this wraps even where that makes the block bigger,
/// so that every block of a wrapped vector tries a decoder's unwrapping.
bool wrapAlways(const Bytes& coded, const oss::Wrapper& w, Bytes& out)
{
    oss::IqHeader h;
    Bytes packed;
    if (!oss::readIqHeader(coded.data() + oss::MsgHeaderSize, coded.size() - oss::MsgHeaderSize, h)
        || !w.compress(coded.data() + At, coded.size() - At, packed)) return false;
    h.wrap = w.id;
    out.assign(At, 0);
    put32(out, uint32_t(coded.size() - At));
    out.insert(out.end(), packed.begin(), packed.end());
    oss::writeIqHeader(out.data() + oss::MsgHeaderSize, h);
    oss::writeMsgHeader(out.data(), oss::Msg::Iq, uint32_t(out.size() - oss::MsgHeaderSize));
    return true;
}

bool writeVectors(const std::string& dir)
{
    for (uint8_t wrap : {oss::WrapZstd, oss::WrapXz})
        if (!oss::systemPacking().find(wrap)) { std::fprintf(stderr, "this build has no %s\n", oss::wrapName(wrap)); return false; }
    const std::vector<cfloat> x = band();
    for (const bool transform : {false, true}) {
        const std::string rep = dir + (transform ? "/transform" : "/samples");
        Bytes ints, cf32, files[2][3];
        for (uint32_t block = 0; block < Blocks; block++) {
            oss::IqHeader h;
            h.sampleIndex = uint64_t(block) * Count;
            h.epoch = 1;
            h.count = Count;
            h.step = Step;
            h.floorDb = float(10 * std::log10(2 * Sigma * Sigma * double(Step) * double(Step)));
            const auto q = oss::quantiseIq(h, x.data() + h.sampleIndex, transform ? oss::Coding::Transform : oss::Coding::Samples);
            for (int32_t v : q.ints) put32(ints, uint32_t(v));
            for (uint8_t coder : {oss::CoderRice, oss::CoderArith}) {
                const Bytes coded = oss::packIq(q, coder);
                files[coder][oss::WrapNone].insert(files[coder][oss::WrapNone].end(), coded.begin(), coded.end());
                for (uint8_t wrap : {oss::WrapZstd, oss::WrapXz}) {
                    Bytes m;
                    if (!wrapAlways(coded, *oss::systemPacking().find(wrap), m)) return false;
                    files[coder][wrap].insert(files[coder][wrap].end(), m.begin(), m.end());
                }
                if (coder == oss::CoderRice) {
                    oss::IqHeader read;
                    std::vector<cfloat> y;
                    if (!oss::decodeIq(coded.data() + oss::MsgHeaderSize, coded.size() - oss::MsgHeaderSize, read, y)) return false;
                    for (const cfloat& s : y)
                        for (float part : {s.real(), s.imag()}) {
                            uint32_t bits;
                            std::memcpy(&bits, &part, 4);
                            put32(cf32, bits);
                        }
                }
            }
        }
        if (!writeFile(rep + ".ints", ints) || !writeFile(rep + ".cf32", cf32)) return false;
        for (uint8_t coder : {oss::CoderRice, oss::CoderArith})
            for (uint8_t wrap : {oss::WrapNone, oss::WrapZstd, oss::WrapXz})
                if (!writeFile(rep + "-" + oss::coderName(coder) + "-" + oss::wrapName(wrap) + ".oss", files[coder][wrap])) return false;
    }
    return true;
}

/// A capture file is a run of records: eight u32 (count, representation, transformLog2, the bits of the step, the bits
/// of the noise floor, payload bytes, flags, epoch), 2 * count int32 (the block's integers), then the Rice payload.
bool writeCapture(const std::string& dir, const char* path)
{
    constexpr uint32_t Wanted = 32, Samples = 8192;
    FILE* f = std::fopen(path, "rb");
    if (!f) { std::perror(path); return false; }
    Bytes out;
    uint32_t block = 0;
    for (; block < Wanted; block++) {
        uint32_t rec[8];
        if (std::fread(rec, 4, 8, f) != 8 || rec[0] != Samples || rec[5] > oss::maxCoderBytes(Samples)) break;
        std::vector<int32_t> ints(2 * size_t(Samples)), decoded(ints.size());
        Bytes payload(rec[5]);
        if (std::fread(ints.data(), 4, ints.size(), f) != ints.size() || std::fread(payload.data(), 1, payload.size(), f) != payload.size()
            || !oss::riceDecode(payload.data(), payload.size(), decoded.data(), decoded.size()) || decoded != ints) break;
        oss::IqHeader h;
        h.sampleIndex = uint64_t(block) * Samples;
        h.count = rec[0];
        h.codec = uint8_t(rec[1]);
        h.transformLog2 = uint8_t(rec[2]);
        std::memcpy(&h.step, &rec[3], 4);
        std::memcpy(&h.floorDb, &rec[4], 4);
        h.flags = uint8_t(rec[6]);
        h.epoch = rec[7];
        const size_t at = out.size();
        out.resize(at + At);
        oss::writeMsgHeader(out.data() + at, oss::Msg::Iq, uint32_t(oss::IqHeaderSize + payload.size()));
        oss::writeIqHeader(out.data() + at + oss::MsgHeaderSize, h);
        out.insert(out.end(), payload.begin(), payload.end());
    }
    std::fclose(f);
    if (block != Wanted) { std::fprintf(stderr, "%s: block %u is missing or bad\n", path, block); return false; }
    return writeFile(dir + "/capture-40m.oss", out);
}
}

int main(int argc, char** argv)
{
    if (argc < 2 || argc > 3) { std::fprintf(stderr, "usage: oss-vectors DIR [CAPTURE]\n"); return 2; }
    if (!writeVectors(argv[1])) return 1;
    return argc < 3 || writeCapture(argv[1], argv[2]) ? 0 : 1;
}
