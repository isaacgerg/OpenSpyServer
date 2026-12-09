// The server as a whole: the real program with its simulated radio, spoken to over a socket.
// The simulated radio: noise of sigma 0.001 in I and in Q, a carrier of amplitude 0.1 at 7 100 000 Hz and one of
// 0.003 at 7 130 000 Hz, all reduced by the attenuator's setting.
#include "check.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <oss/client.h>
#include "serverproc.h"

using oss::cfloat;
using namespace std::chrono;

struct Block { oss::IqHeader h; std::vector<cfloat> x; };

struct Session {
    oss::Client c;
    oss::Fields info, state;
    std::vector<oss::Fields> states, notices, statuses;
    std::vector<oss::DropNotice> drops;
    std::vector<Block> blocks;
    std::vector<std::string> order;      // what arrived, in order: "state 3", "iq 3", "dropped", ...

    static std::string get(const oss::Fields& f, const char* key) { auto* v = oss::find(f, key); return v ? *v : std::string(); }
    static double num(const oss::Fields& f, const char* key) { return std::atof(get(f, key).c_str()); }

    /// One message, if one comes in time. false: none.
    bool step(double timeout)
    {
        auto m = c.read(timeout);
        if (!m) return false;
        const std::string text(m->payload.begin(), m->payload.end());
        switch (m->type) {
        case oss::Msg::Info: info = oss::parseFields(text); order.push_back("info"); break;
        case oss::Msg::State: state = oss::parseFields(text); states.push_back(state); order.push_back("state " + get(state, "epoch")); break;
        case oss::Msg::Status: statuses.push_back(oss::parseFields(text)); break;
        case oss::Msg::Notice: notices.push_back(oss::parseFields(text)); order.push_back("notice"); break;
        case oss::Msg::Dropped: { oss::DropNotice d; if (oss::readDropNotice(m->payload.data(), m->payload.size(), d)) drops.push_back(d); order.push_back("dropped"); break; }
        case oss::Msg::Iq: {
            Block b;
            if (oss::decodeIq(m->payload.data(), m->payload.size(), b.h, b.x)) { order.push_back("iq " + std::to_string(b.h.epoch)); blocks.push_back(std::move(b)); }
            else order.push_back("bad iq");
            break;
        }
        default: break;
        }
        return true;
    }
    template <class F> bool until(F done, double seconds)
    {
        const auto end = steady_clock::now() + duration<double>(seconds);
        while (!done()) {
            const double left = duration<double>(end - steady_clock::now()).count();
            if (left <= 0) return false;
            step(std::min(left, 0.2));
        }
        return true;
    }
    bool open(uint16_t port)
    {
        if (!c.connect("127.0.0.1", port)) return false;
        return until([&] { return !info.empty() && !state.empty(); }, 3);
    }
    bool start(const oss::Fields& settings)
    {
        oss::Fields all{{"streaming", "1"}};
        all.insert(all.end(), settings.begin(), settings.end());
        return c.send(all);
    }
};

/// The amplitude of a carrier at `hz` from the band centre in contiguous blocks (their first `n` samples).
static double carrier(const std::vector<Block>& blocks, size_t first, size_t n, double hz, double rate)
{
    std::complex<double> sum = 0;
    size_t done = 0;
    for (size_t b = first; b < blocks.size() && done < n; b++)
        for (size_t i = 0; i < blocks[b].x.size() && done < n; i++, done++) {
            const double phase = -2 * M_PI * std::fmod(hz * double(blocks[b].h.sampleIndex + i) / rate, 1.0);
            sum += std::complex<double>(blocks[b].x[i]) * std::polar(1.0, phase);
        }
    return done ? std::abs(sum) / double(done) : 0;
}

TEST(serverSaysWhatItAndItsRadioAre)
{
    ServerProcess server({"--station", "Test bench", "--antenna", "none"});
    Session s;
    CHECK(s.open(server.port()));
    CHECK(Session::get(s.info, "protocol") == "1");
    CHECK(Session::get(s.info, "server").rfind("OpenSpyServer ", 0) == 0);
    CHECK(Session::get(s.info, "device") == "Simulated radio");
    CHECK(Session::get(s.info, "rates") == "192000,256000,512000,650000,768000,1024000,1475000");
    CHECK(Session::get(s.info, "station") == "Test bench" && Session::get(s.info, "antenna") == "none");
    CHECK(Session::num(s.info, "max_hz") > Session::num(s.info, "min_hz"));
    CHECK(Session::get(s.state, "control") == "1");                 // the first client may tune
    CHECK(s.order.size() >= 2 && s.order[0] == "info");             // and Info comes first
}

TEST(streamIsContinuousAtTheAskedRateAndTimed)
{
    ServerProcess server;
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.start({{"rate", "192000"}, {"centre_hz", "7120000"}}));
    const auto began = system_clock::now();
    CHECK(s.until([&] { return s.blocks.size() >= 150; }, 6));      // 150 blocks of 2048 at 192 kS/s: 1.6 s
    if (s.blocks.size() < 150) return;
    const double took = duration<double>(system_clock::now() - began).count();
    uint64_t next = s.blocks[0].h.sampleIndex;
    size_t samples = 0;
    bool contiguous = true, timed = true;
    for (size_t i = 0; i < s.blocks.size(); i++) {
        const auto& h = s.blocks[i].h;
        if (h.sampleIndex != next || h.count != 2048 || (i > 0 && h.flags != 0)) contiguous = false;
        next = h.sampleIndex + h.count; samples += h.count;
        // a block's time is its place in the stream ...
        const double expected = double(s.blocks[0].h.timeNs) + double(h.sampleIndex - s.blocks[0].h.sampleIndex) / 192000 * 1e9;
        if (std::abs(double(h.timeNs) - expected) > 5e6) timed = false;
    }
    CHECK(contiguous);
    CHECK(timed);
    CHECK(s.blocks[0].h.flags == oss::IqGap);                       // the first block follows nothing
    CHECK_MSG(std::abs(double(samples) / took - 192000) < 192000 * 0.15, "%.0f samples a second", double(samples) / took);
    // ... and that time is the clock's time now, to within the buffering
    const double nowNs = double(duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count());
    CHECK_MSG(std::abs(nowNs - double(s.blocks.back().h.timeNs)) < 0.5e9, "last block is %.3f s old", (nowNs - double(s.blocks.back().h.timeNs)) / 1e9);
    // the State before the first block says what the blocks are
    CHECK(Session::get(s.state, "rate") == "192000" && Session::get(s.state, "centre_hz") == "7120000");
    CHECK(Session::get(s.state, "epoch") == std::to_string(s.blocks.back().h.epoch));
}

TEST(samplesAreTheBandTheRadioHears)
{
    ServerProcess server;
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.start({{"rate", "192000"}, {"centre_hz", "7120000"}}));
    CHECK(s.until([&] { return s.blocks.size() >= 150; }, 6));
    if (s.blocks.size() < 150) return;
    const size_t from = 100;                                         // once the floor estimate has settled
    const double strong = carrier(s.blocks, from, 40000, -20000, 192000), weak = carrier(s.blocks, from, 40000, 10000, 192000);
    CHECK_MSG(std::abs(20 * std::log10(strong / 0.1)) < 0.2, "strong carrier %.5f", strong);
    CHECK_MSG(std::abs(20 * std::log10(weak / 0.003)) < 0.5, "weak carrier %.5f", weak);
    CHECK_MSG(carrier(s.blocks, from, 40000, 10300, 192000) < 0.0003, "300 Hz beside the weak carrier");
    const auto& h = s.blocks.back().h;
    CHECK_MSG(std::abs(h.floorDb - 10 * std::log10(2e-6)) < 1.5, "floor %.1f dB", h.floorDb);
    CHECK_MSG(std::abs(20 * std::log10(h.step / 0.0005)) < 1.0, "step %g", h.step);       // default quality: half the floor's sigma
    // what the rounding added is small beside the noise: the total power is the noise's and the carriers'
    double p = 0; size_t n = 0;
    for (size_t b = from; b < s.blocks.size(); b++) for (auto v : s.blocks[b].x) { p += std::norm(v); n++; }
    const double expected = 2e-6 + 0.1 * 0.1 + 0.003 * 0.003;
    CHECK_MSG(std::abs(10 * std::log10(p / double(n) / expected)) < 0.2, "power %.3g against %.3g", p / double(n), expected);
}

TEST(retuneStartsANewEpochAnnouncedBeforeItsFirstBlock)
{
    ServerProcess server;
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.start({{"rate", "192000"}, {"centre_hz", "7120000"}}));
    CHECK(s.until([&] { return s.blocks.size() >= 20; }, 4));
    if (s.blocks.empty()) return;
    const uint32_t before = s.blocks.back().h.epoch;
    CHECK(s.c.send({{"centre_hz", "7150000"}}));
    CHECK(s.until([&] { return !s.blocks.empty() && s.blocks.back().h.epoch != before; }, 4));
    CHECK(s.until([&] { return s.blocks.size() >= 120; }, 5));
    // in the order of arrival: blocks of the old epoch, then the new State, then blocks of the new epoch only
    const std::string oldIq = "iq " + std::to_string(before);
    size_t firstNew = 0;
    while (firstNew < s.order.size() && !(s.order[firstNew].rfind("iq ", 0) == 0 && s.order[firstNew] != oldIq)) firstNew++;
    CHECK(firstNew < s.order.size() && firstNew > 0);
    if (!(firstNew < s.order.size() && firstNew > 0)) return;
    const std::string newEpoch = s.order[firstNew].substr(3);
    bool stateFirst = false, noOldAfter = true;
    for (size_t i = 0; i < firstNew; i++) if (s.order[i] == "state " + newEpoch) stateFirst = true;
    for (size_t i = firstNew; i < s.order.size(); i++) if (s.order[i] == oldIq) noOldAfter = false;
    CHECK(stateFirst);
    CHECK(noOldAfter);
    CHECK(Session::get(s.state, "centre_hz") == "7150000" && Session::get(s.state, "epoch") == newEpoch);
    // the first block of the new epoch says it does not follow on, and the carriers are where the new centre puts them
    size_t first = 0;
    while (first < s.blocks.size() && s.blocks[first].h.epoch == before) first++;
    CHECK(first < s.blocks.size() && (s.blocks[first].h.flags & oss::IqGap));
    CHECK(s.blocks[first].h.sampleIndex > s.blocks[first - 1].h.sampleIndex + s.blocks[first - 1].h.count);   // the settling samples were thrown away, and counted
    const double strong = carrier(s.blocks, first, 30000, -50000, 192000);
    CHECK_MSG(std::abs(20 * std::log10(strong / 0.1)) < 0.2, "strong carrier at its new place %.5f", strong);
}

TEST(attenuatorChangesTheLevelAndIsReported)
{
    ServerProcess server;
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.start({{"rate", "192000"}, {"centre_hz", "7120000"}, {"att_db", "12"}, {"agc", "0"}}));
    CHECK(s.until([&] { return s.blocks.size() >= 60; }, 4));
    CHECK(Session::get(s.state, "att_db") == "12" && Session::get(s.state, "agc") == "0");
    const double strong = carrier(s.blocks, 10, 30000, -20000, 192000);
    CHECK_MSG(std::abs(20 * std::log10(strong / 0.1) + 12) < 0.3, "strong carrier %.5f", strong);
}

TEST(qualityOfSixteenBitsIsExactlyThat)
{
    ServerProcess server;
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.start({{"rate", "192000"}, {"quality", "bits:16"}}));
    CHECK(s.until([&] { return s.blocks.size() >= 10; }, 4));
    if (s.blocks.empty()) return;
    CHECK(s.blocks.back().h.step == 1.0f / 32768);
    CHECK(Session::get(s.state, "quality") == "bits:16");
    bool whole = true;
    for (auto v : s.blocks.back().x) if (v.real() * 32768 != std::round(v.real() * 32768)) whole = false;
    CHECK(whole);
}

TEST(aSecondClientListensButCannotTuneUntilTheFirstLeaves)
{
    ServerProcess server;
    auto first = std::make_unique<Session>();
    Session second;
    CHECK(first->open(server.port()));
    CHECK(first->start({{"rate", "192000"}, {"centre_hz", "7120000"}}));
    CHECK(first->until([&] { return first->blocks.size() >= 5; }, 4));
    CHECK(second.open(server.port()));
    CHECK(Session::get(second.state, "control") == "0");
    CHECK(second.start({{"centre_hz", "9000000"}}));                // may listen; may not tune
    CHECK(second.until([&] { return !second.blocks.empty() && !second.notices.empty(); }, 4));
    CHECK(!second.notices.empty() && Session::get(second.notices.back(), "level") == "warning");
    CHECK(Session::get(second.state, "centre_hz") == "7120000");
    first.reset();                                                  // the first client goes
    CHECK(second.until([&] { return Session::get(second.state, "control") == "1"; }, 4));
    const size_t had = second.blocks.size();
    CHECK(second.until([&] { return second.blocks.size() > had + 5; }, 4));       // and the stream carries on
    CHECK(second.c.send({{"centre_hz", "9000000"}}));
    CHECK(second.until([&] { return Session::get(second.state, "centre_hz") == "9000000"; }, 4));
}

TEST(aSlowClientIsToldExactlyWhatItMissed)
{
    ServerProcess server({"--buffer-seconds", "0.5"});
    Session s;
    s.c.setReceiveBuffer(16384);
    CHECK(s.open(server.port()));
    CHECK(s.start({{"rate", "1475000"}, {"quality", "bits:20"}}));
    CHECK(s.until([&] { return s.blocks.size() >= 3; }, 4));
    std::this_thread::sleep_for(4s);                                // not reading: the server's buffer for us overflows
    CHECK(s.until([&] { return !s.drops.empty(); }, 8));
    CHECK(s.until([&] { return s.order.size() > 5 && s.order.back().rfind("iq", 0) == 0 && s.order[s.order.size() - 2].rfind("iq", 0) == 0; }, 5));
    // every sample is either in a block or in a notice of what was left out, in order
    size_t b = 0, d = 0;
    uint64_t next = 0;
    bool accounted = true, started = false;
    for (const auto& what : s.order) {
        if (what.rfind("iq ", 0) == 0) {
            const auto& h = s.blocks[b++].h;
            if (started && h.sampleIndex != next) accounted = false;
            next = h.sampleIndex + h.count; started = true;
        } else if (what == "dropped") {
            const auto& n = s.drops[d++];
            if (!started || n.firstIndex != next || n.count == 0) accounted = false;
            next = n.firstIndex + n.count;
        }
    }
    CHECK(accounted);
    CHECK(!s.drops.empty() && s.drops[0].count > 1475000 / 4);      // about the half second that was allowed to wait
    // and the status says so too
    CHECK(s.until([&] { return !s.statuses.empty() && Session::num(s.statuses.back(), "queue_dropped") > 0; }, 4));
}

TEST(samplesTheRadioLosesAreCountedInTheStream)
{
    ServerProcess server({}, "sim:overrun=40");                     // every 40th batch, 1000 samples go missing in the radio
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.start({{"rate", "192000"}}));
    CHECK(s.until([&] { return s.blocks.size() >= 200; }, 6));
    size_t overruns = 0;
    bool counted = true;
    for (size_t i = 1; i < s.blocks.size(); i++) {
        const auto& h = s.blocks[i].h;
        const uint64_t expected = s.blocks[i - 1].h.sampleIndex + s.blocks[i - 1].h.count;
        if (h.flags & oss::IqDeviceOverrun) {
            overruns++;
            if (h.lostBefore != 1000 || h.sampleIndex != expected + 1000 || !(h.flags & oss::IqGap)) counted = false;
        } else if (h.sampleIndex != expected) counted = false;
    }
    CHECK(overruns >= 2);
    CHECK(counted);
}

TEST(radioIsLetGoWhenNobodyListens)
{
    ServerProcess server;
    {
        Session s;
        CHECK(s.open(server.port()));
        CHECK(server.log().find("radio started") == std::string::npos);      // connected, but not yet listening
        CHECK(s.start({{"rate", "192000"}}));
        CHECK(s.until([&] { return s.blocks.size() >= 3; }, 4));
        CHECK(server.log().find("radio started") != std::string::npos);
        CHECK(server.log().find("radio released") == std::string::npos);
    }
    bool released = false;
    for (int i = 0; i < 40 && !released; i++) { std::this_thread::sleep_for(50ms); released = server.log().find("radio released") != std::string::npos; }
    CHECK(released);
}

TEST(nonsenseFromAClientEndsOnlyThatConnection)
{
    ServerProcess server;
    Session good;
    CHECK(good.open(server.port()));
    CHECK(good.start({{"rate", "192000"}}));
    oss::Client bad;
    CHECK(bad.connect("127.0.0.1", server.port()));
    const char junk[] = "GET / HTTP/1.1\r\n\r\n";
    CHECK(bad.sendRaw(junk, sizeof junk - 1));
    bool ended = false;
    for (int i = 0; i < 30 && !ended; i++) { bad.read(0.1); ended = !bad.connected(); }
    CHECK(ended);
    const size_t had = good.blocks.size();
    CHECK(good.until([&] { return good.blocks.size() > had + 20; }, 4));
}

TEST(settingsThatCannotBeAreRefusedWithANotice)
{
    ServerProcess server;
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.c.send({{"rate", "123456"}}));                          // not one of the radio's rates
    CHECK(s.until([&] { return !s.notices.empty(); }, 3));
    CHECK(s.c.send({{"centre_hz", "99000000000"}}));                // far outside its range
    CHECK(s.until([&] { return s.notices.size() >= 2; }, 3));
    CHECK(s.c.send({{"quality", "best"}}));
    CHECK(s.until([&] { return s.notices.size() >= 3; }, 3));
    for (auto& n : s.notices) CHECK(Session::get(n, "level") == "warning" && !Session::get(n, "text").empty());
    CHECK(Session::get(s.state, "rate") != "123456");
}

TEST(aRadioThatRefusesOnceIsTriedAgainWithoutAlarm)
{
    // a radio closed a moment ago can refuse one open: the listener must simply get its stream a little later
    ServerProcess server({}, "sim:openfail=1");
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.start({{"rate", "192000"}}));
    CHECK(s.until([&] { return s.blocks.size() >= 3; }, 3));
    CHECK_MSG(s.notices.empty(), "%zu notices", s.notices.size());
    CHECK(server.log().find("could not be started") == std::string::npos);
}

TEST(aRadioThatKeepsRefusingIsReportedAndUsedOnceItOpens)
{
    ServerProcess server({}, "sim:openfail=3");
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.start({{"rate", "192000"}}));
    CHECK(s.until([&] { return !s.notices.empty(); }, 3));
    if (!s.notices.empty()) CHECK(Session::get(s.notices[0], "level") == "error" && Session::get(s.notices[0], "text").find("refuses to open") != std::string::npos);
    CHECK(s.blocks.empty());
    CHECK(s.until([&] { return s.blocks.size() >= 3; }, 8));
    CHECK_MSG(s.notices.size() == 1, "%zu notices: the same failure is reported once", s.notices.size());
}
