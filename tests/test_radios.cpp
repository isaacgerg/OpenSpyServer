// SPDX-License-Identifier: AGPL-3.0-only
// The server with an Airspy HF+, an Airspy R2 and Mini, an RTL-SDR, an SDRplay RSP and an ADALM-PLUTO: the real program, with stand-ins
// for the radios' libraries (fake_airspyhf.cpp, fake_airspy.cpp, fake_rtlsdr.cpp, fake_sdrplay.cpp, fake_iio.cpp) that write down what they are told and hear one carrier.
#include "check.h"
#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <complex>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <oss/client.h>
#include "serverproc.h"

using namespace std::chrono;

/// The stand-in's log, and the orders given to it. Set before the server starts, which inherits it.
struct Radio {
    std::string log = "/tmp/oss-test-radio-" + std::to_string(getpid());
    Radio()
    {
        clear();
        setenv("FAKE_RADIO_LOG", log.c_str(), 1);
        setenv("OSS_AIRSPY_LIB", FAKE_AIRSPY, 1);
        setenv("OSS_RTLSDR_LIB", FAKE_RTLSDR, 1);
        setenv("OSS_SDRPLAY_LIB", FAKE_SDRPLAY, 1);
        setenv("OSS_IIO_LIB", FAKE_IIO, 1);
    }
    ~Radio() { clear(); }
    void clear() { std::remove(log.c_str()); for (const char* o : {"unplug", "busy", "gap", "count-all", "overload", "quiet", "no-open", "no-rate", "no-start", "no-quiet-tx"}) forget(o); }
    void order(const char* what) { std::ofstream(log + "." + what) << "\n"; }
    void forget(const char* what) { std::remove((log + "." + what).c_str()); }
    std::string said() const { std::ifstream f(log); std::stringstream s; s << f.rdbuf(); return s.str(); }
    bool says(const std::string& line, double seconds = 2) const
    {
        for (const auto end = steady_clock::now() + duration<double>(seconds); steady_clock::now() < end; std::this_thread::sleep_for(20ms))
            if (said().find(line) != std::string::npos) return true;
        return said().find(line) != std::string::npos;
    }
};

static std::string programFor(const std::string& kind) { return kind == "airspyhf" ? FAKE_HF_SERVER : OSS_SERVER_PATH; }

struct Listener {
    oss::Client c;
    oss::Fields info, state;
    std::string notices;
    size_t blocks = 0;
    uint64_t lost = 0;
    double bits = 0, stepSize = 0;               // of the last block: bits per sample, and the rounding step
    double carrier = 0;                        // the strength of the one at carrierHz in the last block
    double carrierHz = 0;

    static std::string get(const oss::Fields& f, const char* key) { auto* v = oss::find(f, key); return v ? *v : std::string(); }
    bool step(double timeout)
    {
        auto m = c.read(timeout);
        if (!m) return false;
        const std::string text(m->payload.begin(), m->payload.end());
        if (m->type == oss::Msg::Info) info = oss::parseFields(text);
        if (m->type == oss::Msg::Notice) notices += text + "\n";
        if (m->type == oss::Msg::State) state = oss::parseFields(text);
        if (m->type == oss::Msg::Iq) {
            oss::IqHeader h;
            std::vector<oss::cfloat> x;
            if (!oss::decodeIq(m->payload.data(), m->payload.size(), h, x)) return true;
            const double offset = carrierHz - std::atof(get(state, "centre_hz").c_str()), rate = std::atof(get(state, "rate").c_str());
            std::complex<double> sum = 0;
            for (size_t i = 0; i < x.size(); i++) sum += std::complex<double>(x[i]) * std::polar(1.0, -2 * M_PI * std::fmod(offset * double(i) / rate, 1.0));
            carrier = std::abs(sum) / double(x.size());
            bits = 8.0 * double(m->payload.size()) / double(x.size());
            stepSize = h.step;
            if (blocks) lost += h.lostBefore;
            blocks++;
        }
        return true;
    }
    template <class F> bool until(F done, double seconds)
    {
        for (const auto end = steady_clock::now() + duration<double>(seconds); !done();) {
            if (steady_clock::now() >= end) return false;
            step(0.1);
        }
        return true;
    }
    bool open(uint16_t port) { return c.connect("127.0.0.1", port) && c.send({{"name", "test"}}) && until([&] { return !info.empty() && !state.empty(); }, 3); }
    bool more(size_t n, double seconds = 4) { const size_t from = blocks; return until([&] { return blocks >= from + n; }, seconds); }
};

static std::string http(uint16_t port, const std::string& request)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    std::string reply;
    if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && send(fd, request.data(), request.size(), 0) == ssize_t(request.size())) {
        char b[4096];
        for (pollfd p{fd, POLLIN, 0}; poll(&p, 1, 3000) > 0;) { const ssize_t n = recv(fd, b, sizeof b, 0); if (n <= 0) break; reply.append(b, size_t(n)); }
    }
    close(fd);
    return reply;
}
static std::string page(uint16_t port) { return http(port, "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n"); }
static std::string post(uint16_t port, const char* path, const std::string& body)
{
    return http(port, std::string("POST ") + path + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
}

/// The twelve numbers a SpyServer client is told of the radio.
static std::vector<uint32_t> spyInfo(uint16_t port)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    std::vector<uint32_t> v;
    const uint32_t hello[4] = {0, 8, (2u << 24) | 1700u, 0x74736574u};
    if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && send(fd, hello, sizeof hello, 0) == ssize_t(sizeof hello)) {
        uint32_t m[5 + 12];
        size_t got = 0;
        for (pollfd p{fd, POLLIN, 0}; got < sizeof m && poll(&p, 1, 2000) > 0;) { const ssize_t n = recv(fd, reinterpret_cast<char*>(m) + got, sizeof m - got, 0); if (n <= 0) break; got += size_t(n); }
        if (got == sizeof m && (m[1] & 0xFFFF) == 0) v.assign(m + 5, m + 17);
    }
    close(fd);
    return v;
}

TEST(anRtlSdrIsHeardTunedAndSet)
{
    Radio radio;
    ServerProcess server({}, "rtlsdr");
    Listener l;
    l.carrierHz = 100.1e6;
    CHECK(l.open(server.port()));
    CHECK(Listener::get(l.info, "device") == "RTL-SDR" && Listener::get(l.info, "kind") == "rtlsdr" && Listener::get(l.info, "bits") == "8");
    CHECK_MSG(Listener::get(l.info, "att_db") == "0,9.4,28.9,40.6,49.6", "%s", Listener::get(l.info, "att_db").c_str());
    CHECK(Listener::get(l.info, "lna") == "0");
    CHECK(Listener::get(l.state, "centre_hz") == "100000000" && Listener::get(l.state, "rate") == "2048000");   // 7.2 MHz is not to be had
    l.c.send({{"streaming", "1"}});
    CHECK(l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.5) < 0.02, "%f", l.carrier);
    CHECK(radio.said().find("manual 0") != std::string::npos);                    // the AGC is on to begin with
    l.c.send({{"centre_hz", "99900000"}, {"agc", "0"}, {"att_db", "30"}});
    CHECK(radio.says("centre 99900000") && radio.says("manual 1\ngain 207"));
    CHECK(l.until([&] { return Listener::get(l.state, "centre_hz") == "99900000"; }, 3) && l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.5) < 0.02, "%f", l.carrier);
    CHECK(Listener::get(l.state, "att_db") == "28.9");
    l.c.send({{"rate", "1024000"}});
    CHECK(radio.says("rate 1024000"));
    CHECK(l.until([&] { return Listener::get(l.state, "rate") == "1024000"; }, 3) && l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.5) < 0.02, "%f", l.carrier);
    CHECK(radio.said().find("direct") == std::string::npos);
    const std::string s = page(server.port());
    CHECK(s.find("\"att_steps\":[0.0,9.4,28.9,40.6,49.6]") != std::string::npos && s.find("\"has_lna\":false") != std::string::npos);
    const auto spy = spyInfo(server.port());
    CHECK(spy.size() == 12 && spy[0] == 3 && spy[2] == 1024000 && spy[5] == 5 && spy[7] == 24000000 && spy[9] == 8);
    l.c.send({{"streaming", "0"}});
    CHECK(radio.says("close\n"));
}

TEST(theRightRtlSdrIsTakenAndABusyOnePassedOver)
{
    Radio radio;
    {
        ServerProcess server({"--serial", "77771111", "--centre", "7200000"}, "rtlsdr");
        Listener l;
        l.carrierHz = 7.1e6;
        CHECK(l.open(server.port()));
        CHECK(Listener::get(l.info, "serial").empty() && server.log().find(std::string("serial ") + "77771111") != std::string::npos && Listener::get(l.info, "min_hz") == "500000");
        l.c.send({{"streaming", "1"}});
        CHECK(l.more(20));
        CHECK_MSG(std::abs(l.carrier - 0.5) < 0.02, "%f", l.carrier);             // HF, through the other input
        CHECK(radio.said().find("direct 2") != std::string::npos);
        l.carrierHz = 100.1e6;
        l.c.send({{"centre_hz", "100000000"}});
        CHECK(radio.says("direct 0") && l.until([&] { return Listener::get(l.state, "centre_hz") == "100000000"; }, 3) && l.more(20));
        CHECK_MSG(std::abs(l.carrier - 0.5) < 0.02, "%f", l.carrier);
    }
    radio.order("busy");
    {
        ServerProcess server({}, "rtlsdr");
        CHECK(server.log().find("serial 77771111") != std::string::npos);
    }
    ServerProcess none({"--serial", "12345678"}, "rtlsdr");
    CHECK_MSG(none.log().find("no RTL-SDR has the serial number 12345678") != std::string::npos, "%s", none.log().c_str());
}

TEST(anHfPlusIsHeardTunedAndSet)
{
    Radio radio;
    ServerProcess server({"--serial", "AAAABBBBCCCCDDDD"}, "airspyhf", FAKE_HF_SERVER);
    Listener l;
    l.carrierHz = 7.1e6;
    CHECK(l.open(server.port()));
    CHECK(Listener::get(l.info, "device") == "Airspy HF+" && Listener::get(l.info, "serial").empty() && server.log().find(std::string("serial ") + "AAAABBBBCCCCDDDD") != std::string::npos);
    CHECK(Listener::get(l.info, "rates") == "192000,384000,768000,912000" && Listener::get(l.info, "att_db") == "0,6,12,18,24,30,36,42,48");
    CHECK(Listener::get(l.info, "library") == "libairspyhf 1.8.1" && Listener::get(l.info, "firmware") == "R5.0.0-CD");
    l.c.send({{"streaming", "1"}});
    CHECK(l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
    CHECK_MSG(radio.said().find("centre 7200000\nagc 1\natt 0\nlna 0\nrate 768000\nstart") != std::string::npos, "%s", radio.said().c_str());
    l.c.send({{"centre_hz", "7000000"}, {"agc", "0"}, {"att_db", "17"}, {"lna", "1"}});
    CHECK_MSG(radio.says("centre 7000000\nagc 0\natt 3\nlna 1"), "%s", radio.said().c_str());
    CHECK(l.until([&] { return Listener::get(l.state, "centre_hz") == "7000000"; }, 3) && l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
    CHECK(l.lost == 0);
    radio.order("gap");
    CHECK_MSG(l.until([&] { return l.lost > 0; }, 3) && l.more(10) && l.lost == 500, "%llu", (unsigned long long)l.lost);
    l.c.send({{"streaming", "0"}});
    CHECK(radio.says("stop\nclose"));
    ServerProcess none({"--serial", "1234"}, "airspyhf", FAKE_HF_SERVER);
    CHECK(none.log().find("no Airspy HF+ could be opened") != std::string::npos);
}

TEST(anAirspyR2IsHeardTunedAndSet)
{
    Radio radio;
    ServerProcess server({}, "airspy");
    Listener l;
    l.carrierHz = 100.1e6;
    CHECK(l.open(server.port()));
    CHECK(Listener::get(l.info, "device") == "Airspy R2" && Listener::get(l.info, "kind") == "airspy" && Listener::get(l.info, "bits") == "12");
    CHECK(Listener::get(l.info, "serial").empty() && server.log().find(std::string("serial ") + "1234567800000001") != std::string::npos && Listener::get(l.info, "library") == "libairspy 1.0.11");
    CHECK(Listener::get(l.info, "firmware").rfind("AirSpy NOS v1.0.0", 0) == 0);
    CHECK_MSG(Listener::get(l.info, "rates") == "2500000,10000000", "%s", Listener::get(l.info, "rates").c_str());
    CHECK(Listener::get(l.info, "min_hz") == "24000000" && Listener::get(l.info, "max_hz") == "1800000000");
    CHECK(Listener::get(l.info, "lna") == "0" && Listener::get(l.info, "agc") == "1");
    CHECK(Listener::get(l.state, "centre_hz") == "100000000" && Listener::get(l.state, "rate") == "2500000");
    l.c.send({{"streaming", "1"}});
    CHECK(l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
    // Complex samples, then the rate by its place in the radio's list, the tuning and the gain, before the stream.
    CHECK_MSG(radio.said().find("sample-type 0\nrate 2500000\ncentre 100000000\nlna-agc 1\nmixer-agc 1\nstart") != std::string::npos, "%s", radio.said().c_str());
    l.c.send({{"centre_hz", "99900000"}, {"agc", "0"}, {"att_db", "5"}});
    CHECK_MSG(radio.says("centre 99900000") && radio.says("linearity 16"), "%s", radio.said().c_str());
    CHECK(l.until([&] { return Listener::get(l.state, "centre_hz") == "99900000"; }, 3) && l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
    CHECK(Listener::get(l.state, "att_db") == "5" && l.lost == 0);
    radio.order("gap");
    CHECK_MSG(l.until([&] { return l.lost > 0; }, 3) && l.more(10) && l.lost == 500, "%llu", (unsigned long long)l.lost);
    const std::string s = page(server.port());
    CHECK(s.find("\"has_lna\":false") != std::string::npos);
    const auto spy = spyInfo(server.port());
    CHECK_MSG(spy.size() == 12 && spy[0] == 1 && spy[2] == 2500000 && spy[5] == 22 && spy[7] == 24000000 && spy[8] == 1800000000 && spy[9] == 12,
              "%zu %u %u %u %u %u %u", spy.size(), spy.empty() ? 0 : spy[0], spy.empty() ? 0 : spy[2], spy.empty() ? 0 : spy[5],
              spy.empty() ? 0 : spy[7], spy.empty() ? 0 : spy[8], spy.empty() ? 0 : spy[9]);
    CHECK(post(server.port(), "/api/directory", "{\"directory_enabled\":true}").find("400") != std::string::npos);
    l.c.send({{"streaming", "0"}});
    CHECK(radio.says("stop\nclose"));
}

TEST(theRightAirspyIsTakenAndABusyOnePassedOver)
{
    Radio radio;
    {
        ServerProcess server({"--serial", "89ABCDEF00000002"}, "airspy");
        Listener l;
        l.carrierHz = 100.1e6;
        CHECK(l.open(server.port()));
        CHECK(Listener::get(l.info, "device") == "Airspy Mini" && Listener::get(l.info, "serial").empty() && server.log().find(std::string("serial ") + "89ABCDEF00000002") != std::string::npos);
        CHECK_MSG(Listener::get(l.info, "rates") == "3000000,6000000", "%s", Listener::get(l.info, "rates").c_str());
        CHECK(Listener::get(l.state, "rate") == "3000000");                       // it has no 2.5 MS/s
        l.c.send({{"streaming", "1"}});
        CHECK(l.more(20));
        CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
        CHECK(radio.said().find("rate 3000000") != std::string::npos);
    }
    radio.order("busy");
    {
        ServerProcess server({}, "airspy");
        CHECK_MSG(server.log().find("Airspy Mini, serial 89ABCDEF00000002") != std::string::npos, "%s", server.log().c_str());
    }
    radio.forget("busy");
    ServerProcess none({"--serial", "1234"}, "airspy");
    CHECK_MSG(none.log().find("no Airspy has the serial number 0000000000001234") != std::string::npos, "%s", none.log().c_str());
    radio.order("unplug");
    ServerProcess unplugged({}, "airspy");
    CHECK(unplugged.log().find("no Airspy R2 or Mini is plugged in") != std::string::npos);
}

/// A step that fails is told to the listener, the server lives on, and the stream begins once the radio works.
TEST(aRadioThatFailsIsReportedAndTriedAgain)
{
    const std::vector<std::pair<const char*, const char*>> cases = {
        {"airspyhf", "no-open"}, {"airspyhf", "no-rate"}, {"airspyhf", "no-start"},
        {"airspy", "no-open"}, {"airspy", "no-rate"}, {"airspy", "no-start"},
        {"rtlsdr", "no-open"}, {"rtlsdr", "no-rate"}, {"rtlsdr", "no-start"}, {"rsp", "no-open"}, {"rsp", "no-start"},
        {"pluto", "no-open"}, {"pluto", "no-rate"}, {"pluto", "no-start"}, {"pluto", "no-quiet-tx"}};
    for (const auto& [kind, order] : cases) {
        Radio radio;
        ServerProcess server({}, kind, programFor(kind));
        Listener l;
        CHECK(l.open(server.port()));
        radio.order(order);
        l.c.send({{"streaming", "1"}});
        CHECK_MSG(l.until([&] { return l.notices.find("the radio could not be started") != std::string::npos; }, 4), "%s %s: %s", kind, order, l.notices.c_str());
        CHECK_MSG(l.blocks == 0 && server.alive(), "%s %s", kind, order);
        radio.forget(order);
        CHECK_MSG(l.more(10, 6), "%s %s", kind, order);
    }
}

TEST(anUnpluggedRadioIsFoundAgain)
{
    for (const char* kind : {"airspyhf", "airspy", "rtlsdr", "rsp", "pluto"}) {
        Radio radio;
        ServerProcess server({}, kind, programFor(kind));
        Listener l;
        CHECK(l.open(server.port()));
        l.c.send({{"streaming", "1"}});
        CHECK(l.more(10));
        radio.order("unplug");
        CHECK_MSG(radio.says(std::string(kind) == "rsp" ? "release" : "close", 3), "%s", radio.said().c_str());
        l.until([] { return false; }, 0.5);
        const size_t before = l.blocks;
        l.until([] { return false; }, 0.5);
        CHECK(l.blocks == before && server.alive());
        radio.forget("unplug");
        CHECK(l.more(20, 6));
        CHECK(server.log().find("the radio stopped by itself") != std::string::npos);
    }
}

TEST(anRspIsHeardTunedAndSet)
{
    Radio radio;
    ServerProcess server({}, "rsp");
    Listener l;
    l.carrierHz = 7.1e6;
    CHECK(l.open(server.port()));
    CHECK(Listener::get(l.info, "device") == "SDRplay RSP1A" && Listener::get(l.info, "serial").empty() && server.log().find(std::string("serial ") + "1811000001") != std::string::npos && Listener::get(l.info, "bits") == "14");
    l.c.send({{"streaming", "1"}});
    CHECK(l.more(20));
    CHECK_MSG(radio.says("init fs=2000000 dec=1 bw=1536 centre=7200000 gr=") && radio.says("lna=3 agc=2"), "%s", radio.said().c_str());
    CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
    l.c.send({{"centre_hz", "7000000"}, {"agc", "0"}, {"att_db", "12"}, {"lna", "1"}});
    CHECK_MSG(radio.says("centre=7000000 gr=32 lna=0 agc=0"), "%s", radio.said().c_str());
    CHECK(l.until([&] { return Listener::get(l.state, "centre_hz") == "7000000"; }, 3) && l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
    CHECK(l.lost == 0);
    radio.order("overload");
    CHECK(radio.says("update 04000000"));                                         // the message was acknowledged
    const auto spy = spyInfo(server.port());
    CHECK(spy.size() == 12 && spy[0] == 2 && spy[2] == 2000000 && spy[5] == 14 && spy[8] == 2000000000 && spy[9] == 14);
    // Airspy's directory has no such radio.
    CHECK(post(server.port(), "/api/directory", "{\"directory_enabled\":true}").find("400") != std::string::npos);
    CHECK(post(server.port(), "/api/directory", "{\"directory_enabled\":false,\"directory_outside_max\":2}").find("200 OK") != std::string::npos);
    l.c.send({{"streaming", "0"}});
    CHECK(radio.says("uninit\nrelease"));
}

TEST(aPlutoIsHeardTunedAndSet)
{
    Radio radio;
    ServerProcess server({}, "pluto");
    Listener l;
    l.carrierHz = 400.1e6;
    CHECK(l.open(server.port()));
    CHECK(Listener::get(l.info, "device") == "ADALM-PLUTO" && Listener::get(l.info, "kind") == "pluto" && Listener::get(l.info, "bits") == "12");
    CHECK(Listener::get(l.info, "serial").empty() && server.log().find(std::string("serial ") + "1044730000000001") != std::string::npos && Listener::get(l.info, "firmware") == "v0.34");
    CHECK(Listener::get(l.info, "min_hz") == "325000000" && Listener::get(l.info, "max_hz") == "3800000000");
    CHECK(Listener::get(l.state, "centre_hz") == "325000000" && Listener::get(l.state, "rate") == "2000000");
    l.c.send({{"centre_hz", "400000000"}, {"streaming", "1"}});
    CHECK(l.until([&] { return Listener::get(l.state, "centre_hz") == "400000000"; }, 3) && l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
    // The transmitter is off before anything else is done, and below 2.08 MS/s the converter runs eight times as fast.
    CHECK_MSG(radio.said().find("open usb:1.2.5\ntx-lo powerdown 1") == 0, "%s", radio.said().c_str());
    CHECK_MSG(radio.said().find("rx sampling_frequency 16000000\ni sampling_frequency 2000000\nrx rf_bandwidth 1600000") != std::string::npos, "%s", radio.said().c_str());
    CHECK(radio.said().find("rx gain_control_mode slow_attack") != std::string::npos);
    l.c.send({{"centre_hz", "399900000"}, {"agc", "0"}, {"att_db", "30"}});
    CHECK_MSG(radio.says("rx-lo frequency 399900000") && radio.says("rx gain_control_mode manual\nrx hardwaregain 43"), "%s", radio.said().c_str());
    CHECK(l.until([&] { return Listener::get(l.state, "centre_hz") == "399900000"; }, 3) && l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
    CHECK(l.lost == 0);
    radio.order("gap");                                                           // 0.2 s, which it does not say
    CHECK_MSG(l.until([&] { return l.lost > 0; }, 5) && l.more(10) && l.lost > 390000 && l.lost < 410000, "%llu", (unsigned long long)l.lost);
    l.c.send({{"centre_hz", "2400000000"}});
    CHECK_MSG(radio.says("rx hardwaregain 41"), "%s", radio.said().c_str());      // its highest gain is 2 dB lower there
    l.c.send({{"rate", "4000000"}, {"centre_hz", "400000000"}});
    CHECK(radio.says("rx sampling_frequency 4000000\ni sampling_frequency 4000000"));
    CHECK(l.until([&] { return Listener::get(l.state, "rate") == "4000000" && Listener::get(l.state, "centre_hz") == "400000000"; }, 3) && l.more(20));
    CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
    const auto spy = spyInfo(server.port());
    CHECK(spy.size() == 12 && spy[0] == 2 && spy[2] == 4000000 && spy[7] == 325000000 && spy[8] == 3800000000 && spy[9] == 12);
    CHECK(post(server.port(), "/api/directory", "{\"directory_enabled\":true}").find("400") != std::string::npos);
    l.c.send({{"streaming", "0"}});
    CHECK(radio.says("end\nclose"));
    CHECK(ServerProcess({"--serial", "1044730000000002"}, "pluto").log().find("serial 1044730000000002") != std::string::npos);
    CHECK(ServerProcess({"--serial", "1234"}, "pluto").log().find("no Pluto has the serial number 1234") != std::string::npos);
}

TEST(samplesAnRspLosesAreCountedAtEveryRate)
{
    for (const bool countAll : {false, true})
        for (const char* rate : {"2000000", "500000"}) {
            Radio radio;
            if (countAll) radio.order("count-all");
            ServerProcess server({"--rate", rate, "--serial", "2003000002"}, "rsp");
            Listener l;
            l.carrierHz = 7.1e6;
            CHECK(l.open(server.port()));
            CHECK(Listener::get(l.info, "device") == "SDRplay RSPdx");
            l.c.send({{"streaming", "1"}});
            CHECK(l.more(30));
            CHECK_MSG(l.lost == 0, "%d, rate %s: %llu", countAll, rate, (unsigned long long)l.lost);
            CHECK_MSG(std::abs(l.carrier - 0.25) < 0.01, "%f", l.carrier);
            radio.order("gap");
            CHECK_MSG(l.until([&] { return l.lost > 0; }, 3) && l.more(10) && l.lost == 500, "%d, rate %s: %llu", countAll, rate, (unsigned long long)l.lost);
        }
}

/// With no noise to measure, the rounding once went on to 23 bits: 38 bits per sample for an 8-bit radio.
TEST(roundingIsNeverFinerThanTheRadio)
{
    for (const char* kind : {"rtlsdr", "rsp", "pluto", "airspy"}) {
        Radio radio;
        radio.order("quiet");
        ServerProcess server({}, kind);
        Listener l;
        CHECK(l.open(server.port()));
        l.c.send({{"streaming", "1"}});
        CHECK(l.more(60));
        const bool rtl = std::string(kind) == "rtlsdr";
        const bool pluto = std::string(kind) == "pluto" || std::string(kind) == "airspy";   // both 12-bit
        CHECK_MSG(l.stepSize >= (rtl ? 1 / 511.0 : pluto ? 1 / 8193.0 : 1 / 65537.0), "%s: %g", kind, l.stepSize);
        CHECK_MSG(l.bits < (rtl ? 21 : pluto ? 28 : 33), "%s: %.1f bits", kind, l.bits);
    }
}

TEST(aMissingLibraryOrAnUnknownRadioIsSaidPlainly)
{
    Radio radio;
    setenv("OSS_AIRSPY_LIB", "/nonexistent", 1);
    setenv("OSS_RTLSDR_LIB", "/nonexistent", 1);
    setenv("OSS_SDRPLAY_LIB", "/nonexistent", 1);
    setenv("OSS_IIO_LIB", "/nonexistent", 1);
    CHECK(ServerProcess({}, "airspy").log().find("libairspy is not installed") != std::string::npos);
    CHECK(ServerProcess({}, "pluto").log().find("libiio is not installed") != std::string::npos);
    CHECK(ServerProcess({}, "rtlsdr").log().find("librtlsdr is not installed") != std::string::npos);
    CHECK(ServerProcess({}, "rsp").log().find("the SDRplay API is not installed") != std::string::npos);
    ServerProcess unknown({}, "hackrf");
    CHECK(unknown.port() == 0 && unknown.log().find("--device is airspyhf, airspy, rtlsdr, rsp, pluto or sim, not hackrf") != std::string::npos);
}
