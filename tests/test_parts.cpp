#include "check.h"
#include <algorithm>
#include <cmath>
#include <random>
#include "../src/blocker.h"
#include "../src/clientqueue.h"
#include "../src/floor.h"
#include "../src/quality.h"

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
