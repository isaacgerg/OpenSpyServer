// SPDX-License-Identifier: AGPL-3.0-only
#include "check.h"
#include "../src/traffichistory.h"
#include <map>
#include <algorithm>
#include <cmath>
#include <random>
#include "../src/blocker.h"
#include <cstring>
#include <string>
#include <vector>
#include "cityfile.h"
#include "../src/budget.h"
#include "../src/geodb.h"
#include "../src/listening.h"
#include "../src/logfile.h"
#include "../src/platform.h"
#include <filesystem>
#include <fstream>
#include "../src/visitors.h"
#include "../src/clientqueue.h"
#include "../src/directory.h"
#include "../src/floor.h"
#include "../src/mux.h"
#include "../src/quality.h"
#include "../src/spyserver.h"
#include "../src/webui.h"

using oss::cfloat;

static std::vector<cfloat> noise(size_t n, double sigmaEach, unsigned seed)
{
    std::mt19937 g(seed);
    std::normal_distribution<float> d(0, float(sigmaEach));
    std::vector<cfloat> x(n);
    for (auto& s : x) s = {d(g), d(g)};
    return x;
}
static double db(double p) { return 10 * std::log10(p); }
static void fftInPlace(cfloat* x, size_t n)
{
    std::vector<std::complex<double>> w(x, x + n);
    oss::Fft(n).forward(w.data());
    for (size_t i = 0; i < n; i++) x[i] = cfloat(float(w[i].real()), float(w[i].imag()));
}

// ---------------------------------------------------------------- floor
TEST(floorOfPlainNoiseIsItsPower)
{
    const double sigma = 1e-3;                                 // of I and of Q: a sample's power is 2e-6
    oss::FloorEstimator f;
    const auto x = noise(4096 * 100, sigma, 1);
    for (size_t b = 0; b < 100; b++) f.add(&x[b * 4096], 4096);
    CHECK_MSG(std::abs(db(f.floorPower()) - db(2 * sigma * sigma)) < 0.7, "%.2f dB against %.2f", db(f.floorPower()), db(2 * sigma * sigma));
}

TEST(floorIsKnownRoughlyFromTheFirstBlock)
{
    oss::FloorEstimator f;
    CHECK(f.floorPower() == 0);
    const auto x = noise(4096, 1e-3, 2);
    f.add(x.data(), x.size());
    CHECK_MSG(std::abs(db(f.floorPower()) - db(2e-6)) < 3.5, "%.2f dB", db(f.floorPower()));
}

TEST(floorIgnoresStrongSignals)
{
    // ten carriers 60 dB over the noise, and a wide signal 20 dB up over a third of the band
    const size_t n = 4096, blocks = 100;
    const double sigma = 1e-3;
    std::mt19937 g(4);
    std::normal_distribution<float> d(0, float(sigma));
    oss::FloorEstimator f;
    std::vector<cfloat> x(n);
    for (size_t b = 0; b < blocks; b++) {
        for (size_t k = 0; k < n; k++) {                           // the block's spectrum: noise, ten times stronger in a third of it
            const double freq = k < n / 2 ? double(k) / n : double(k) / n - 1;
            x[k] = cfloat(d(g), d(g)) * (std::abs(freq - 0.25) < 1.0 / 6 ? 10.0f : 1.0f);
        }
        fftInPlace(x.data(), n);
        for (size_t i = 0; i < n; i++) {
            x[i] /= std::sqrt(float(n));
            for (int c = 0; c < 10; c++) x[i] += std::polar(1.0f, float(2 * M_PI * std::fmod((0.05 + 0.01 * c) * double(b * n + i), 1.0)));
        }
        f.add(x.data(), n);
    }
    CHECK_MSG(std::abs(db(f.floorPower()) - db(2 * sigma * sigma)) < 2.0, "%.2f dB against %.2f", db(f.floorPower()), db(2 * sigma * sigma));
}

TEST(floorFollowsANewLevelWithinTwoSeconds)
{
    oss::FloorEstimator f;
    const auto quiet = noise(4096 * 50, 1e-4, 5), loud = noise(4096 * 200, 1e-2, 6);
    for (size_t b = 0; b < 50; b++) f.add(&quiet[b * 4096], 4096);
    for (size_t b = 0; b < 200; b++) f.add(&loud[b * 4096], 4096);     // 200 blocks of 10 ms
    CHECK_MSG(std::abs(db(f.floorPower()) - db(2e-4)) < 1.0, "%.2f dB against %.2f", db(f.floorPower()), db(2e-4));
}

TEST(floorIsNotSetByTheFilterEdges)
{
    // The outer tenth of the band on each side is 40 dB down (a radio's own filter): the floor is still the band's.
    // Built a block at a time from a spectrum: full level out to 0.4 of the rate each way, a ten-thousandth beyond.
    const size_t n = 4096, blocks = 100;
    const double sigma = 1e-3;
    std::mt19937 g(7);
    std::normal_distribution<float> d(0, float(sigma));
    oss::FloorEstimator f;
    std::vector<cfloat> spectrum(n);
    for (size_t b = 0; b < blocks; b++) {
        for (size_t k = 0; k < n; k++) {
            const double freq = k < n / 2 ? double(k) / n : double(k) / n - 1;
            spectrum[k] = cfloat(d(g), d(g)) * (std::abs(freq) <= 0.4 ? 1.0f : 0.01f);
        }
        fftInPlace(spectrum.data(), n);                              // a spectrum of noise transforms to noise
        for (auto& v : spectrum) v /= std::sqrt(float(n));
        f.add(spectrum.data(), n);
    }
    CHECK_MSG(std::abs(db(f.floorPower()) - db(2 * sigma * sigma)) < 1.0, "%.2f dB against %.2f", db(f.floorPower()), db(2 * sigma * sigma));
}

// ---------------------------------------------------------------- quality and step
TEST(qualityParsesItsTwoForms)
{
    auto a = oss::parseQuality("floor:6"), b = oss::parseQuality("bits:16"), c = oss::parseQuality("floor:0");
    CHECK(a && a->kind == oss::Quality::Floor && a->value == 6);
    CHECK(b && b->kind == oss::Quality::Bits && b->value == 16);
    CHECK(c && c->value == 0);
    CHECK(oss::toString(*a) == "floor:6" && oss::toString(*b) == "bits:16");
    for (const char* bad : {"", "floor", "floor:", "bits:3", "bits:25", "floor:-10", "floor:41", "float", "bits:sixteen", "floor:6x"})
        CHECK_MSG(!oss::parseQuality(bad), "'%s'", bad);
}

TEST(stepForFloorQualityIsTheFloorSigmaOrAFractionOfIt)
{
    const double sigma = 1e-3, floorPower = 2 * sigma * sigma;
    oss::StepChooser whole(*oss::parseQuality("floor:0")), half(*oss::parseQuality("floor:6"));
    CHECK_MSG(std::abs(20 * std::log10(whole.next(floorPower) / sigma)) <= 0.26, "%g", whole.next(floorPower));
    CHECK_MSG(std::abs(20 * std::log10(half.next(floorPower) / sigma) + 6) <= 0.26, "%g", half.next(floorPower));
}

TEST(stepForBitsQualityIsFixed)
{
    oss::StepChooser s(*oss::parseQuality("bits:16")), t(*oss::parseQuality("bits:12"));
    CHECK(s.next(2e-6) == 1.0f / 32768 && s.next(1.0) == 1.0f / 32768 && s.next(0) == 1.0f / 32768);
    CHECK(t.next(2e-6) == 1.0f / 2048);
}

TEST(stepBeforeTheFloorIsKnownIsSixteenBit)
{
    oss::StepChooser s;
    CHECK(s.next(0) == 1.0f / 32768);
}

TEST(stepHoldsWhileTheFloorWobblesAndMovesWhenItMoves)
{
    oss::StepChooser s(*oss::parseQuality("floor:0"));
    const float first = s.next(2e-6);
    for (double wobble : {0.4, -0.4, 0.7, -0.7, 0.2})
        CHECK_MSG(s.next(2e-6 * std::pow(10, wobble / 10)) == first, "wobble %g dB", wobble);
    const float up = s.next(2e-6 * 2);                           // 3 dB
    CHECK_MSG(std::abs(20 * std::log10(up / first) - 3) <= 0.51, "moved by %g dB", 20 * std::log10(up / first));
}

TEST(stepStaysWithinSaneLimits)
{
    oss::StepChooser s(*oss::parseQuality("floor:0"));
    CHECK(s.next(1e-30) >= 1.0f / (1 << 23));                    // never finer than 24-bit
    oss::StepChooser t(*oss::parseQuality("floor:0"));
    CHECK(t.next(10.0) <= 1.0f / 16);                            // never coarser than a sixteenth of full scale
}

// ---------------------------------------------------------------- blocker
struct Got { std::vector<oss::RawBlock> blocks; oss::Blocker::Sink sink() { return [this](oss::RawBlock&& b) { blocks.push_back(std::move(b)); }; } };
static std::vector<cfloat> ramp(size_t n, size_t from) { std::vector<cfloat> x(n); for (size_t i = 0; i < n; i++) x[i] = {float(from + i), 0}; return x; }

TEST(blockSizeIsThePowerOfTwoThatLastsTenMilliseconds)
{
    CHECK(oss::blockSamplesFor(192000) == 2048 && oss::blockSamplesFor(768000) == 8192 && oss::blockSamplesFor(1475000) == 16384);
    CHECK(oss::blockSamplesFor(256000) == 4096 && oss::blockSamplesFor(1024000) == 16384);
}

TEST(blockerCutsTheStreamIntoWholeBlocksInOrder)
{
    Got g;
    oss::Blocker b(100000, 1024, 3, g.sink());
    size_t fed = 0;
    for (int i = 0; i < 10; i++) { auto x = ramp(300, fed); b.add(x.data(), x.size(), 0, 1'000'000'000 + int64_t(fed + 300) * 10000); fed += 300; }
    CHECK(g.blocks.size() == 2);
    if (g.blocks.size() != 2) return;
    CHECK(g.blocks[0].index == 0 && g.blocks[1].index == 1024 && g.blocks[0].samples.size() == 1024);
    CHECK(g.blocks[1].samples[0].real() == 1024 && g.blocks[1].samples[1023].real() == 2047);
    CHECK(g.blocks[0].epoch == 3 && g.blocks[0].flags == oss::IqGap && g.blocks[1].flags == 0);   // only the first follows nothing
    CHECK(b.samplesSeen() == 3000);
}

TEST(blockerTimesEachBlockFromItsIndexAndTheEarliestArrival)
{
    // 100 kS/s: a sample every 10 000 ns. Batches arrive late by varying amounts, one of them not late at all.
    Got g;
    oss::Blocker b(100000, 1000, 0, g.sink());
    const int64_t t0 = 5'000'000'000;
    const int64_t late[] = {7'000'000, 3'000'000, 0, 9'000'000, 4'000'000, 6'000'000};
    for (int i = 0; i < 6; i++) { auto x = ramp(1000, size_t(i) * 1000); b.add(x.data(), 1000, 0, t0 + int64_t(i + 1) * 10'000'000 + late[i]); }
    CHECK(g.blocks.size() == 6);
    if (g.blocks.size() != 6) return;
    // from the batch that was on time onwards, a block's time is t0 + index / rate to within the drift allowance
    for (int i = 2; i < 6; i++)
        CHECK_MSG(std::llabs(g.blocks[size_t(i)].timeNs - (t0 + int64_t(i) * 10'000'000)) < 20'000, "block %d off by %lld ns", i, (long long)(g.blocks[size_t(i)].timeNs - (t0 + int64_t(i) * 10'000'000)));
    for (int i = 1; i < 6; i++) CHECK(g.blocks[size_t(i)].timeNs > g.blocks[size_t(i) - 1].timeNs);
}

TEST(blockerCountsSamplesTheRadioLost)
{
    Got g;
    oss::Blocker b(100000, 1000, 0, g.sink());
    auto x = ramp(600, 0);
    b.add(x.data(), 600, 0, 1'000'000'000);
    b.add(x.data(), 600, 250, 1'010'000'000);                    // 250 lost before these 600
    b.add(x.data(), 600, 0, 1'020'000'000);
    CHECK(g.blocks.size() == 2);
    if (g.blocks.size() != 2) return;
    CHECK(g.blocks[0].index == 0 && g.blocks[0].samples.size() == 600);              // what there was, sent short
    CHECK(g.blocks[1].index == 850 && g.blocks[1].samples.size() == 1000);
    CHECK(g.blocks[1].lostBefore == 250 && g.blocks[1].flags == (oss::IqGap | oss::IqDeviceOverrun));
    CHECK(b.samplesSeen() == 600 + 250 + 1200);
}

TEST(blockerStartsANewEpochAfterDiscardingTheSettlingSamples)
{
    Got g;
    oss::Blocker b(100000, 1000, 1, g.sink());
    auto x = ramp(700, 0);
    b.add(x.data(), 700, 0, 1'000'000'000);
    b.newEpoch(2, 500);
    auto y = ramp(1800, 700);
    b.add(y.data(), 1800, 0, 1'018'000'000);
    CHECK(g.blocks.size() == 2);
    if (g.blocks.size() != 2) return;
    CHECK(g.blocks[0].epoch == 1 && g.blocks[0].samples.size() == 700);              // the old epoch's part block
    CHECK(g.blocks[1].epoch == 2 && g.blocks[1].index == 1200 && g.blocks[1].flags == oss::IqGap && g.blocks[1].lostBefore == 0);
    CHECK(g.blocks[1].samples[0].real() == 1200);                                    // 500 after the 700 were thrown away
}

// A retune can cost the radio samples it does not count (an Airspy HF+ changing band loses a few milliseconds). The
// samples after it then arrive later than the count says, so the new epoch's blocks are timed from its own arrivals.
TEST(blockerTimesANewEpochFromItsOwnArrivals)
{
    Got g;
    oss::Blocker b(100000, 1000, 1, g.sink());
    const int64_t t0 = 5'000'000'000, lost = 3'000'000;          // 3 ms of samples went missing, uncounted
    size_t fed = 0;
    auto feed = [&](int64_t late) { auto x = ramp(1000, fed); fed += 1000; b.add(x.data(), 1000, 0, t0 + int64_t(fed) * 10'000 + late); };
    for (int i = 0; i < 5; i++) feed(0);
    b.newEpoch(2, 1500);
    feed(0);                                                     // still from before the retune: thrown away, and no clock
    for (int i = 0; i < 6; i++) feed(lost);
    CHECK(g.blocks.size() == 10);
    if (g.blocks.size() != 10) return;
    for (size_t i = 5; i < 10; i++) {
        const auto& k = g.blocks[i];
        const long long off = (long long)(k.timeNs - (t0 + int64_t(k.index) * 10'000 + lost));
        CHECK_MSG(k.epoch == 2 && std::llabs(off) < 20'000, "block %zu (epoch %u) is %lld ns from its own arrivals' time", i, k.epoch, off);
    }
    CHECK(g.blocks[5].index == 6500);
}

// With no samples to throw away the new epoch's clock starts with its first batch.
TEST(blockerTimesANewEpochFromItsFirstBatchWhenNothingIsDiscarded)
{
    Got g;
    oss::Blocker b(100000, 1000, 1, g.sink());
    const int64_t t0 = 5'000'000'000;
    size_t fed = 0;
    auto feed = [&](int64_t late) { auto x = ramp(1000, fed); fed += 1000; b.add(x.data(), 1000, 0, t0 + int64_t(fed) * 10'000 + late); };
    for (int i = 0; i < 3; i++) feed(0);
    b.newEpoch(2, 0);
    for (int i = 0; i < 3; i++) feed(2'000'000);
    CHECK(g.blocks.size() == 6);
    if (g.blocks.size() != 6) return;
    CHECK_MSG(std::llabs(g.blocks[5].timeNs - (t0 + 5000 * 10'000 + 2'000'000)) < 20'000, "off by %lld ns", (long long)(g.blocks[5].timeNs - (t0 + 5000 * 10'000 + 2'000'000)));
}

// ---------------------------------------------------------------- client queue
static oss::Item iq(uint64_t index, uint32_t count, size_t bytes = 100)
{
    oss::Item it; it.bytes = std::make_shared<std::vector<uint8_t>>(bytes, uint8_t(index)); it.iq = true; it.index = index; it.count = count; it.epoch = 9; return it;
}
static oss::Item text(const char* s) { oss::Item it; it.bytes = std::make_shared<std::vector<uint8_t>>(oss::textMessage(oss::Msg::State, {{"k", s}})); return it; }
static std::vector<std::vector<uint8_t>> drain(oss::ClientQueue& q)
{
    std::vector<std::vector<uint8_t>> out;
    while (!q.empty()) { auto [p, n] = q.front(); out.emplace_back(p, p + n); q.consumed(n); }
    return out;
}

TEST(queueSendsEverythingInOrderWhileThereIsRoom)
{
    oss::ClientQueue q(10000);
    q.push(text("a")); q.push(iq(0, 1000)); q.push(iq(1000, 1000)); q.push(text("b"));
    CHECK(q.waitingSamples() == 2000);
    auto out = drain(q);
    CHECK(out.size() == 4 && out[1][0] == 0 && out[2][0] == uint8_t(1000));
    CHECK(q.waitingSamples() == 0 && q.waitingBytes() == 0 && q.droppedSamples() == 0);
}

TEST(queueSendsAMessageInPieces)
{
    oss::ClientQueue q(10000);
    q.push(iq(0, 1000, 100));
    auto [p, n] = q.front();
    CHECK(n == 100);
    q.consumed(30);
    auto [p2, n2] = q.front();
    CHECK(n2 == 70 && p2 == p + 30 && q.waitingBytes() == 70 && q.waitingSamples() == 1000);
    q.consumed(70);
    CHECK(q.empty() && q.waitingSamples() == 0);
}

TEST(queueLeavesOutAllWaitingIqWhenTooMuchIsWaitingAndSaysExactlyWhat)
{
    oss::ClientQueue q(3000);
    q.push(text("first"));
    q.push(iq(5000, 1000)); q.push(iq(6000, 1000)); q.push(iq(7000, 1000));
    q.push(text("kept"));
    q.push(iq(8000, 1000));                                       // 4000 would be waiting: too much
    CHECK(q.dropEvents() == 1 && q.droppedSamples() == 3000 && q.waitingSamples() == 1000);
    auto out = drain(q);
    CHECK(out.size() == 4);                                       // first, kept, the notice, the new block
    if (out.size() != 4) return;
    oss::MsgHeader h{};
    CHECK(oss::readMsgHeader(out[2].data(), out[2].size(), h) == oss::Parse::Ok && h.type == oss::Msg::Dropped);
    oss::DropNotice d;
    CHECK(oss::readDropNotice(out[2].data() + oss::MsgHeaderSize, h.length, d));
    CHECK(d.firstIndex == 5000 && d.count == 3000 && d.epoch == 9 && d.cause == oss::DropQueue);
    CHECK(out[3][0] == uint8_t(8000));
}

TEST(queueNeverCutsAMessageThatIsPartlySent)
{
    oss::ClientQueue q(2000);
    q.push(iq(0, 1000)); q.push(iq(1000, 1000));
    q.consumed(10);                                               // the first block is on its way
    q.push(iq(2000, 1000));
    CHECK(q.droppedSamples() == 1000);                            // only the second could be left out
    auto out = drain(q);
    CHECK(out.size() == 3 && out[0].size() == 90);                // the rest of the first, the notice, the new block
    oss::DropNotice d;
    CHECK(out.size() == 3 && oss::readDropNotice(out[1].data() + oss::MsgHeaderSize, oss::DropNoticeSize, d) && d.firstIndex == 1000 && d.count == 1000);
}

// ---------------------------------------------------------------- protocol multiplexer
TEST(muxClassifiesOssSpyServerHttpAndRejectsUnknown)
{
    // Fewer than 4 bytes always Pending (never classifies on 1 byte so OPTIONS doesn't collide with OS)
    const uint8_t partial[] = {'O', 'P', 'T'};
    CHECK(oss::classifyPrefix(partial, 1) == oss::WireProtocol::Pending);
    CHECK(oss::classifyPrefix(partial, 3) == oss::WireProtocol::Pending);

    // HTTP OPTIONS vs OSS Set/Hello
    const uint8_t opt[] = "OPTIONS / HTTP/1.1\r\n\r\n";
    CHECK(oss::classifyPrefix(opt, 4) == oss::WireProtocol::Http);
    const uint8_t get[] = "GET / HTTP/1.1\r\n\r\n";
    CHECK(oss::classifyPrefix(get, 4) == oss::WireProtocol::Http);

    // OSS Set and Hello
    const auto ossSet = oss::textMessage(oss::Msg::Set, {{"name", "x"}});
    CHECK(oss::classifyPrefix(ossSet.data(), 4) == oss::WireProtocol::Pending); // needs length
    CHECK(oss::classifyPrefix(ossSet.data(), ossSet.size()) == oss::WireProtocol::Oss);
    const auto ossHello = oss::textMessage(oss::Msg::Hello, {{"proto_max", "2"}});
    CHECK(oss::classifyPrefix(ossHello.data(), ossHello.size()) == oss::WireProtocol::Oss);

    // SpyServer CmdHello (cmd=0, bodyLen=8, protoVer=(2<<24)|1700)
    const uint8_t spyHello[16] = {
        0, 0, 0, 0,          // CmdHello
        8, 0, 0, 0,          // bodyLen = 8
        0xa4, 0x06, 0x00, 0x02, // (2<<24) | 1700
        'S', 'D', 'R', '#'
    };
    CHECK(oss::classifyPrefix(spyHello, 4) == oss::WireProtocol::Pending);
    CHECK(oss::classifyPrefix(spyHello, 11) == oss::WireProtocol::Pending);
    CHECK(oss::classifyPrefix(spyHello, 12) == oss::WireProtocol::SpyServer);

    // SpyServer with wrong major version -> Invalid
    uint8_t badSpy[12] = {0, 0, 0, 0, 8, 0, 0, 0, 0xa4, 0x06, 0x00, 0x01};
    CHECK(oss::classifyPrefix(badSpy, 12) == oss::WireProtocol::Invalid);

    // TLS ClientHello -> Invalid
    const uint8_t tls[8] = {0x16, 0x03, 0x01, 0x00, 0x20, 0x01, 0x00, 0x00};
    CHECK(oss::classifyPrefix(tls, 8) == oss::WireProtocol::Invalid);
}

// ---------------------------------------------------------------- clean-room SpyServer layer
TEST(spyServerEncodesDeviceInfoSyncIqAndFft)
{
    oss::spy::DeviceInfoMsg di;
    const auto diBuf = oss::spy::encodeDeviceInfo(di, 0);
    CHECK(diBuf.size() == oss::spy::MessageHeaderSize + oss::spy::DeviceInfoBodySize);

    oss::spy::ClientSyncMsg cs;
    cs.canControl = 1;
    cs.deviceCentre = 7'200'000;
    const auto csBuf = oss::spy::encodeClientSync(cs, 1);
    CHECK(csBuf.size() == oss::spy::MessageHeaderSize + oss::spy::ClientSyncBodySize);

    // Test all four IQ formats + decimation
    std::vector<cfloat> iq(1024);
    for (size_t i = 0; i < iq.size(); i++) iq[i] = std::polar(0.5f, float(2.0 * M_PI * 0.1 * double(i)));

    for (auto [fmt, bps] : {std::pair<uint32_t, size_t>{oss::spy::FormatUint8, 2},
                            {oss::spy::FormatInt16, 4},
                            {oss::spy::FormatInt24, 6},
                            {oss::spy::FormatFloat32, 8}}) {
        oss::spy::SessionState st;
        st.iqFormat = fmt;
        st.iqFrequency = 7'200'000;
        const auto frame = oss::spy::encodeIqFrame(st, iq.data(), iq.size(), 7'200'000, 768000);
        CHECK(frame.size() == oss::spy::MessageHeaderSize + iq.size() * bps);
    }

    // Decimation by 4 -> 256 samples
    oss::spy::SessionState decSt;
    decSt.iqFormat = oss::spy::FormatInt16;
    decSt.iqDecimation = 2;
    decSt.iqFrequency = 7'200'000;
    const auto decFrame = oss::spy::encodeIqFrame(decSt, iq.data(), iq.size(), 7'200'000, 768000);
    CHECK(decFrame.size() == oss::spy::MessageHeaderSize + 256 * 4);

    // FFT frame -> 512 pixels
    oss::spy::SessionState fftSt;
    fftSt.fftDisplayPixels = 512;
    fftSt.fftDbOffset = 0;
    fftSt.fftDbRange = 120;
    const auto fftFrame = oss::spy::encodeFftFrame(fftSt, iq.data(), iq.size());
    CHECK(fftFrame.size() == oss::spy::MessageHeaderSize + 512);
}

TEST(spyServerCalibrationIqOrderGainDbFftAndNcoSignAreExact)
{
    // Known signal: single +50 kHz carrier at exact -20 dBFS (amp = 0.1) at 768 kS/s
    constexpr double Rate = 768000.0;
    constexpr double Fc = 7'200'000.0;
    constexpr double Offset = +50'000.0;
    constexpr size_t N = 4096;
    std::vector<cfloat> x(N);
    for (size_t i = 0; i < N; i++) {
        x[i] = std::polar(0.1f, float(2.0 * M_PI * Offset * double(i) / Rate));
    }

    auto readU32 = [](const uint8_t* p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    };
    auto toneAmp = [](const std::vector<std::complex<double>>& s, double hz, double fs) {
        std::complex<double> acc = 0;
        for (size_t i = 0; i < s.size(); i++) {
            acc += s[i] * std::polar(1.0, -2.0 * M_PI * hz * double(i) / fs);
        }
        return std::abs(acc) / double(s.size());
    };

    // 1. Verify all 4 IQ formats preserve +50 kHz (not -50 kHz!) at -20 dBFS using hi16 gainDb
    for (uint32_t fmt : {uint32_t(oss::spy::FormatUint8), uint32_t(oss::spy::FormatInt16),
                         uint32_t(oss::spy::FormatInt24), uint32_t(oss::spy::FormatFloat32)}) {
        oss::spy::SessionState st;
        st.streamingMode = oss::spy::ModeIqOnly;
        st.iqFormat = fmt;
        st.iqFrequency = uint32_t(Fc);
        st.iqDecimation = 0;
        st.iqDigitalGainDb = -1; // auto digital gain
        // Run twice so autoGainDb settles
        std::vector<uint8_t> frame;
        for (int k = 0; k < 10; k++) frame = oss::spy::encodeIqFrame(st, x.data(), x.size(), Fc, uint32_t(Rate));
        const uint32_t packed = readU32(frame.data() + 4);
        const uint32_t gainDb = packed >> 16;
        const double invGain = std::pow(10.0, -double(gainDb) / 20.0);
        const uint8_t* body = frame.data() + oss::spy::MessageHeaderSize;
        std::vector<std::complex<double>> dec(N);
        if (fmt == oss::spy::FormatUint8) {
            for (size_t i = 0; i < N; i++) dec[i] = {(double(body[2*i]) - 128.0) / 127.0 * invGain, (double(body[2*i+1]) - 128.0) / 127.0 * invGain};
        } else if (fmt == oss::spy::FormatInt16) {
            for (size_t i = 0; i < N; i++) {
                int16_t r = int16_t(uint16_t(body[4*i]) | (uint16_t(body[4*i+1]) << 8));
                int16_t im = int16_t(uint16_t(body[4*i+2]) | (uint16_t(body[4*i+3]) << 8));
                dec[i] = {double(r) / 32767.0 * invGain, double(im) / 32767.0 * invGain};
            }
        } else if (fmt == oss::spy::FormatInt24) {
            for (size_t i = 0; i < N; i++) {
                auto s24 = [](const uint8_t* q) {
                    int32_t v = int32_t(q[0]) | (int32_t(q[1]) << 8) | (int32_t(q[2]) << 16);
                    if (v & 0x800000) v |= ~0xFFFFFF;
                    return v;
                };
                dec[i] = {double(s24(body + 6*i)) / 8388607.0 * invGain, double(s24(body + 6*i + 3)) / 8388607.0 * invGain};
            }
        } else {
            for (size_t i = 0; i < N; i++) {
                float r = 0, im = 0;
                std::memcpy(&r, body + 8*i, 4); std::memcpy(&im, body + 8*i + 4, 4);
                dec[i] = {double(r), double(im)};
            }
        }
        const double posAmp = toneAmp(dec, +Offset, Rate);
        const double negAmp = toneAmp(dec, -Offset, Rate);
        CHECK_MSG(std::abs(20.0 * std::log10(posAmp / 0.1)) < 0.25, "fmt=%u posAmp=%.5f gainDb=%u", fmt, posAmp, gainDb);
        CHECK_MSG(negAmp < 0.002, "fmt=%u mirror image=%.5f", fmt, negAmp);
    }

    // 2. Verify FFT bin position (+50 kHz) and dBFS mapping (-20 dBFS over [-140, 0] -> ~219)
    oss::spy::SessionState fst;
    fst.fftDisplayPixels = 1024;
    fst.fftDbOffset = 0;
    fst.fftDbRange = 140;
    const auto fftFrame = oss::spy::encodeFftFrame(fst, x.data(), x.size(), 4096);
    const uint8_t* px = fftFrame.data() + oss::spy::MessageHeaderSize;
    size_t peakBin = 0;
    for (size_t i = 1; i < 1024; i++) if (px[i] > px[peakBin]) peakBin = i;
    const size_t expectedBin = size_t(std::lround((0.5 + Offset / Rate) * 1024.0));
    CHECK_MSG(std::abs(long(peakBin) - long(expectedBin)) <= 1, "peakBin=%zu expected=%zu", peakBin, expectedBin);
    CHECK_MSG(std::abs(int(px[peakBin]) - 219) <= 3, "peakVal=%u expected~219", unsigned(px[peakBin]));

    // 3. Verify subband NCO sign: tuning to Fc + 50 kHz with /16 decimation places carrier at DC (0 Hz)
    oss::spy::SessionState nco;
    nco.streamingMode = oss::spy::ModeFftIq;
    nco.iqFormat = oss::spy::FormatFloat32;
    nco.iqFrequency = uint32_t(Fc + Offset);
    nco.iqDecimation = 4; // /16 -> 48 kS/s
    const auto subFrame = oss::spy::encodeIqFrame(nco, x.data(), x.size(), Fc, uint32_t(Rate));
    const size_t subN = (subFrame.size() - oss::spy::MessageHeaderSize) / 8;
    std::vector<std::complex<double>> subDec(subN);
    for (size_t i = 0; i < subN; i++) {
        float r = 0, im = 0;
        std::memcpy(&r, subFrame.data() + oss::spy::MessageHeaderSize + 8*i, 4);
        std::memcpy(&im, subFrame.data() + oss::spy::MessageHeaderSize + 8*i + 4, 4);
        subDec[i] = {double(r), double(im)};
    }
    const double dcAmp = toneAmp(subDec, 0.0, Rate / 16.0);
    CHECK_MSG(std::abs(20.0 * std::log10(dcAmp / 0.1)) < 0.25, "subband DC amp=%.5f", dcAmp);
}

// ---------------------------------------------------------------- Web UI HTTP / JSON helpers
TEST(webHttpAndJsonParsingWork)
{
    const std::string body = "{\"centre_hz\":7150000,\"agc\":false,\"lna\":1}";
    const std::string raw =
        "POST /api/settings HTTP/1.1\r\n"
        "Host: localhost:5555\r\n"
        "Authorization: Bearer secret123\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        "\r\n" + body;
    oss::web::HttpRequest req;
    size_t consumed = 0;
    CHECK(oss::web::parseHttpRequest(reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), req, consumed) == oss::web::HttpParse::Ok);
    CHECK(req.method == "POST" && req.path == "/api/settings" && consumed == raw.size());
    CHECK(oss::web::extractAuthToken(req) == "secret123");

    std::map<std::string, std::string> kv;
    CHECK(oss::web::parseFlatJsonObject(req.body, kv));
    CHECK(kv["centre_hz"] == "7150000" && kv["agc"] == "false" && kv["lna"] == "1");
}

// ---------------------------------------------------------------- the directory listing
TEST(directoryRequestIsWhatSpyServerSends)
{
    // As captured from spyserver 2.0.1922 with a listener on, but for CurrentClients: addresses are not passed on.
    oss::directory::Settings s;
    s.antenna = "Test Antenna"; s.location = "48.858332, 2.294560";
    oss::directory::Server v;
    v.operatingSystem = "Linux 6.18.60+rpt-rpi-v8 aarch64"; v.deviceSerial = "30303031";
    v.maxClients = 2; v.clients = 1; v.fullControl = true;
    v.centreHz = 100000000; v.maxHz = 1700000000; v.bandwidth = 1270000; v.rate = 1475000;
    const std::string body =
        "ServerVersion=2.0.1922\r\nOperatingSystem=Linux 6.18.60+rpt-rpi-v8 aarch64\r\nMaxClients=2\r\nCurrentClientCount=1\r\n"
        "CurrentClients=\r\nMaxSessionDuration=0\r\nStreamingPort=5555\r\nOwnerName=\r\nOwnerEmail=\r\nAntennaType=Test Antenna\r\n"
        "AntennaLocation=48.858332, 2.294560\r\nGeneralDescription=\r\nDeviceType=AirspyHF+\r\nDeviceSerial=30303031\r\n"
        "DeviceResolution=16\r\nFullControlAllowed=Yes\r\nCurrentCenterFrequency=100000000\r\nMinimumFrequency=0\r\n"
        "MaximumFrequency=1700000000\r\nMaximumDisplayedBandwidth=1270000\r\nDisplayFPS=15\r\nMaximumStreamedBandwidth=1270000\r\n"
        "MaximumIQSampleRate=1475000\r\n";
    CHECK(oss::directory::request(s, v, "directory.api.airspy.com", 8080) ==
          "POST /register HTTP/1.1\r\nHost: directory.api.airspy.com:8080\r\nUser-Agent: SpyServer/2.0\r\n"
          "Content-Type: application/x-sdr-server-status\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
}

TEST(directoryTextCannotStartANewField)
{
    using oss::directory::cleanText;
    CHECK(cleanText("  Loop\r\nOwnerEmail=x\t ") == "Loop  OwnerEmail=x");
    CHECK(cleanText(" \n ").empty());
    CHECK(cleanText(std::string(300, 'a')).size() == 200);
    CHECK(cleanText(std::string(199, 'a') + "\xC3\xA9") == std::string(199, 'a'));       // a character is not cut in two
    using oss::directory::validLocation;
    CHECK(validLocation("") && validLocation("48.858332, 2.294560") && validLocation("-33.9,151.2"));
    CHECK(!validLocation("91, 0") && !validLocation("0, 181") && !validLocation("Paris") && !validLocation("48.8") && !validLocation("1, 2, 3") && !validLocation("nan, 1"));
    CHECK(oss::directory::replyStatus("HTTP/1.1 200 OK\r\n") == 200 && oss::directory::replyStatus("hello") == 0);
}

TEST(homeIsThePrivateNetworkWithoutItsRouter)
{
    using oss::directory::isHomeAddress;
    for (const char* ip : {"127.0.0.1", "10.1.2.3", "172.16.0.1", "172.31.255.1", "192.168.1.20", "169.254.3.4"}) CHECK_MSG(isHomeAddress(ip, {}), "%s", ip);
    for (const char* ip : {"8.8.8.8", "172.32.0.1", "192.169.1.1", "100.64.0.1", "100.100.1.1", "", "192.168.1", "192.168.1.300"}) CHECK_MSG(!isHomeAddress(ip, {}), "%s", ip);
    CHECK(!isHomeAddress("192.168.1.1", {"192.168.1.1"}));
    CHECK(oss::directory::defaultGateway("Iface\tDestination\tGateway \tFlags\nwlan0\t0001A8C0\t00000000\t0001\nwlan0\t00000000\t0101A8C0\t0003\n") == "192.168.1.1");
    CHECK(oss::directory::defaultGateway("Iface\tDestination\tGateway\n").empty());
}

// ---------------------------------------------------------------- the daily budget
TEST(theBudgetCountsWideStreamsOnlyAndStartsAnewEachDay)
{
    oss::DayBudget b;
    CHECK(b.daily == 3600ull * 768000 && !b.wide(48000) && b.wide(96000));
    CHECK(b.freeStage(768000) == 4 && b.freeStage(48000) == 0 && b.freeStage(1536000) == 5);
    b.freeRate = 0;
    CHECK(b.freeStage(768000) == 9);                                    // nothing is free: the narrowest there is
    b.freeRate = 48000;
    b.daily = 1000;
    b.setDay("2026-12-22");
    b.add("203.0.113.7", 5000, false, 10);
    CHECK(!b.spent("203.0.113.7") && b.of("203.0.113.7").samples == 5000);
    b.add("203.0.113.7", 999, true, 11);
    CHECK(!b.spent("203.0.113.7"));
    b.add("203.0.113.7", 1, true, 12);
    b.seen("203.0.113.7", "SDR sharp\n1 2 3", true, 13);
    CHECK(b.spent("203.0.113.7") && !b.spent("203.0.113.8"));

    oss::DayBudget again;
    again.daily = 1000;
    again.load(b.save());
    CHECK(again.spent("203.0.113.7") && again.of("203.0.113.7").samples == 6000 && again.of("203.0.113.7").name == "SDR sharp 1 2 3" && again.of("203.0.113.7").outside);
    CHECK(!again.setDay("2026-12-22") && again.spent("203.0.113.7"));
    again.giveBack("203.0.113.7");
    CHECK(!again.spent("203.0.113.7") && again.of("203.0.113.7").samples == 6000);
    b.daily = 0;
    CHECK(!b.spent("203.0.113.7"));                                     // no limit
    b.daily = 1000;
    CHECK(b.setDay("2026-12-23") && !b.spent("203.0.113.7") && b.today().empty());
    b.load("");
    b.load("2026-12-23\nnonsense\n1.2.3.4 1 x 3 1 name\n");
    CHECK(b.today().empty());
}

// ---------------------------------------------------------------- what was listened to
TEST(listeningIsSummedByHourAndKeptFor90Days)
{
    oss::Listening l;
    const oss::Listening::What ham{20, 7200, 48000, true}, home{20, 7200, 48000, false}, fm{3, 101100, 768000, false};
    l.add(1000, ham, 60);
    l.add(1006, ham, 30);
    l.add(1006, home, 5);
    l.add(1007, fm, 40);
    const auto week = l.sums(1007, 7);                                  // days 1001 to 1007
    CHECK(week.size() == 3 && week[0].what == fm && week[0].seconds == 40 && week[1].what == ham && week[1].seconds == 30);
    CHECK(l.sums(1007, 30)[0].seconds == 90 && l.sums(1007, 30, {}, 1).size() == 1);
    // Days 1000 and 1006 differ in what hour it was in UTC, as when the clocks change in between.
    const auto shifted = l.sums(1007, 30, [](int64_t day, int hour) { return (hour + (day < 1003 ? 4 : 5)) % 24; });
    CHECK(shifted.size() == 4 && shifted[0].what == ham && shifted[0].seconds == 60 && shifted[0].utcHour == 0);
    CHECK(shifted[2].what == ham && shifted[2].seconds == 30 && shifted[2].utcHour == 1 && shifted[1].utcHour == 8);
    oss::Listening again;
    again.load(l.save());
    CHECK(again.save() == l.save() && again.firstDay() == 1000);
    again.prune(1089);
    CHECK(again.firstDay() == 1000);
    again.prune(1090);
    CHECK(again.firstDay() == 1006);
    for (uint32_t i = 0; i < 3000; i++) again.add(1007, {1, 1000 + i, 48000, true}, 1);
    CHECK(again.sums(1007, 1).size() == oss::Listening::MaxPerDay && again.sums(1007, 1)[0].what == fm);
    again.load("nonsense\n5 24 7200 48000 1 60\n5 1 7200 48000 1 -4\n5 1 7200 48000 1\n-1 1 7200 48000 1 60\n5 1 7200 48000 7 60\n");
    CHECK(again.firstDay() == -1 && again.sums(5, 90).empty());
}

TEST(onlyAFrequencyStayedOnCounts)
{
    oss::Dwell d;
    for (int i = 0; i < 9; i++) CHECK(d.tick(7200, 48000, 1) == 0);
    CHECK(d.tick(7200, 48000, 1) == 10 && d.tick(7200, 48000, 1) == 1);
    CHECK(d.tick(7201, 48000, 1) == 0 && d.tick(7201, 24000, 9) == 0 && d.tick(7201, 24000, 2) == 11);
    d.stop();
    CHECK(d.tick(7201, 24000, 9) == 0);
}

// ---------------------------------------------------------------- who connected, and from where
TEST(visitorsAreKeptFor24Hours)
{
    using K = oss::Visitors::Kind;
    const int64_t t = 1'800'000'000, h = 3600;                           // t is on the hour
    oss::Visitors v;
    v.connected("203.0.113.7", t);
    v.became("203.0.113.7", K::Client, "SDR sharp\n1 2 3");
    v.connected("203.0.113.7", t + 10);
    v.became("203.0.113.7", K::Unknown);                                // it stays the client it was
    v.connected("203.0.113.7", t + 20 * h);
    v.connected("203.0.113.8", t + 1);
    v.became("203.0.113.9", K::Client);                                 // never connected
    CHECK(v.all().size() == 2 && v.all().at("203.0.113.8").kind == K::Silent);

    oss::Visitors again;
    again.load(v.save());
    CHECK(again.save() == v.save() && again.all().size() == 2);
    const auto& a = again.all().at("203.0.113.7");
    CHECK(a.kind == K::Client && a.name == "SDR sharp 1 2 3" && a.count() == 3 && a.first() == t && a.last() == t + 20 * h);
    const auto today = oss::Visitors::since(a, t + 12 * h);                // since midnight: only the later visit
    CHECK(today.count() == 1 && today.first() == t + 20 * h && today.kind == K::Client && today.name == a.name);
    CHECK(oss::Visitors::since(a, t + 21 * h).hours.empty());
    again.prune(t + 24 * h);
    CHECK(again.all().size() == 2);
    again.prune(t + 24 * h + 11);                                       // the first hour is out of the window
    CHECK(again.all().size() == 1 && again.all().at("203.0.113.7").count() == 1);
    again.prune(t + 44 * h);
    CHECK(again.all().empty());

    for (int i = 0; i < 40; i++) v.connected("203.0.113.7", t + i * h);
    CHECK(v.all().at("203.0.113.7").hours.size() == 25);
    for (int i = 0; i < 3000; i++) v.connected("10.1." + std::to_string(i / 250) + "." + std::to_string(i % 250), t + 50 * h);
    CHECK(v.all().size() == oss::Visitors::MaxAddresses && v.all().count("203.0.113.7"));     // scanners do not push a client out
    again.load("");
    again.load("nonsense\n1.2.3.4 9 1 1 1 1 x\n1.2.3.4 1 3 1 1 1 x\n1.2.3.4 1 0 x\n1.2.3.4 1 99999999999999999999 1\n");
    CHECK(again.all().empty());
}

namespace {
const uint8_t* bytesOf(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }
}

TEST(anAddressIsFoundInACityDatabase)
{
    for (const int version : {4, 6}) for (const int bits : {24, 28, 32}) {
        const std::string f = cityFile(bits, version);
        oss::GeoDb db;
        CHECK_MSG(db.openMemory(bytesOf(f), f.size()), "%d bits, IPv%d", bits, version);
        const auto p = db.find("203.0.113.7");
        CHECK_MSG(p && p->latitude == -33.5 && p->longitude == 151.25 && p->city == "Testville" && p->region == "Teststate" && p->country == "Testland", "%d bits, IPv%d", bits, version);
        for (const char* none : {"202.0.113.7", "8.8.8.8", "", "203.0.113", "203.0.113.999", "203.0.113.7x", "::1", "2001:db8::7", "::cb00:71zz"}) CHECK_MSG(!db.find(none), "'%s'", none);
        const auto six = db.find("::cb00:7107");                       // ::203.0.113.7, in the part of an IPv6 file that holds IPv4
        CHECK_MSG(version == 6 ? six && six->city == "Testville" : !six, "IPv%d", version);
    }
    oss::GeoDb none;
    CHECK(!none.isOpen() && !none.find("203.0.113.7") && !none.open("/nonexistent") && !none.open("/tmp"));
}

TEST(aPointOfTheTrafficGraphNeverChanges)
{
    oss::TrafficHistory h;
    h.start(1002.3);
    uint64_t sent = 0;
    std::map<int64_t, double> seen;                                      // by interval of the clock
    double now = 1002.3, all = 0, from = now;
    for (int i = 1; i < 1500; i++) {
        now += 1 + 0.013 * (i % 7);                                      // the server's second is never exact
        sent += uint64_t(100000 + (i * 7919) % 900000);
        const size_t before = h.mbps().size();
        const double last = before ? h.mbps().back() : 0;
        h.tick(now, sent);
        const int64_t newest = int64_t(std::floor(now / 5));
        for (size_t k = 0; k < h.mbps().size(); k++) {
            const int64_t at = newest - int64_t(h.mbps().size() - 1 - k);
            const auto [it, isNew] = seen.emplace(at, h.mbps()[k]);
            CHECK(it->second == h.mbps()[k]);
            CHECK(!isNew || k + 1 == h.mbps().size());                   // and only the newest is ever added
        }
        if (h.mbps().size() != before || (before && h.mbps().back() != last)) { all += h.mbps().back() * (now - from); from = now; CHECK(std::abs(all - 8e-6 * double(sent)) < 1e-6 * all); }
    }
    CHECK(h.mbps().size() == oss::TrafficHistory::Points);
    // Someone who has just connected gets no point for the first moment, and a stall fills its intervals.
    oss::TrafficHistory s;
    s.start(9.8);
    s.tick(10.1, 50);
    CHECK(s.mbps().empty());
    s.tick(15.8, 750000);
    CHECK(s.mbps().size() == 1 && std::abs(s.mbps()[0] - 1.0) < 1e-9);
    s.tick(31, 750000);
    CHECK(s.mbps().size() == 4 && s.mbps()[3] == 0);
}

TEST(aDamagedCityDatabaseDoesNoHarm)
{
    std::mt19937 g(5);
    for (int i = 0; i < 20000; i++) {
        std::string f = cityFile(i % 2 ? 28 : 24, i % 4 < 2 ? 6 : 4);
        for (int k = int(g() % 6); k >= 0; k--) f[g() % f.size()] = char(g());
        if (i % 5 == 0) f.resize(g() % f.size());
        const std::vector<uint8_t> exact(f.begin(), f.end());           // so that reading past the end is seen
        oss::GeoDb db;
        if (db.openMemory(exact.data(), exact.size())) { db.find("203.0.113.7"); db.find("8.8.8.8"); }
    }
}

// ---------------------------------------------------------------- the log
static std::string wholeFile(const std::string& path) { std::ifstream f(path, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }

TEST(theLogFileStartsAnewWhenFullAndKeepsFive)
{
    const auto folder = std::filesystem::temp_directory_path() / ("oss-log-" + std::to_string(std::random_device{}()));
    const std::string path = (folder / "deeper" / "a.log").string();
    std::string error;
    {
        oss::LogFile log(100);
        CHECK(log.open(path, error));
        for (int i = 100; i < 200; i++) log.write("line " + std::to_string(i) + " of the log..");      // 22 bytes with the line end: 4 to a file
    }
    CHECK(wholeFile(path).find("line 199") != std::string::npos);
    CHECK(wholeFile(path).size() <= 100);
    std::string all;
    for (int i = 5; i >= 1; i--) all += wholeFile(path + "." + std::to_string(i));
    all += wholeFile(path);
    std::string expected;
    for (int i = 176; i < 200; i++) expected += "line " + std::to_string(i) + " of the log..\n";
    CHECK(all == expected);                                                             // six files, nothing missing between them
    CHECK(!std::filesystem::exists(path + ".6"));
    {
        oss::LogFile log(1000);                                                         // a new start goes on where the old one ended
        CHECK(log.open(path, error));
        log.write("again");
    }
    CHECK(wholeFile(path).find("line 199 of the log..\nagain\n") != std::string::npos);
    oss::LogFile none;
    CHECK(!none.open(folder.string(), error) && !error.empty());                        // a folder is not a file
    none.write("goes nowhere");
    std::filesystem::remove_all(folder);
}

TEST(aLogTimeHasItsDateAndZone)
{
    const std::string t = oss::logTime(1'798'148'773'827'000'000);                      // 2026-12-24 21:46:13.827 UTC
    int y, mo, d, h, mi, s, ms, zh, zm;
    char sign;
    CHECK_MSG(t.size() == 30 && std::sscanf(t.c_str(), "%d-%d-%d %d:%d:%d.%d %c%d:%d", &y, &mo, &d, &h, &mi, &s, &ms, &sign, &zh, &zm) == 10, "%s", t.c_str());
    tm p{};
    p.tm_year = y - 1900; p.tm_mon = mo - 1; p.tm_mday = d; p.tm_hour = h; p.tm_min = mi; p.tm_sec = s;
    CHECK_MSG(oss::platform::fromUtc(p) - (sign == '-' ? -1 : 1) * (zh * 3600 + zm * 60) == 1'798'148'773 && ms == 827, "%s", t.c_str());
}
