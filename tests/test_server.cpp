// SPDX-License-Identifier: AGPL-3.0-only
// The server as a whole: the real program with its simulated radio, spoken to over a socket.
// The simulated radio: noise of sigma 0.001 in I and in Q, a carrier of amplitude 0.1 at 7 100 000 Hz and one of
// 0.003 at 7 130 000 Hz, all reduced by the attenuator's setting.
#include "check.h"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <oss/client.h>
#include <oss/packing.h>
#include "cityfile.h"
#include "serverproc.h"
#include <fstream>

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
            if (oss::decodeIq(m->payload.data(), m->payload.size(), b.h, b.x, &oss::systemPacking())) { order.push_back("iq " + std::to_string(b.h.epoch)); blocks.push_back(std::move(b)); }
            else order.push_back("bad iq");
            break;
        }
        case oss::Msg::Pong: pongs++; break;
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
        // Client-speaks-first: legacy v1 client sends an opening Set message
        if (!c.send({{"name", "test-v1"}})) return false;
        return until([&] { return !info.empty() && !state.empty(); }, 3);
    }
    /// The same with a Hello, as a version 2 client.
    bool hello(uint16_t port, const oss::Fields& more)
    {
        if (!c.connect("127.0.0.1", port)) return false;
        oss::Fields all{{"name", "test-v2"}, {"proto_min", "1"}, {"proto_max", "2"},
                        {"caps", oss::formatHexCaps(oss::CapTlv | oss::CapPing | oss::CapCodecV2)}};
        all.insert(all.end(), more.begin(), more.end());
        if (!c.hello(all)) return false;
        return until([&] { return !info.empty() && !state.empty(); }, 3);
    }
    /// Sends the settings and waits until the answer to them has come (a Pong follows it).
    bool set(const oss::Fields& settings)
    {
        if (!c.send(settings) || !c.ping()) return false;
        const auto end = steady_clock::now() + seconds(3);
        while (steady_clock::now() < end) {
            const size_t before = pongs;
            step(0.2);
            if (pongs != before) return true;
        }
        return false;
    }
    size_t pongs = 0;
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

/// Every sample since the first block is either in a block or in a notice of what was left out, in order.
static bool everySampleAccountedFor(const Session& s)
{
    size_t b = 0, d = 0;
    uint64_t next = 0;
    bool started = false;
    for (const auto& what : s.order) {
        if (what.rfind("iq ", 0) == 0) {
            const auto& h = s.blocks[b++].h;
            if (started && h.sampleIndex != next) return false;
            next = h.sampleIndex + h.count; started = true;
        } else if (what == "dropped") {
            const auto& n = s.drops[d++];
            if (!started || n.firstIndex != next || n.count == 0) return false;
            next = n.firstIndex + n.count;
        }
    }
    return true;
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
    CHECK(everySampleAccountedFor(s));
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
    const uint8_t junk[] = {0x16, 0x03, 0x01, 0x00, 0x04, 0x01, 0x02, 0x03}; // TLS ClientHello / non-protocol bytes
    CHECK(bad.sendRaw(junk, sizeof junk));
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

// ---------------------------------------------------------------- raw TCP helpers for SpyServer & HTTP tests
namespace {

int connectLoopback(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { close(fd); return -1; }
    return fd;
}

bool sendAll(int fd, const void* data, size_t n)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    while (n) {
        ssize_t s = send(fd, p, n, MSG_NOSIGNAL);
        if (s <= 0) return false;
        p += s; n -= size_t(s);
    }
    return true;
}

bool recvExact(int fd, void* data, size_t n, int timeoutMs = 3000)
{
    uint8_t* p = static_cast<uint8_t*>(data);
    const auto end = steady_clock::now() + milliseconds(timeoutMs);
    while (n) {
        int left = int(duration_cast<milliseconds>(end - steady_clock::now()).count());
        if (left <= 0) return false;
        pollfd pf{fd, POLLIN, 0};
        if (poll(&pf, 1, left) <= 0) return false;
        ssize_t r = recv(fd, p, n, 0);
        if (r <= 0) return false;
        p += r; n -= size_t(r);
    }
    return true;
}

std::string httpExchange(uint16_t port, const std::string& req)
{
    int fd = connectLoopback(port);
    if (fd < 0) return {};
    sendAll(fd, req.data(), req.size());
    std::string resp;
    char buf[4096];
    const auto end = steady_clock::now() + 3s;
    for (;;) {
        int left = int(duration_cast<milliseconds>(end - steady_clock::now()).count());
        if (left <= 0) break;
        pollfd pf{fd, POLLIN, 0};
        if (poll(&pf, 1, left) <= 0) break;
        ssize_t r = recv(fd, buf, sizeof buf, 0);
        if (r <= 0) break;
        resp.append(buf, size_t(r));
    }
    close(fd);
    return resp;
}

void put32Le(uint8_t* p, uint32_t v)
{
    p[0] = uint8_t(v & 0xff); p[1] = uint8_t((v >> 8) & 0xff);
    p[2] = uint8_t((v >> 16) & 0xff); p[3] = uint8_t((v >> 24) & 0xff);
}
uint32_t get32Le(const uint8_t* p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

} // namespace

TEST(ossV2NegotiationAndPingWork)
{
    ServerProcess server;
    oss::Client c;
    CHECK(c.connect("127.0.0.1", server.port()));
    CHECK(c.hello({{"name", "v2-client"}, {"proto_min", "1"}, {"proto_max", "2"},
                   {"caps", oss::formatHexCaps(oss::CapTlv | oss::CapPing)}}));
    oss::Fields info;
    for (int i = 0; i < 4 && info.empty(); i++) {
        auto m = c.read(2.0);
        if (m && m->type == oss::Msg::Info) info = oss::parseFields(std::string(m->payload.begin(), m->payload.end()));
    }
    CHECK(Session::get(info, "proto") == "2");
    uint64_t caps = 0;
    CHECK(oss::parseHexCaps(Session::get(info, "caps"), caps));
    CHECK((caps & oss::CapTlv) && (caps & oss::CapPing));

    // Ping -> Pong
    CHECK(c.ping(123456789));
    bool gotPong = false;
    for (int i = 0; i < 10 && !gotPong; i++) {
        auto m = c.read(1.0);
        if (m && m->type == oss::Msg::Pong && m->payload.size() == 8) gotPong = true;
    }
    CHECK(gotPong);

    // Incompatible version gets Notice(level=error) and clean close
    oss::Client bad;
    CHECK(bad.connect("127.0.0.1", server.port()));
    CHECK(bad.hello({{"proto_min", "99"}, {"proto_max", "100"}}));
    auto nm = bad.read(2.0);
    CHECK(nm && nm->type == oss::Msg::Notice);
    if (nm) {
        auto nf = oss::parseFields(std::string(nm->payload.begin(), nm->payload.end()));
        CHECK(Session::get(nf, "level") == "error");
    }
}

TEST(spyServerClientHandshakesPingsStreamsIqAndFft)
{
    ServerProcess server({"--rate", "192000"});
    int fd = connectLoopback(server.port());
    CHECK(fd >= 0);
    if (fd < 0) return;

    // Send CmdHello (cmd=0, body=u32 ver + "TestSDR")
    const char name[] = "TestSDR";
    uint8_t hello[8 + 4 + 7];
    put32Le(hello + 0, 0);
    put32Le(hello + 4, 4 + 7);
    put32Le(hello + 8, (2u << 24) | 1700u);
    std::memcpy(hello + 12, name, 7);
    CHECK(sendAll(fd, hello, sizeof hello));

    // Expect MsgDeviceInfo (0) then MsgClientSync (1)
    uint8_t hdr[20];
    CHECK(recvExact(fd, hdr, 20));
    CHECK((get32Le(hdr + 4) & 0xFFFFu) == 0 && get32Le(hdr + 16) == 48);
    uint8_t diBody[48];
    CHECK(recvExact(fd, diBody, 48));
    CHECK(get32Le(diBody + 0) == 2); // Airspy HF+

    CHECK(recvExact(fd, hdr, 20));
    CHECK((get32Le(hdr + 4) & 0xFFFFu) == 1 && get32Le(hdr + 16) == 40);
    uint8_t csBody[40];
    CHECK(recvExact(fd, csBody, 40));
    CHECK(get32Le(csBody + 0) == 1); // canControl

    // Send CmdPing (cmd=3, 8-byte timestamp)
    uint8_t ping[16];
    put32Le(ping + 0, 3); put32Le(ping + 4, 8);
    put32Le(ping + 8, 0x11223344u); put32Le(ping + 12, 0x55667788u);
    CHECK(sendAll(fd, ping, sizeof ping));
    CHECK(recvExact(fd, hdr, 20));
    CHECK((get32Le(hdr + 4) & 0xFFFFu) == 2 && get32Le(hdr + 16) == 8);
    uint8_t pongBody[8];
    CHECK(recvExact(fd, pongBody, 8));
    CHECK(get32Le(pongBody + 0) == 0x11223344u && get32Le(pongBody + 4) == 0x55667788u);

    // Enable FFT+IQ streaming (mode=5, format=Int16(2), enabled=1)
    auto sendSet = [&](uint32_t setting, uint32_t value) {
        uint8_t m[16];
        put32Le(m + 0, 2); put32Le(m + 4, 8); put32Le(m + 8, setting); put32Le(m + 12, value);
        return sendAll(fd, m, sizeof m);
    };
    CHECK(sendSet(0, 5));   // StreamingMode = FFT+IQ
    CHECK(sendSet(100, 2)); // IqFormat = Int16
    CHECK(sendSet(205, 256)); // FftDisplayPixels = 256
    CHECK(sendSet(1, 1));   // StreamingEnabled = 1

    bool gotIq = false, gotFft = false;
    const auto end = steady_clock::now() + 4s;
    while ((!gotIq || !gotFft) && steady_clock::now() < end) {
        if (!recvExact(fd, hdr, 20, 1500)) break;
        const uint32_t msgId = get32Le(hdr + 4) & 0xFFFFu;
        const uint32_t streamType = get32Le(hdr + 8);
        const uint32_t bodySize = get32Le(hdr + 16);
        std::vector<uint8_t> body(bodySize);
        if (bodySize && !recvExact(fd, body.data(), bodySize, 1500)) break;
        if (streamType == 1 && msgId == 101 && bodySize > 0) gotIq = true;
        if (streamType == 4 && msgId == 301 && bodySize == 256) gotFft = true;
    }
    CHECK(gotIq);
    CHECK(gotFft);
    close(fd);
}

TEST(webDashboardSseAndLiveSettingsControlWorkOnSamePort)
{
    ServerProcess server({"--web-token", "tok42", "--rate", "192000"});

    // Connect an OSS client on the same port concurrently
    Session ossClient;
    CHECK(ossClient.open(server.port()));

    // GET / returns HTML dashboard
    const std::string html = httpExchange(server.port(), "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(html.find("200 OK") != std::string::npos && html.find("text/html") != std::string::npos);
    CHECK(html.find("EventSource('/events')") != std::string::npos);
    CHECK(html.find("id=\"clock\"") != std::string::npos);                 // the button for UTC or local times
    CHECK(html.find("giveControl(") != std::string::npos && html.find(">Give control<") != std::string::npos);   // beside Disconnect, for each client
    CHECK(html.find("<th>Format and codec</th>") != std::string::npos && html.find("'Codec: '") != std::string::npos);   // every client's coder, rice too

    // GET /api/state returns JSON with connected OSS client
    const std::string stateJson = httpExchange(server.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(stateJson.find("200 OK") != std::string::npos && stateJson.find("\"centre_hz\":7200000") != std::string::npos);
    CHECK(stateJson.find("\"OpenShannon v1\"") != std::string::npos);

    // POST /api/settings without token -> 401
    const std::string body = "{\"centre_hz\":7150000}";
    const std::string unauth = httpExchange(server.port(),
        "POST /api/settings HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    CHECK(unauth.find("401 Unauthorized") != std::string::npos);

    // POST /api/settings with Bearer token -> 200 and propagates new State to OSS client
    const std::string authed = httpExchange(server.port(),
        "POST /api/settings HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer tok42\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body);
    CHECK(authed.find("200 OK") != std::string::npos && authed.find("\"centre_hz\":7150000") != std::string::npos);
    CHECK(ossClient.until([&] { return Session::get(ossClient.state, "centre_hz") == "7150000"; }, 3));

    // GET /events streams SSE data events
    int sseFd = connectLoopback(server.port());
    CHECK(sseFd >= 0);
    if (sseFd >= 0) {
        const std::string req = "GET /events HTTP/1.1\r\nHost: localhost\r\n\r\n";
        sendAll(sseFd, req.data(), req.size());
        std::string sseBuf;
        char buf[2048];
        const auto end = steady_clock::now() + 2s;
        while (sseBuf.find("data: {") == std::string::npos && steady_clock::now() < end) {
            pollfd pf{sseFd, POLLIN, 0};
            if (poll(&pf, 1, 500) <= 0) break;
            ssize_t r = recv(sseFd, buf, sizeof buf, 0);
            if (r <= 0) break;
            sseBuf.append(buf, size_t(r));
        }
        CHECK(sseBuf.find("text/event-stream") != std::string::npos);
        CHECK(sseBuf.find("data: {") != std::string::npos);
        close(sseFd);
    }

    // Read-only mode blocks POST /api/settings with 403
    ServerProcess roServer({"--web-readonly"});
    const std::string roResp = httpExchange(roServer.port(),
        "POST /api/settings HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    CHECK(roResp.find("403 Forbidden") != std::string::npos);

    // Separate --web-port keeps HTTP off the SDR port
    {
        ServerProcess split({"--web-port", "18089", "--web-bind", "127.0.0.1"});
        const std::string onSdr = httpExchange(split.port(), "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(onSdr.empty()); // rejected cleanly on SDR port
        const std::string onWeb = httpExchange(18089, "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(onWeb.find("200 OK") != std::string::npos && onWeb.find("\"centre_hz\"") != std::string::npos);
    }

    // --config persists Web UI settings across server restarts
    const std::string cfgPath = "/tmp/oss_test_settings_" + std::to_string(getpid()) + ".conf";
    std::remove(cfgPath.c_str());
    {
        ServerProcess s1({"--config", cfgPath});
        const std::string saveBody = "{\"centre_hz\":14074000,\"fft_size\":16384,\"fft_fps\":12,\"buffer_seconds\":8}";
        const std::string r1 = httpExchange(s1.port(),
            "POST /api/settings HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(saveBody.size()) + "\r\n\r\n" + saveBody);
        CHECK(r1.find("200 OK") != std::string::npos);
    }
    {
        ServerProcess s2({"--config", cfgPath});
        const std::string r2 = httpExchange(s2.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(r2.find("\"centre_hz\":14074000") != std::string::npos);
        CHECK(r2.find("\"fft_size\":16384") != std::string::npos);
        CHECK(r2.find("\"fft_fps\":12") != std::string::npos);
        CHECK(r2.find("\"buffer_seconds\":8.00") != std::string::npos);
    }
    std::remove(cfgPath.c_str());
}

TEST(bridgeTranslatesCompressedOssToLocalSpyServerFloat32AndFft)
{
    ServerProcess server({"--rate", "192000"});

    // Launch oss-bridge pointing at the simulated OpenSpyServer on an ephemeral local port
    int outPipe[2];
    CHECK(pipe(outPipe) == 0);
    const std::string remote = "127.0.0.1:" + std::to_string(server.port());
    pid_t pid = fork();
    if (pid == 0) {
        dup2(outPipe[1], STDOUT_FILENO);
        close(outPipe[0]); close(outPipe[1]);
        execl(OSS_BRIDGE_PATH, OSS_BRIDGE_PATH, "--remote", remote.c_str(), "--listen-port", "0", nullptr);
        _exit(127);
    }
    close(outPipe[1]);
    std::string line;
    char ch = 0;
    while (read(outPipe[0], &ch, 1) == 1 && ch != '\n') line += ch;
    close(outPipe[0]);
    uint16_t bridgePort = 0;
    if (line.rfind("listening on ", 0) == 0) bridgePort = uint16_t(std::atoi(line.c_str() + 13));
    CHECK(bridgePort > 0);

    // Wait briefly for bridge to complete upstream OSS handshake
    bool upReady = false;
    for (int i = 0; i < 30 && !upReady; i++) {
        const std::string st = httpExchange(bridgePort, "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
        if (st.find("\"upstream_connected\":true") != std::string::npos) upReady = true;
        else std::this_thread::sleep_for(50ms);
    }
    CHECK(upReady);

    // Connect a SpyServer client to the bridge and request Full IQ Float32 + FFT
    int fd = connectLoopback(bridgePort);
    CHECK(fd >= 0);
    if (fd >= 0) {
        const char name[] = "BridgeSDR";
        uint8_t hello[8 + 4 + 9];
        put32Le(hello + 0, 0); put32Le(hello + 4, 4 + 9);
        put32Le(hello + 8, (2u << 24) | 1700u);
        std::memcpy(hello + 12, name, 9);
        CHECK(sendAll(fd, hello, sizeof hello));

        uint8_t hdr[20];
        CHECK(recvExact(fd, hdr, 20));
        uint8_t diBody[48];
        CHECK(get32Le(hdr + 16) == 48 && recvExact(fd, diBody, 48));
        CHECK(recvExact(fd, hdr, 20));
        uint8_t csBody[40];
        CHECK(get32Le(hdr + 16) == 40 && recvExact(fd, csBody, 40));

        auto sendSet = [&](uint32_t setting, uint32_t value) {
            uint8_t m[16];
            put32Le(m + 0, 2); put32Le(m + 4, 8); put32Le(m + 8, setting); put32Le(m + 12, value);
            return sendAll(fd, m, sizeof m);
        };
        CHECK(sendSet(0, 5));     // FFT+IQ
        CHECK(sendSet(100, 4));   // Float32
        CHECK(sendSet(102, 0));   // Decimation = 0 (Full IQ)
        CHECK(sendSet(205, 256)); // 256 FFT pixels
        CHECK(sendSet(1, 1));     // StreamingEnabled = 1

        bool gotFloatIq = false, gotFft = false;
        const auto end = steady_clock::now() + 5s;
        while ((!gotFloatIq || !gotFft) && steady_clock::now() < end) {
            if (!recvExact(fd, hdr, 20, 1500)) break;
            const uint32_t msgId = get32Le(hdr + 4) & 0xFFFFu;
            const uint32_t streamType = get32Le(hdr + 8);
            const uint32_t bodySize = get32Le(hdr + 16);
            std::vector<uint8_t> body(bodySize);
            if (bodySize && !recvExact(fd, body.data(), bodySize, 1500)) break;
            if (streamType == 1 && msgId == 103 && bodySize > 0) gotFloatIq = true;
            if (streamType == 4 && msgId == 301 && bodySize == 256) gotFft = true;
        }
        CHECK(gotFloatIq);
        CHECK(gotFft);
        close(fd);
    }

    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);
}

// ---------------------------------------------------------------- the directory listing and listeners from outside
/// Stands in for Airspy's directory on 127.0.0.1: keeps what it is sent and answers with `status`.
class StandInDirectory {
public:
    explicit StandInDirectory(int status = 200) : status_(status)
    {
        fd_ = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t n = sizeof a;
        if (bind(fd_, reinterpret_cast<sockaddr*>(&a), n) != 0 || listen(fd_, 8) != 0) std::printf("    no stand-in directory\n");
        getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &n);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { run(); });
    }
    ~StandInDirectory() { stop_ = true; thread_.join(); close(fd_); }
    std::string address() const { return "127.0.0.1:" + std::to_string(port_); }
    std::vector<std::string> got() { std::lock_guard l(mu_); return got_; }
    bool waitFor(size_t n, double seconds)
    {
        const auto end = steady_clock::now() + duration<double>(seconds);
        while (got().size() < n) { if (steady_clock::now() > end) return false; std::this_thread::sleep_for(20ms); }
        return true;
    }

private:
    void run()
    {
        while (!stop_) {
            pollfd p{fd_, POLLIN, 0};
            if (poll(&p, 1, 50) != 1) continue;
            const int c = accept(fd_, nullptr, nullptr);
            std::string in;
            char b[2048];
            while (in.find("MaximumIQSampleRate=") == std::string::npos || in.substr(in.size() - 2) != "\r\n") {
                pollfd q{c, POLLIN, 0};
                if (poll(&q, 1, 1000) != 1) break;
                const ssize_t n = recv(c, b, sizeof b, 0);
                if (n <= 0) break;
                in.append(b, size_t(n));
            }
            const std::string reply = "HTTP/1.1 " + std::to_string(status_) + " X\r\nContent-Length: 0\r\n\r\n";
            if (send(c, reply.data(), reply.size(), MSG_NOSIGNAL) < 0) {}
            close(c);
            std::lock_guard l(mu_);
            got_.push_back(in);
        }
    }
    int status_, fd_ = -1, port_ = 0;
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    std::vector<std::string> got_;
    std::thread thread_;
};

static std::string postDirectory(uint16_t port, const std::string& body)
{
    return httpExchange(port, "POST /api/directory HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " +
                                  std::to_string(body.size()) + "\r\n\r\n" + body);
}
static std::string postTo(uint16_t port, const std::string& path, const std::string& body)
{
    return httpExchange(port, "POST " + path + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " +
                                  std::to_string(body.size()) + "\r\n\r\n" + body);
}
static std::string giveControl(uint16_t port, uint64_t id) { return postTo(port, "/api/control", "{\"id\":" + std::to_string(id) + "}"); }
/// From the state JSON: the id of the client whose peer starts so (0 if there is none), and whether it controls the radio.
static std::pair<uint64_t, bool> clientOf(const std::string& state, const std::string& peerPrefix)
{
    const size_t peer = state.find("\"peer\":\"" + peerPrefix);
    if (peer == std::string::npos) return {0, false};
    const size_t id = state.rfind("\"id\":", peer), can = state.find("\"can_control\":", peer);
    if (id == std::string::npos || can == std::string::npos) return {0, false};
    return {std::strtoull(state.c_str() + id + 5, nullptr, 10), state.compare(can + 14, 4, "true") == 0};
}
static std::string getDirectory(uint16_t port) { return httpExchange(port, "GET /api/directory HTTP/1.1\r\nHost: localhost\r\n\r\n"); }

/// A SpyServer client coming from `ip` (any 127.x address works on Linux). control: 1 or 0 from its first
/// ClientSync, -1 when it was turned away.
struct SpyFrom {
    int fd = -1, control = -1;
    uint32_t minStage = 99;              // the narrowing the server asks for at least
    void set(uint32_t setting, uint32_t value)
    {
        uint8_t m[16];
        put32Le(m, 2); put32Le(m + 4, 8); put32Le(m + 8, setting); put32Le(m + 12, value);
        sendAll(fd, m, sizeof m);
    }
    /// Reads for so long: the bytes of samples that came, and whether the server hung up.
    std::pair<size_t, bool> listen(double seconds)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        size_t got = 0;
        std::vector<uint8_t> body;
        while (std::chrono::steady_clock::now() < end) {
            pollfd p{fd, POLLIN, 0};
            if (poll(&p, 1, 100) <= 0) continue;
            uint8_t h[20];
            if (!recvExact(fd, h, 20, 2000)) return {got, true};
            body.resize(get32Le(h + 16));
            if (!body.empty() && !recvExact(fd, body.data(), body.size(), 2000)) return {got, true};
            if (get32Le(h + 8) == 1) got += body.size();
        }
        return {got, false};
    }
    SpyFrom(const char* ip, uint16_t port)
    {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, ip, &a.sin_addr);
        if (bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(port);
        if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return;
        uint8_t hello[16];
        put32Le(hello, 0); put32Le(hello + 4, 8); put32Le(hello + 8, (2u << 24) | 1700u); std::memcpy(hello + 12, "test", 4);
        if (sendAll(fd, hello, sizeof hello)) control = nextControl();
    }
    ~SpyFrom() { if (fd >= 0) close(fd); }
    int nextControl(int ms = 2000)
    {
        uint8_t h[20], body[4096];
        while (recvExact(fd, h, 20, ms)) {
            const uint32_t n = get32Le(h + 16);
            if (n > sizeof body || !recvExact(fd, body, n, ms)) return -1;
            if ((get32Le(h + 4) & 0xFFFFu) == 0 && n >= 48) minStage = get32Le(body + 40);
            if ((get32Le(h + 4) & 0xFFFFu) == 1) return int(get32Le(body));
        }
        return -1;
    }
};

TEST(listingIsOffUntilAskedForThenRepeatsAndIsRemembered)
{
    StandInDirectory dir;
    const std::string cfg = "/tmp/oss_test_directory_" + std::to_string(getpid()) + ".conf";
    std::remove(cfg.c_str());
    const std::vector<std::string> args = {"--directory", dir.address(), "--directory-seconds", "0.3", "--config", cfg, "--station", "Secret place", "--antenna", "Not this"};
    {
        ServerProcess server(args);
        std::this_thread::sleep_for(1200ms);
        CHECK(dir.got().empty());                                       // nothing without being asked
        CHECK(postDirectory(server.port(), "{\"directory_enabled\":true,\"directory_location\":\"somewhere\"}").find("400") != std::string::npos);
        CHECK(postDirectory(server.port(), "{\"directory_enabled\":\"true\",\"directory_antenna\":\"Loop\",\"directory_location\":\"48.858, 2.294\"}").find("200 OK") != std::string::npos);
        CHECK(dir.waitFor(3, 4));
        const auto got = dir.got();
        if (!got.empty()) {
            const std::string& r = got[0];
            CHECK(r.rfind("POST /register HTTP/1.1\r\n", 0) == 0);
            CHECK(r.find("\r\nAntennaType=Loop\r\n") != std::string::npos && r.find("\r\nAntennaLocation=48.858, 2.294\r\n") != std::string::npos);
            CHECK(r.find("\r\nOwnerName=\r\nOwnerEmail=\r\n") != std::string::npos);
            CHECK(r.find("Secret place") == std::string::npos && r.find("Not this") == std::string::npos);
            CHECK(r.find("OpenSpyServer") == std::string::npos);
            CHECK(r.find("\r\nStreamingPort=" + std::to_string(server.port()) + "\r\n") != std::string::npos);
            CHECK(r.find("\r\nMaxClients=1\r\n") != std::string::npos && r.find("\r\nFullControlAllowed=No\r\n") != std::string::npos);
        }
        CHECK(getDirectory(server.port()).find("took the listing (200)") != std::string::npos);
    }
    {
        ServerProcess server(args);                                     // remembered
        const size_t before = dir.got().size();
        CHECK(dir.waitFor(before + 1, 4));
        CHECK(postDirectory(server.port(), "{\"directory_enabled\":false}").find("200 OK") != std::string::npos);
        std::this_thread::sleep_for(400ms);
        const size_t after = dir.got().size();
        std::this_thread::sleep_for(1200ms);
        CHECK(dir.got().size() == after);                               // off is off
        CHECK(getDirectory(server.port()).find("\"directory_antenna\":\"Loop\"") != std::string::npos);
    }
    std::remove(cfg.c_str());
}

TEST(aDeadOrUnwillingDirectoryIsReportedAndTheStreamGoesOn)
{
    ServerProcess server({"--directory", "127.0.0.1:1", "--directory-seconds", "0.3", "--rate", "192000"});
    Session s;
    CHECK(s.open(server.port()));
    CHECK(s.start({}));
    CHECK(postDirectory(server.port(), "{\"directory_enabled\":true}").find("200 OK") != std::string::npos);
    CHECK(s.until([&] { return s.blocks.size() >= 150; }, 6));
    bool whole = true;
    for (size_t i = 1; i < s.blocks.size(); i++) if (s.blocks[i].h.flags) whole = false;
    CHECK(whole);
    CHECK(getDirectory(server.port()).find("could not be reached") != std::string::npos);

    StandInDirectory unwilling(403);
    ServerProcess other({"--directory", unwilling.address()});
    CHECK(postDirectory(other.port(), "{\"directory_enabled\":true}").find("200 OK") != std::string::npos);
    CHECK(unwilling.waitFor(1, 3));
    std::this_thread::sleep_for(200ms);
    CHECK(getDirectory(other.port()).find("turned the listing down (403)") != std::string::npos);
}

TEST(listenersFromOutsideCannotTuneOrTakeEveryPlace)
{
    ServerProcess server({"--outside", "127.0.0.2", "--outside", "127.0.0.3"});
    SpyFrom stranger("127.0.0.2", server.port());
    CHECK(stranger.control == 0);                                       // first to come, and still not in control
    SpyFrom second("127.0.0.3", server.port());
    CHECK(second.control == -1);                                        // one at a time from outside
    SpyFrom home("127.0.0.1", server.port());
    CHECK(home.control == 1);
    CHECK(postDirectory(server.port(), "{\"directory_outside_max\":100}").find("200 OK") != std::string::npos);
    SpyFrom third("127.0.0.3", server.port());
    CHECK(third.control == 0);
    CHECK(postDirectory(server.port(), "{\"directory_outside_tune\":true}").find("200 OK") != std::string::npos);
    { SpyFrom fourth("127.0.0.1", server.port()); CHECK(fourth.control == 0); }   // home still has it
}

TEST(theOwnerGivesControlToAnyClient)
{
    ServerProcess server({"--outside", "127.0.0.2"});
    SpyFrom home("127.0.0.1", server.port());
    SpyFrom stranger("127.0.0.2", server.port());
    CHECK(home.control == 1 && stranger.control == 0);
    auto st = [&] { return httpExchange(server.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n"); };
    const uint64_t strangerId = clientOf(st(), "127.0.0.2:").first, homeId = clientOf(st(), "127.0.0.1:").first;
    CHECK(strangerId && homeId);

    CHECK(giveControl(server.port(), 999999).find("404 Not Found") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.1:").second);                          // control did not move

    CHECK(giveControl(server.port(), strangerId).find("200 OK") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.2:").second && !clientOf(st(), "127.0.0.1:").second);
    CHECK(stranger.nextControl() == 1 && home.nextControl() == 0);       // and both were told

    CHECK(st().find("\"control_given\":true") != std::string::npos);    // the page can tell it was handed over
    const std::string seen = httpExchange(server.port(), "GET /api/visitors HTTP/1.1\r\nHost: localhost\r\n\r\n");
    const size_t out = seen.find("\"ip\":\"127.0.0.2\"");
    CHECK(out != std::string::npos && seen.compare(seen.find("\"home\":", out), 12, "\"home\":false") == 0);   // so the page offers Ban by what the server says

    // taken back: the settings choose again
    CHECK(giveControl(server.port(), 0).find("200 OK") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.1:").second && !clientOf(st(), "127.0.0.2:").second);
    CHECK(st().find("\"control_given\":true") == std::string::npos);
    CHECK(giveControl(server.port(), strangerId).find("200 OK") != std::string::npos);
    CHECK(stranger.nextControl() == 0 && stranger.nextControl() == 1);   // told of both changes

    // saving the settings that exclude it does not take it away
    CHECK(postDirectory(server.port(), "{\"directory_outside_max\":100}").find("200 OK") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.2:").second);

    // locked: nobody controls, and control cannot be given
    CHECK(postTo(server.port(), "/api/settings", "{\"allow_control\":false}").find("200 OK") != std::string::npos);
    CHECK(!clientOf(st(), "127.0.0.2:").second);
    CHECK(giveControl(server.port(), homeId).find("409") != std::string::npos);
    CHECK(postTo(server.port(), "/api/settings", "{\"allow_control\":true}").find("200 OK") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.2:").second);                          // the grant outlived the lock

    // given back to a client the settings allow
    CHECK(giveControl(server.port(), homeId).find("200 OK") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.1:").second && !clientOf(st(), "127.0.0.2:").second);

    // granted again, then it leaves: control returns to home, and the next stranger inherits nothing
    CHECK(giveControl(server.port(), strangerId).find("200 OK") != std::string::npos);
    close(stranger.fd); stranger.fd = -1;
    std::this_thread::sleep_for(300ms);
    CHECK(clientOf(st(), "127.0.0.1:").second);
    SpyFrom next("127.0.0.2", server.port());
    CHECK(next.control == 0);
}

TEST(aPlaceIsKeptForHomeAndTheWebPageIsClosedToStrangers)
{
    ServerProcess server({"--max-clients", "2", "--outside", "127.0.0.2"});
    CHECK(postDirectory(server.port(), "{\"directory_outside_max\":50,\"directory_owner_email\":\"a@example.com\"}").find("200 OK") != std::string::npos);
    SpyFrom one("127.0.0.2", server.port()), two("127.0.0.2", server.port());
    CHECK(one.control == 0 && two.control == -1);
    SpyFrom home("127.0.0.1", server.port());
    CHECK(home.control == 1);

    ServerProcess all({"--outside", "127.0.0.1"});                      // here the web requests themselves are from outside
    CHECK(getDirectory(all.port()).find("403 Forbidden") != std::string::npos);
    CHECK(postDirectory(all.port(), "{\"directory_enabled\":true}").find("403 Forbidden") != std::string::npos);
    const std::string body = "{\"centre_hz\":7150000}";
    CHECK(httpExchange(all.port(), "POST /api/settings HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body).find("403 Forbidden") != std::string::npos);
    // a page of another site can only send plain text without asking first
    ServerProcess home2;
    CHECK(httpExchange(home2.port(), "POST /api/directory HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\nContent-Length: 26\r\n\r\n{\"directory_enabled\":true}").find("400 Bad Request") != std::string::npos);
}

TEST(aPingWithoutHelloIsAnsweredAndTakesNoPlace)
{
    // What Airspy's directory sends to see whether a listed server can be reached, as captured.
    ServerProcess server({"--outside", "127.0.0.2", "--outside", "127.0.0.3"});
    const int fd = connectLoopback(server.port());
    const uint8_t ping[16] = {3, 0, 0, 0, 8, 0, 0, 0, 0x20, 0x8b, 0x75, 0xf8, 0x3a, 0x63, 6, 0};
    for (uint32_t i = 0; i < 2; i++) {
        if (i) { CHECK(sendAll(fd, ping, 5)); std::this_thread::sleep_for(50ms); CHECK(sendAll(fd, ping + 5, 11)); }   // in pieces
        else CHECK(sendAll(fd, ping, sizeof ping));
        uint8_t reply[28] = {};
        CHECK(recvExact(fd, reply, sizeof reply));
        const uint8_t stock[28] = {0x82, 0x07, 0, 2, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0x20, 0x8b, 0x75, 0xf8, 0x3a, 0x63, 6, 0};
        CHECK(std::memcmp(reply, stock, sizeof stock) == 0);            // the bytes spyserver 2.0.1922 answers with, each time
    }
    SpyFrom stranger("127.0.0.2", server.port());                       // the one outside place is still free
    CHECK(stranger.control == 0);
    CHECK(httpExchange(server.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n").find("200 OK") != std::string::npos);
    close(fd);
}

TEST(aBannedAddressIsCutOffRefusedAndRemembered)
{
    const std::string cfg = "/tmp/oss_test_bans_" + std::to_string(getpid()) + ".conf";
    std::remove(cfg.c_str());
    const std::vector<std::string> args = {"--config", cfg, "--outside", "127.0.0.2", "--outside", "127.0.0.3"};
    auto post = [](uint16_t port, const std::string& body, const char* type = "application/json") {
        return httpExchange(port, "POST /api/bans HTTP/1.1\r\nHost: localhost\r\nContent-Type: " + std::string(type) +
                                  "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    };
    auto list = [](uint16_t port) { return httpExchange(port, "GET /api/bans HTTP/1.1\r\nHost: localhost\r\n\r\n"); };
    {
        ServerProcess server(args);
        SpyFrom there("127.0.0.2", server.port());
        CHECK(there.control == 0);
        CHECK(post(server.port(), "{\"ip\":\"127.0.0.2\",\"banned\":true}").find("{\"banned\":[\"127.0.0.2\"]}") != std::string::npos);
        CHECK(there.nextControl(1000) == -1);                           // cut off
        CHECK(SpyFrom("127.0.0.2", server.port()).control == -1);       // and refused
        CHECK(SpyFrom("127.0.0.3", server.port()).control == 0);        // another stranger is not
        CHECK(post(server.port(), "{\"ip\":\"127.0.0.1\",\"banned\":true}").find("400") != std::string::npos);     // home
        CHECK(post(server.port(), "{\"ip\":\"192.168.1.5\",\"banned\":true}").find("400") != std::string::npos);
        CHECK(post(server.port(), "{\"ip\":\"nonsense\",\"banned\":true}").find("400") != std::string::npos);
        CHECK(post(server.port(), "{\"ip\":\"8.8.8.8\",\"banned\":true}", "text/plain").find("400") != std::string::npos);
        CHECK(post(server.port(), "{\"ip\":\"8.8.8.8\"}").find("400") != std::string::npos);
    }
    {
        ServerProcess server(args);                                     // remembered
        CHECK(list(server.port()).find("{\"banned\":[\"127.0.0.2\"]}") != std::string::npos);
        CHECK(SpyFrom("127.0.0.2", server.port()).control == -1);
        CHECK(post(server.port(), "{\"ip\":\"127.0.0.2\",\"banned\":false}").find("{\"banned\":[]}") != std::string::npos);
        CHECK(SpyFrom("127.0.0.2", server.port()).control == 0);
    }
    ServerProcess all({"--outside", "127.0.0.1"});                      // strangers neither see the list nor change it
    CHECK(list(all.port()).find("403 Forbidden") != std::string::npos);
    CHECK(post(all.port(), "{\"ip\":\"8.8.8.8\",\"banned\":true}").find("403 Forbidden") != std::string::npos);
    std::remove(cfg.c_str());
}

TEST(aSpentDailyBudgetLeavesOnlyNarrowStreams)
{
    const std::string cfg = "/tmp/oss_test_budget_" + std::to_string(getpid()) + ".conf";
    for (const char* end : {"", ".usage"}) std::remove((cfg + end).c_str());
    const std::vector<std::string> args = {"--config", cfg, "--outside", "127.0.0.2", "--outside", "127.0.0.3"};
    auto post = [](uint16_t port, const std::string& body) {
        return httpExchange(port, "POST /api/usage HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " +
                                  std::to_string(body.size()) + "\r\n\r\n" + body);
    };
    auto usage = [](uint16_t port) { return httpExchange(port, "GET /api/usage HTTP/1.1\r\nHost: localhost\r\n\r\n"); };
    {
        ServerProcess server(args);
        CHECK(usage(server.port()).find("\"budget_samples\":2764800000,\"budget_free_rate\":48000") != std::string::npos);
        CHECK(post(server.port(), "{\"budget_samples\":\"-5\"}").find("400") != std::string::npos);
        CHECK(post(server.port(), "{\"budget_samples\":400000}").find("200 OK") != std::string::npos);
        {
            SpyFrom wide("127.0.0.2", server.port());
            CHECK(wide.minStage == 0);
            wide.set(0, 1); wide.set(100, 2); wide.set(102, 0); wide.set(1, 1);
            const auto [got, gone] = wide.listen(8);
            CHECK(gone);                                                // cut off when it is used up
            CHECK_MSG(got >= 4 * 400000 && got < 4 * 900000, "%zu bytes", got);
        }
        {
            SpyFrom back("127.0.0.2", server.port());
            CHECK(back.minStage == 4);                                  // 768 kS/s / 16 is what is left
            back.set(0, 1); back.set(100, 2); back.set(102, 4); back.set(1, 1);
            const auto [got, gone] = back.listen(5);
            CHECK(!gone && got > 4 * 48000 * 2);
        }
        {
            SpyFrom home("127.0.0.1", server.port());                   // no limit at home
            CHECK(home.minStage == 0);
            home.set(0, 1); home.set(100, 2); home.set(102, 0); home.set(1, 1);
            CHECK(!home.listen(5).second);
        }
        const std::string u = usage(server.port());
        CHECK(u.find("\"ip\":\"127.0.0.2\",\"name\":\"test\"") != std::string::npos && u.find("127.0.0.1") == std::string::npos);
    }
    {
        ServerProcess server(args);                                     // remembered
        CHECK(SpyFrom("127.0.0.2", server.port()).minStage == 4);
        CHECK(SpyFrom("127.0.0.3", server.port()).minStage == 0);       // each address has its own
        CHECK(post(server.port(), "{\"reset\":\"127.0.0.2\"}").find("\"counted\":0") != std::string::npos);
        CHECK(SpyFrom("127.0.0.2", server.port()).minStage == 0);
    }
    for (const char* end : {"", ".usage"}) std::remove((cfg + end).c_str());

    // OpenShannon always sends the full band: such a client is told, and then let go
    if (std::FILE* f = std::fopen(cfg.c_str(), "wb")) { std::fputs("budget_samples=400000\n", f); std::fclose(f); }
    ServerProcess all({"--config", cfg, "--outside", "127.0.0.1"});
    Session s;
    CHECK(s.open(all.port()));
    CHECK(s.start({}));
    CHECK(s.until([&] { return !s.notices.empty(); }, 5));
    CHECK(!s.notices.empty() && Session::get(s.notices.back(), "text").find("daily budget") != std::string::npos);
    Session later;
    CHECK(!later.open(all.port()));
    CHECK(usage(all.port()).find("403 Forbidden") != std::string::npos);
    for (const char* end : {"", ".usage"}) std::remove((cfg + end).c_str());
}

TEST(whatIsListenedToIsCountedAndRemembered)
{
    const std::string cfg = "/tmp/oss_test_listening_" + std::to_string(getpid()) + ".conf";
    const auto clean = [&] { for (const char* end : {"", ".usage", ".visitors", ".listening"}) std::remove((cfg + end).c_str()); };
    clean();
    const std::vector<std::string> args = {"--config", cfg, "--outside", "127.0.0.2"};
    auto heard = [](uint16_t port, const char* days) { return httpExchange(port, std::string("GET /api/listening/") + days + " HTTP/1.1\r\nHost: localhost\r\n\r\n"); };
    {
        ServerProcess server(args);
        CHECK(heard(server.port(), "7").find("{\"days\":7,\"recorded_days\":0,\"rows\":[]}") != std::string::npos);
        CHECK(heard(server.port(), "8").find("404") != std::string::npos);
        SpyFrom there("127.0.0.2", server.port());
        there.set(0, 1); there.set(100, 2); there.set(102, 4); there.set(101, 7150000); there.set(1, 1);
        there.listen(7);
        CHECK(heard(server.port(), "7").find("\"rows\":[]") != std::string::npos);        // not yet 10 seconds
        there.listen(8);
        const std::string state = httpExchange(server.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(state.find("\"tuned_hz\":7150000,\"in_band\":true,\"connected_sec\":1") != std::string::npos);
        const std::string h = heard(server.port(), "7");
        CHECK_MSG(h.find(",7150,48000,1,1") != std::string::npos && h.find("127.0.0") == std::string::npos, "%s", h.c_str());
    }
    {
        ServerProcess server(args);                                     // remembered
        CHECK(heard(server.port(), "90").find(",7150,48000,1,1") != std::string::npos);
    }
    clean();
    ServerProcess all({"--outside", "127.0.0.1"});                      // strangers do not see it
    CHECK(heard(all.port(), "7").find("403 Forbidden") != std::string::npos);
}

/// The page shows every time in one zone, so it gets them as seconds since 1970 and the hours of the chart in both.
TEST(timesAreSentSoThatThePageCanShowThemInAnyZone)
{
    const std::string cfg = "/tmp/oss_test_zone_" + std::to_string(getpid()) + ".conf", was = std::getenv("TZ") ? std::getenv("TZ") : "";
    setenv("TZ", "XYZ5", 1);                                            // five hours behind UTC all year
    const long today = long((std::time(nullptr) - 5 * 3600) / 86400);
    { std::ofstream f(cfg + ".listening"); f << today << " 20 7200 48000 1 60\n" << today << " 3 7100 48000 0 30\n"; }
    ServerProcess server({"--config", cfg});
    if (was.empty()) unsetenv("TZ"); else setenv("TZ", was.c_str(), 1);
    auto get = [&](const char* path) { return httpExchange(server.port(), std::string("GET ") + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n"); };
    const std::string h = get("/api/listening/7");
    CHECK_MSG(h.find("[[20,7200,48000,1,60,1],[3,7100,48000,0,30,8]]") != std::string::npos, "%s", h.c_str());
    Session s;
    CHECK(s.open(server.port()));
    const std::string state = get("/api/state");
    const size_t at = state.find("\"events\":[{\"time\":");
    CHECK_MSG(at != std::string::npos && std::abs(std::atoll(state.c_str() + at + 18) - (long long)std::time(nullptr)) <= 5, "%s", state.c_str());
    for (const char* end : {"", ".usage", ".visitors", ".listening"}) std::remove((cfg + end).c_str());
}

TEST(aConnectedClientFromOutsideHasALocation)
{
    const std::string db = "/tmp/oss_test_cities_" + std::to_string(getpid()) + ".mmdb";
    { std::ofstream f(db, std::ios::binary); f << cityFile(28, 6, 127); }
    ServerProcess server({"--outside", "127.0.0.2", "--locations", db});
    SpyFrom there("127.0.0.2", server.port()), home("127.0.0.1", server.port());
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    auto get = [&](const char* path) { return httpExchange(server.port(), std::string("GET ") + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n"); };
    const std::string s = get("/api/state"), where = "\"place\":\"Testville, Teststate, Testland\"";
    CHECK_MSG(s.find(where) != std::string::npos && s.find(where) == s.rfind(where), "%s", s.c_str());      // home has none
    CHECK(get("/api/visitors").find("\"lat\":-33.5000,\"lon\":151.2500,\"city\":\"Testville\"") != std::string::npos);
    std::remove(db.c_str());
}

TEST(visitorsFromOutsideAreListedAndRemembered)
{
    const std::string cfg = "/tmp/oss_test_visitors_" + std::to_string(getpid()) + ".conf";
    const auto clean = [&] { for (const char* end : {"", ".usage", ".visitors", ".listening"}) std::remove((cfg + end).c_str()); };
    clean();
    const std::vector<std::string> args = {"--config", cfg, "--outside", "127.0.0.2", "--outside", "127.0.0.3", "--locations", "/nonexistent"};
    auto list = [](uint16_t port) { return httpExchange(port, "GET /api/visitors HTTP/1.1\r\nHost: localhost\r\n\r\n"); };
    {
        ServerProcess server(args);
        CHECK(list(server.port()).find("{\"locations\":false,\"since\":") != std::string::npos && list(server.port()).find("\"visitors\":[]}") != std::string::npos);
        { SpyFrom a("127.0.0.2", server.port()); CHECK(a.control == 0); }
        { SpyFrom b("127.0.0.2", server.port()); CHECK(b.control == 0); }
        SpyFrom home("127.0.0.1", server.port());
        const std::string bans = "{\"ip\":\"127.0.0.3\",\"banned\":true}";
        httpExchange(server.port(), "POST /api/bans HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(bans.size()) + "\r\n\r\n" + bans);
        CHECK(SpyFrom("127.0.0.3", server.port()).control == -1);
        const std::string v = list(server.port());
        CHECK_MSG(v.find("\"ip\":\"127.0.0.2\",\"name\":\"test\",\"kind\":\"client\",\"count\":2,") != std::string::npos, "%s", v.c_str());
        CHECK(v.find("\"ip\":\"127.0.0.3\",\"name\":\"\",\"kind\":\"refused\",\"count\":1,") != std::string::npos);
        CHECK(v.find("127.0.0.1") == std::string::npos);
        CHECK(httpExchange(server.port(), "GET /world.txt HTTP/1.1\r\nHost: localhost\r\n\r\n").find("\r\n\r\nM") != std::string::npos);
    }
    {
        ServerProcess server(args);                                     // remembered
        CHECK(list(server.port()).find("\"kind\":\"client\",\"count\":2,") != std::string::npos);
    }
    clean();
    ServerProcess all({"--outside", "127.0.0.1"});                      // strangers do not see it
    CHECK(list(all.port()).find("403 Forbidden") != std::string::npos);
}

/// The numbers of the first tx_history in the state of the page, and its step.
static std::vector<double> trafficLine(uint16_t port, int& step)
{
    const std::string s = httpExchange(port, "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
    step = 0;
    if (const auto at = s.find("\"history_step_sec\":"); at != std::string::npos) step = std::atoi(s.c_str() + at + 19);
    std::vector<double> v;
    const auto from = s.find("\"tx_history\":[");
    if (from == std::string::npos) return v;
    for (const char* p = s.c_str() + from + 14; *p && *p != ']';) {
        char* end = nullptr;
        v.push_back(std::strtod(p, &end));
        if (end == p) break;
        p = *end == ',' ? end + 1 : end;
    }
    return v;
}

/// The line of the traffic graph may only move and grow: averages worked out anew at every look made it change shape.
TEST(theTrafficGraphKeepsItsPastAsItWas)
{
    ServerProcess server;
    SpyFrom c("127.0.0.1", server.port());
    c.set(0, 1); c.set(100, 2); c.set(1, 1);
    std::vector<double> before;
    int looks = 0, changed = 0;
    for (int i = 0; i < 44; i++) {
        if (i % 3 == 0) c.set(102, uint32_t(1 + i % 5));                 // another bandwidth, so that no two points are alike
        c.listen(0.5);
        int step = 0;
        const auto now = trafficLine(server.port(), step);
        CHECK_MSG(step == 5, "%d", step);
        if (now.size() < before.size() || !std::equal(before.begin(), before.end(), now.begin())) changed++;
        before = now;
        looks++;
    }
    CHECK_MSG(changed == 0, "%d of %d looks", changed, looks);
    CHECK_MSG(before.size() >= 3 && before.size() <= 6, "%zu points", before.size());
    CHECK(before.size() >= 2 && *std::max_element(before.begin(), before.end()) > 1.05 * *std::min_element(before.begin(), before.end()));
}

TEST(theLogIsKeptInAFileWithDatesAndGoesOnAfterARestart)
{
    char folder[] = "/tmp/oss-test-logs-XXXXXX";
    CHECK(mkdtemp(folder) != nullptr);
    const std::string path = std::string(folder) + "/deeper/server.log";
    auto text = [&] { std::ifstream f(path); return std::string(std::istreambuf_iterator<char>(f), {}); };
    std::string first;
    {
        ServerProcess server({"--log", path});
        CHECK(server.port() != 0);
        first = text();
        CHECK_MSG(server.log().find(first.substr(0, first.find('\n'))) != std::string::npos, "%s", server.log().c_str());       // the same lines in both places
    }
    int y = 0, zoneHours = 0;
    char sign = 0;
    CHECK_MSG(std::sscanf(first.c_str(), "%4d-%*2d-%*2d %*2d:%*2d:%*2d.%*3d %c%2d:%*2d info", &y, &sign, &zoneHours) == 3 && y >= 2026 && (sign == '+' || sign == '-'), "%s", first.c_str());
    CHECK(text().find(" stopping\n") != std::string::npos);
    { ServerProcess again({"--log", path}); CHECK(again.port() != 0); }
    CHECK(text().rfind(first, 0) == 0 && text().size() > 2 * first.size());
    { ServerProcess server({"--log", "/proc/nowhere/server.log"}); CHECK(server.port() != 0 && server.log().find("the log cannot be kept in") != std::string::npos); }
    std::remove(path.c_str());
    rmdir((std::string(folder) + "/deeper").c_str());
    rmdir(folder);
}

// ---- how Iq blocks are packed: what is on offer, what a client chooses -------------------------------------------

/// The one warning Notice since there were `before` of them says this.
static bool warned(const Session& s, size_t before, const std::string& text)
{
    return s.notices.size() == before + 1 && Session::get(s.notices.back(), "level") == "warning" && Session::get(s.notices.back(), "text") == text;
}
static std::string packing(const Session& s) { return Session::get(s.state, "iq_coder") + "+" + Session::get(s.state, "iq_wrap"); }

TEST(infoListsThePackingsOnOffer)
{
    {
        ServerProcess server;
        Session s;
        CHECK(s.open(server.port()));
        CHECK(Session::get(s.info, "iq_coders") == "rice,arith,arith2");
        CHECK(Session::get(s.info, "iq_lossy") == "none,pns");
        std::string wraps = "none";
        for (const auto& w : oss::systemPacking().wrappers) if (w.id != oss::WrapXz) wraps += std::string(",") + w.name;
        CHECK(Session::get(s.info, "iq_wraps") == wraps);
        CHECK(Session::get(s.info, "iq_wraps").find("xz") == std::string::npos);      // only an operator who asks offers xz
    }
#if defined(OSS_HAVE_ZSTD) && defined(OSS_HAVE_XZ)
    {
        ServerProcess server({"--iq-wraps", "none,zstd,xz"});
        Session s;
        CHECK(s.open(server.port()));
        CHECK(Session::get(s.info, "iq_wraps") == "none,zstd,xz");
    }
#endif
#ifdef OSS_HAVE_XZ
    {
        ServerProcess server({"--iq-wraps", "none,xz"});
        Session s;
        CHECK(s.open(server.port()));
        CHECK(Session::get(s.info, "iq_wraps") == "none,xz");
    }
#endif
    {
        ServerProcess server({"--iq-coders", "arith", "--iq-wraps", ""});      // rice and none are always there
        Session s;
        CHECK(s.open(server.port()));
        CHECK(Session::get(s.info, "iq_coders") == "rice,arith" && Session::get(s.info, "iq_wraps") == "none");
    }
}

TEST(aPackingTheServerDoesNotHaveStopsItAtStart)
{
    for (const char* option : {"--iq-coders", "--iq-wraps"}) {
        ServerProcess server({option, std::string(option) == "--iq-coders" ? "rice,bogus" : "none,bogus"});
        CHECK(server.port() == 0);
        CHECK(server.log().find(std::string(option) + ": bogus") != std::string::npos);
    }
}

TEST(aClientThatAsksForNothingGetsTodaysBlocks)
{
    ServerProcess server;
    Session s;
    CHECK(s.c.connect("127.0.0.1", server.port()));
    CHECK(s.c.send({{"name", "old"}, {"streaming", "1"}}));
    CHECK(s.until([&] { return s.blocks.size() >= 20; }, 6));
    CHECK(packing(s) == "rice+none");
    CHECK(s.notices.empty());
    for (const Block& b : s.blocks) CHECK(b.h.coder == oss::CoderRice && b.h.wrap == oss::WrapNone);
}

TEST(theServersDefaultCoderGoesOnlyToClientsThatListIt)
{
    ServerProcess server({"--iq-default-coder", "arith"});
    Session lists;
    CHECK(lists.hello(server.port(), {{"iq_coders", "rice,arith"}}));
    CHECK(lists.until([&] { return packing(lists) == "arith+none"; }, 3));      // listed and chose nothing: the default (a second State)
    CHECK(lists.start({}));
    CHECK(lists.until([&] { return lists.blocks.size() >= 10; }, 6));
    CHECK(std::any_of(lists.blocks.begin(), lists.blocks.end(), [](const Block& b) { return b.h.coder == oss::CoderArith; }));
    CHECK(lists.set({{"iq_coder", "rice"}}));                    // its own choice wins, and stays
    CHECK(packing(lists) == "rice+none");
    CHECK(lists.set({{"iq_coders", "rice,arith"}}));
    CHECK(packing(lists) == "rice+none");
    Session old;
    CHECK(old.c.connect("127.0.0.1", server.port()));
    CHECK(old.c.send({{"name", "old"}, {"streaming", "1"}}));
    CHECK(old.until([&] { return old.blocks.size() >= 10; }, 6));
    CHECK(packing(old) == "rice+none");                            // lists nothing: today's blocks
    for (const Block& b : old.blocks) CHECK(b.h.coder == oss::CoderRice);
    Session riceOnly;
    CHECK(riceOnly.hello(server.port(), {{"iq_coders", "rice"}}));
    CHECK(packing(riceOnly) == "rice+none");
    ServerProcess wrong({"--iq-default-coder", "lzw"});
    CHECK(wrong.port() == 0);
    CHECK(wrong.log().find("--iq-default-coder: lzw") != std::string::npos);
}

#ifdef OSS_HAVE_ZSTD
TEST(aClientGetsThePackingItChose)
{
    ServerProcess server;
    Session s;
    CHECK(s.hello(server.port(), {{"iq_coders", "rice,arith"}, {"iq_wraps", "none,zstd"}}));
    uint64_t caps = 0;
    CHECK(oss::parseHexCaps(Session::get(s.info, "caps"), caps) && (caps & oss::CapCodecV2));
    CHECK(packing(s) == "rice+none");                              // listing is not choosing
    CHECK(s.set({{"iq_coder", "arith"}, {"iq_wrap", "zstd"}}));
    CHECK(packing(s) == "arith+zstd");
    CHECK(s.notices.empty());
    CHECK(s.start({}));
    CHECK(s.until([&] { return s.blocks.size() >= 20; }, 6));
    for (const Block& b : s.blocks) CHECK(b.h.coder <= oss::CoderArith && b.h.wrap <= oss::WrapZstd);
    CHECK(std::any_of(s.blocks.begin(), s.blocks.end(), [](const Block& b) { return b.h.coder == oss::CoderArith; }));
    CHECK(std::find(s.order.begin(), s.order.end(), "bad iq") == s.order.end());
}

TEST(aChoiceNoLongerListedGoesBackToRiceAndNone)
{
    ServerProcess server;
    Session s;
    CHECK(s.hello(server.port(), {{"iq_coders", "rice, arith"}, {"iq_wraps", "zstd"}, {"iq_coder", "arith"}, {"iq_wrap", "zstd"}}));
    CHECK(s.set({}));
    CHECK(packing(s) == "arith+zstd");                             // chosen in the Hello itself
    CHECK(s.set({{"iq_wraps", "none"}}));
    CHECK(packing(s) == "arith+none");                             // each layer on its own
    CHECK(s.set({{"iq_coders", ""}}));
    CHECK(packing(s) == "rice+none");
    CHECK(s.notices.empty());
    CHECK(s.set({{"iq_coder", "rice"}, {"iq_wrap", "none"}}));     // acceptable without being listed
    CHECK(s.notices.empty());
}
#endif

TEST(aPackingNotListedOrNotOfferedIsRefused)
{
    {
        ServerProcess server;
        Session s;
        CHECK(s.hello(server.port(), {{"iq_coders", "rice"}}));
        const size_t states = s.states.size();
        CHECK(s.set({{"iq_coder", "arith"}}));
        CHECK(warned(s, 0, "iq_coder arith is not offered by this server or not listed by this client"));
        CHECK(s.states.size() == states && packing(s) == "rice+none");
    }
    {
        ServerProcess server({"--iq-wraps", "none"});
        Session s;
        CHECK(s.hello(server.port(), {{"iq_wraps", "none,zstd"}}));
        const size_t states = s.states.size();
        CHECK(s.set({{"iq_wrap", "zstd"}}));
        CHECK(warned(s, 0, "iq_wrap zstd is not offered by this server or not listed by this client"));
        CHECK(s.states.size() == states && packing(s) == "rice+none");
    }
}

TEST(aChosenNameMayHaveSpacesAndALongOneIsCutShortInTheWarning)
{
    ServerProcess server;
    Session s;
    CHECK(s.hello(server.port(), {{"iq_coders", "arith"}}));
    CHECK(s.set({{"iq_coder", " arith "}, {"iq_wrap", " none "}}));
    CHECK(packing(s) == "arith+none");
    CHECK(s.notices.empty());
    CHECK(s.set({{"iq_coder", "\x01" + std::string(1000, 'x')}}));
    CHECK(warned(s, 0, "iq_coder ?" + std::string(63, 'x') + " is not offered by this server or not listed by this client"));
    CHECK(packing(s) == "arith+none");
}

#ifdef OSS_HAVE_XZ
TEST(twoClientsWithDifferentPackingsGetTheSameSamples)
{
    ServerProcess server({"--iq-wraps", "none,xz"});
    Session a, b;
    CHECK(a.hello(server.port(), {}));
    CHECK(b.hello(server.port(), {{"iq_coders", "arith"}, {"iq_wraps", "xz"}, {"iq_coder", "arith"}, {"iq_wrap", "xz"}}));
    CHECK(b.set({}));
    CHECK(packing(a) == "rice+none" && packing(b) == "arith+xz");
    CHECK(a.start({{"rate", "192000"}}));
    CHECK(b.start({}));
    size_t common = 0;
    bool same = true;
    auto compare = [&] {
        common = 0;
        for (const Block& x : a.blocks)
            for (const Block& y : b.blocks)
                if (x.h.sampleIndex == y.h.sampleIndex && x.h.epoch == y.h.epoch) {
                    common++;
                    if (x.x != y.x) same = false;
                }
    };
    const auto end = steady_clock::now() + seconds(8);
    while (common < 20 && steady_clock::now() < end) {
        a.step(0.05);
        b.step(0.05);
        compare();
    }
    CHECK(common >= 20);
    CHECK(same);
    for (const Block& x : a.blocks) CHECK(x.h.coder == oss::CoderRice && x.h.wrap == oss::WrapNone);
    CHECK(std::any_of(b.blocks.begin(), b.blocks.end(), [](const Block& y) { return y.h.coder == oss::CoderArith; }));
    CHECK(std::find(b.order.begin(), b.order.end(), "bad iq") == b.order.end());
}
#endif

#if defined(OSS_HAVE_ZSTD) && defined(OSS_HAVE_XZ)
TEST(changingPackingWhileStreamingLosesNoBlock)
{
    ServerProcess server({"--iq-wraps", "none,zstd,xz"});
    Session s;
    CHECK(s.hello(server.port(), {{"iq_coders", "rice,arith"}, {"iq_wraps", "none,zstd,xz"}}));
    CHECK(s.start({{"rate", "192000"}}));
    const std::pair<const char*, const char*> choices[] = {{"arith", "zstd"}, {"rice", "xz"}, {"rice", "none"}};
    const auto from = steady_clock::now();
    size_t next = 0;
    while (steady_clock::now() - from < seconds(2)) {
        if (next < 3 && steady_clock::now() - from >= milliseconds(300 * (next + 1))) {
            CHECK(s.c.send({{"iq_coder", choices[next].first}, {"iq_wrap", choices[next].second}}));
            next++;
        }
        s.step(0.02);
    }
    CHECK(next == 3);
    CHECK(packing(s) == "rice+none");
    CHECK(s.blocks.size() >= 20);
    CHECK(std::any_of(s.blocks.begin(), s.blocks.end(), [](const Block& b) { return b.h.coder == oss::CoderArith; }));
    CHECK(std::find(s.order.begin(), s.order.end(), "bad iq") == s.order.end());
    CHECK(everySampleAccountedFor(s));
    CHECK(s.notices.empty());
    // from the State that announced the last choice, all blocks are in it, but for one that was already coded
    size_t before = 0, seen = 0;
    for (const auto& what : s.order) {
        if (what.rfind("state ", 0) == 0) before = seen;
        else if (what.rfind("iq ", 0) == 0) seen++;
    }
    CHECK(s.blocks.size() > before + 5);
    for (size_t i = before + 1; i < s.blocks.size(); i++) CHECK(s.blocks[i].h.coder == oss::CoderRice && s.blocks[i].h.wrap == oss::WrapNone);
}
#endif

TEST(arithWorksForFixedBitSamples)
{
    ServerProcess server;
    Session s;
    CHECK(s.hello(server.port(), {{"iq_coders", "arith"}, {"iq_coder", "arith"}}));
    CHECK(s.start({{"rate", "192000"}, {"quality", "bits:16"}}));
    CHECK(s.until([&] { return s.blocks.size() >= 10; }, 4));
    for (const Block& b : s.blocks) CHECK(b.h.codec == oss::CodecRice && b.h.coder == oss::CoderArith);
    bool whole = true;
    for (const Block& b : s.blocks)
        for (auto v : b.x) if (v.real() * 32768 != std::round(v.real() * 32768) || v.imag() * 32768 != std::round(v.imag() * 32768)) whole = false;
    CHECK(whole);
    CHECK(std::find(s.order.begin(), s.order.end(), "bad iq") == s.order.end());
}

#ifdef OSS_HAVE_ZSTD
TEST(statusShowsEachClientsPacking)
{
    ServerProcess server;
    Session s;
    CHECK(s.hello(server.port(), {{"iq_coders", "arith"}, {"iq_wraps", "zstd"}}));
    auto state = [&] { return httpExchange(server.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n"); };
    CHECK(state().find("\"packing\":\"rice\"") != std::string::npos);
    CHECK(s.set({{"iq_coder", "arith"}, {"iq_wrap", "zstd"}}));
    CHECK(state().find("\"packing\":\"arith+zstd\"") != std::string::npos);
}
#endif

/// Runs oss-cli and gives what it printed, on both outputs, and how it ended (-1: it did not end by itself).
static std::pair<int, std::string> ossCli(const std::string& arguments)
{
    const std::string command = std::string("'") + OSS_CLI_PATH + "' " + arguments + " 2>&1";
    std::FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) return {-1, ""};
    std::string text;
    char buffer[4096];
    for (size_t n; (n = std::fread(buffer, 1, sizeof buffer, pipe)) > 0;) text.append(buffer, n);
    const int status = pclose(pipe);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, text};
}

#ifdef OSS_HAVE_ZSTD
TEST(ossCliReportsThePackingTheServerConfirmed)
{
    ServerProcess server;
    const std::string where = "127.0.0.1:" + std::to_string(server.port());
    const auto [code, text] = ossCli(where + " --coder arith --wrap zstd --seconds 2 --quiet");
    CHECK(code == 0);
    CHECK(text.find(" packing=arith+zstd ") != std::string::npos);
    CHECK(text.find(" decode_ms=") != std::string::npos);
    const size_t blocks = text.find(" blocks=");
    CHECK(blocks != std::string::npos && std::atoi(text.c_str() + blocks + 8) > 0);
    CHECK(text.find("could not be decoded") == std::string::npos);
    CHECK(text.find("warning") == std::string::npos);
}
#endif

TEST(ossCliSaysWhenItsPackingWasRefused)
{
    ServerProcess server({"--iq-wraps", "none"});
    const std::string where = "127.0.0.1:" + std::to_string(server.port());
    const auto [code, text] = ossCli(where + " --wrap zstd --seconds 1 --quiet");
    CHECK(code == 0);
    CHECK(text.find("iq_wrap zstd is not offered") != std::string::npos);
    CHECK(text.find(" packing=rice+none ") != std::string::npos);     // what State says, not what was asked for
}

TEST(ossCliRefusesAPackingThereIsNoNameFor)
{
    for (const char* option : {"--coder", "--wrap", "--lossy"}) {
        const auto [code, text] = ossCli(std::string("127.0.0.1:1 ") + option + " bogus");
        CHECK(code == 2);
        CHECK(text.find(std::string(option) + " bogus") != std::string::npos);
    }
}

TEST(perClientQualityArith2AndPnsWorkTogether)
{
    ServerProcess server;
    Session a, b, c;
    CHECK(a.hello(server.port(), {{"name", "a"}, {"iq_coders", "rice,arith,arith2"}, {"iq_coder", "arith2"}}));
    CHECK(b.hello(server.port(), {{"name", "b"}, {"iq_coders", "rice,arith,arith2"}, {"iq_coder", "arith2"}, {"iq_quality", "floor:-3"}}));
    CHECK(c.hello(server.port(), {{"name", "c"}, {"iq_coders", "rice,arith,arith2"}, {"iq_coder", "arith2"}, {"iq_lossy", "none,pns"}, {"iq_rep", "pns"}}));
    CHECK(a.set({}) && b.set({}) && c.set({}));
    CHECK(Session::get(a.state, "iq_coder") == "arith2" && Session::get(a.state, "iq_rep") == "none");
    CHECK(Session::get(b.state, "iq_quality") == "floor:-3");
    CHECK(Session::get(c.state, "iq_rep") == "pns");

    CHECK(a.start({{"rate", "192000"}}));
    CHECK(b.start({}));
    CHECK(c.start({}));

    const auto deadline = steady_clock::now() + seconds(8);
    while ((a.blocks.size() < 5 || b.blocks.size() < 5 || c.blocks.size() < 5) && steady_clock::now() < deadline) {
        a.step(0.05);
        b.step(0.05);
        c.step(0.05);
    }
    CHECK(a.blocks.size() >= 5 && b.blocks.size() >= 5 && c.blocks.size() >= 5);
    CHECK(std::find(a.order.begin(), a.order.end(), "bad iq") == a.order.end());
    CHECK(std::find(b.order.begin(), b.order.end(), "bad iq") == b.order.end());
    CHECK(std::find(c.order.begin(), c.order.end(), "bad iq") == c.order.end());
    CHECK(std::any_of(a.blocks.begin(), a.blocks.end(), [](const Block& x) { return x.h.coder == oss::CoderArith2; }));
    CHECK(std::any_of(b.blocks.begin(), b.blocks.end(), [](const Block& x) { return x.h.coder == oss::CoderArith2; }));
    CHECK(std::any_of(c.blocks.begin(), c.blocks.end(), [](const Block& x) { return x.h.codec == oss::CodecPns && x.h.coder == oss::CoderArith2; }));
    // Per-client floor:-3 step should be coarser than radio-wide floor:6 step
    const auto& ba = a.blocks.back();
    const auto& bb = b.blocks.back();
    CHECK_MSG(bb.h.step > ba.h.step * 1.5f, "per-client floor:-3 step %.5f should be coarser than floor:6 step %.5f", bb.h.step, ba.h.step);
}
