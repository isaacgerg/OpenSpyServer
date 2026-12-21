// SPDX-License-Identifier: AGPL-3.0-only
#include "check.h"
#include <algorithm>
#include <cmath>
#include <random>
#include "../src/blocker.h"
#include "../src/clientqueue.h"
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
    for (const char* bad : {"", "floor", "floor:", "bits:3", "bits:25", "floor:-7", "floor:41", "float", "bits:sixteen", "floor:6x"})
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
