// SPDX-License-Identifier: AGPL-3.0-only
// What a stranger, or a web page open in the owner's browser, can try against the server. 127.0.0.2 and up stand for
// strangers (--outside), 127.0.0.1 for the home network. Run it on a build with -DOSS_SANITIZE=ON as well: there any
// memory error ends the server, and the test fails.
#include "check.h"
#include "serverproc.h"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <netinet/in.h>
#include <poll.h>
#include <random>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

const std::vector<std::string> Strangers = {"--outside", "127.0.0.2", "--outside", "127.0.0.3"};

std::vector<std::string> with(std::vector<std::string> a, const std::vector<std::string>& b) { a.insert(a.end(), b.begin(), b.end()); return a; }

struct Peer {
    int fd = -1;
    Peer(uint16_t port, const char* from = "127.0.0.1", int receiveBuffer = 0)
    {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (receiveBuffer) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receiveBuffer, sizeof receiveBuffer);
        const timeval patience{3, 0};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof patience);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, from, &a.sin_addr);
        bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(port);
        if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { close(fd); fd = -1; }
    }
    Peer(Peer&& o) noexcept : fd(o.fd) { o.fd = -1; }
    Peer(const Peer&) = delete;
    ~Peer() { if (fd >= 0) close(fd); }

    bool send(const std::string& s) const
    {
        for (size_t at = 0; at < s.size();) {
            const ssize_t n = ::send(fd, s.data() + at, s.size() - at, MSG_NOSIGNAL);
            if (n <= 0) return false;
            at += size_t(n);
        }
        return true;
    }
    /// What comes until so much has come, the time is up or the server hangs up.
    std::string read(double seconds, size_t atMost = SIZE_MAX, bool* closed = nullptr) const
    {
        std::string got;
        const auto end = Clock::now() + std::chrono::duration<double>(seconds);
        if (closed) *closed = false;
        while (got.size() < atMost && Clock::now() < end) {
            pollfd p{fd, POLLIN, 0};
            if (poll(&p, 1, 50) <= 0) continue;
            char b[65536];
            const ssize_t n = recv(fd, b, std::min(sizeof b, atMost - got.size()), 0);
            if (n <= 0) { if (closed) *closed = true; break; }
            got.append(b, size_t(n));
        }
        return got;
    }
};

std::string le(uint32_t v) { return {char(v), char(v >> 8), char(v >> 16), char(v >> 24)}; }
std::string command(uint32_t cmd, const std::string& body) { return le(cmd) + le(uint32_t(body.size())) + body; }
std::string hello(const std::string& name = "test") { return command(0, le((2u << 24) | 1922u) + name); }
std::string set(uint32_t setting, uint32_t value) { return command(2, le(setting) + le(value)); }
std::string ossMessage(char type, const std::string& body) { return std::string("OS") + type + '\0' + le(uint32_t(body.size())) + body; }
constexpr char OssSet = 0x10, OssHello = 0x11, OssPing = 0x12;

std::string http(uint16_t port, const std::string& request, const char* from = "127.0.0.1", double seconds = 3)
{
    Peer p(port, from);
    p.send(request);
    return p.read(seconds);
}
std::string get(const std::string& path, const std::string& headers = "Host: localhost\r\n") { return "GET " + path + " HTTP/1.1\r\n" + headers + "\r\n"; }
std::string post(const std::string& path, const std::string& body, const std::string& headers)
{
    return "POST " + path + " HTTP/1.1\r\n" + headers + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}
bool has(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }

/// The server still runs, and someone at home gets the page and a place, soon.
bool serves(const ServerProcess& s, double seconds = 3)
{
    if (!s.alive() || !has(http(s.port(), get("/api/state"), "127.0.0.1", seconds), "200 OK")) return false;
    Peer p(s.port());
    p.send(hello());
    return p.read(seconds, 20).size() == 20;
}

} // namespace

// ------------------------------------------------------------------------------------------------ memory and processor

TEST(repliesThatAreNeverReadDoNotFillTheMemory)
{
    {
        ServerProcess server(Strangers);
        const double before = server.memory();
        Peer spy(server.port(), "127.0.0.2", 4096);
        spy.send(hello());
        std::string asks;
        for (int i = 0; i < 2000; i++) asks += command(1, le(0));            // 12 bytes that ask for 60
        int sent = 0;
        while (sent < 1500 && server.memory() - before < 60 && spy.send(asks)) { sent++; std::this_thread::sleep_for(8ms); }
        std::printf("    %d x 2000 questions sent, %.0f MB more in use\n", sent, server.memory() - before);
        CHECK_MSG(server.memory() - before < 40, "%.0f MB more", server.memory() - before);
    }
    {
        ServerProcess server(Strangers);
        const double before = server.memory();
        Peer oss(server.port(), "127.0.0.3", 4096);
        oss.send(ossMessage(OssHello, "name=x\nproto_min=1\nproto_max=2\ncaps=0x3\n"));
        const std::string ping = ossMessage(OssPing, std::string(30000, 'x'));
        int sent = 0;                                                    // slowly enough to stay under the input limit
        while (sent < 1500 && server.memory() - before < 60 && oss.send(ping)) { sent++; std::this_thread::sleep_for(15ms); }
        std::printf("    %d pings of 30 kB sent, %.0f MB more in use\n", sent, server.memory() - before);
        CHECK_MSG(server.memory() - before < 40, "%.0f MB more", server.memory() - before);
        CHECK(has(server.log(), "does not read what it is sent"));
        CHECK(serves(server));
    }
}

TEST(silentConnectionsDoNotShutOthersOut)
{
    ServerProcess server(Strangers);
    const rlimit few{256, 256};
    prlimit(server.pid(), RLIMIT_NOFILE, &few, nullptr);
    std::atomic<bool> stop{false};
    std::thread crowd([&] {                                               // whoever is hung up on comes straight back
        std::vector<int> fds;
        while (!stop) {
            for (size_t i = 0; i < fds.size();) {
                char b;
                const ssize_t n = recv(fds[i], &b, 1, MSG_DONTWAIT);
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != ENOTCONN)) { close(fds[i]); fds[i] = fds.back(); fds.pop_back(); } else i++;
            }
            for (int k = 0; k < 20 && fds.size() < 600; k++) {
                const int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
                sockaddr_in a{};
                a.sin_family = AF_INET;
                inet_pton(AF_INET, "127.0.0.2", &a.sin_addr);
                bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
                a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                a.sin_port = htons(server.port());
                connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
                fds.push_back(fd);
            }
            std::this_thread::sleep_for(5ms);
        }
        for (int fd : fds) close(fd);
    });
    std::this_thread::sleep_for(2s);
    const double cpu = server.cpu();
    std::this_thread::sleep_for(2s);
    CHECK_MSG(server.cpu() - cpu < 1.0, "%.1f s of processor time in 2 s", server.cpu() - cpu);
    int served = 0;
    for (int i = 0; i < 5; i++) served += serves(server, 2);
    CHECK_MSG(served == 5, "%d of 5 tries from home got in", served);
    stop = true;
    crowd.join();
    CHECK(server.alive());
}

/// How many ClientSync messages are in what a client was sent.
static int syncs(const std::string& s)
{
    auto u32 = [&](size_t at) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | uint8_t(s[at + size_t(i)]); return v; };
    int n = 0;
    for (size_t at = 0; at + 20 <= s.size(); at += 20 + u32(at + 16)) if ((u32(at + 4) & 0xffff) == 1) n++;
    return n;
}

TEST(theSameRequestAgainGetsNoSecondAnswer)
{
    ServerProcess server(Strangers);                                     // strangers may not tune the radio
    Peer p(server.port(), "127.0.0.2");
    p.send(hello());
    CHECK(syncs(p.read(0.5)) == 1);
    for (uint32_t setting : {101u, 201u, 102u, 2u}) {
        const uint32_t v = setting > 100 && setting != 102 ? 7016100 : 3;
        p.send(set(setting, v));
        CHECK_MSG(syncs(p.read(0.3)) == 1, "setting %u", setting);       // the first is answered, also when it is refused
        p.send(set(setting, v) + set(setting, v) + set(setting, v));
        CHECK_MSG(syncs(p.read(0.3)) == 0, "setting %u", setting);
    }
    p.send(set(101, 7016050));
    CHECK(syncs(p.read(0.3)) == 1);                                      // another frequency is news
    p.send(command(1, le(101)) + command(1, le(101)));
    CHECK(syncs(p.read(0.3)) == 2);                                      // and a question always gets its answer
    // A client that sends its frequency again on every answer stays connected.
    Peer echo(server.port(), "127.0.0.1");
    echo.send(hello() + set(101, 7016100));
    bool closed = false;
    int answers = 0;
    for (int i = 0; i < 100 && !closed; i++) {
        const int n = syncs(echo.read(0.02, SIZE_MAX, &closed));
        answers += n;
        for (int k = 0; k < 3 * n; k++) echo.send(set(101, 7016100));
    }
    CHECK(!closed);
    CHECK_MSG(answers < 10, "%d answers", answers);
}

TEST(whoeverFloodsWaitsBeforeComingBack)
{
    ServerProcess server(Strangers);
    std::string turns;
    for (uint32_t i = 0; i < 1000; i++) turns += set(101, 7000000 + i);
    auto cutOff = [&](const char* from) {
        Peer p(server.port(), from);
        p.send(hello("flood"));
        bool closed = false;
        for (int i = 0; i < 100 && !closed; i++) { if (!p.send(turns)) closed = true; else p.read(0.02, SIZE_MAX, &closed); }
        return closed;
    };
    auto welcome = [&](const char* from) { Peer p(server.port(), from); p.send(hello()); return p.read(1, 20).size() == 20; };
    CHECK(cutOff("127.0.0.2"));
    std::this_thread::sleep_for(200ms);
    CHECK(!welcome("127.0.0.2"));
    CHECK(welcome("127.0.0.3"));                                         // nobody else waits
    CHECK(cutOff("127.0.0.1"));
    CHECK(serves(server));                                               // nor does the home network
    std::this_thread::sleep_for(10s);
    CHECK(welcome("127.0.0.2"));
}

TEST(aFloodOfCommandsEndsOnlyThatConnection)
{
    ServerProcess server(Strangers);
    Peer home(server.port());
    home.send(hello("at home") + set(0, 1) + set(102, 4) + set(1, 1));
    Peer flood(server.port(), "127.0.0.2");
    flood.send(hello("flood"));
    std::string turns;
    for (uint32_t i = 0; i < 1000; i++) turns += set(101, 7000000 + i);
    bool closed = false;
    for (int i = 0; i < 100 && !closed; i++) { if (!flood.send(turns)) closed = true; else flood.read(0.02, SIZE_MAX, &closed); }
    CHECK(closed);
    CHECK(home.read(1).size() > 100000);                                 // the stream at home goes on
    const std::string state = http(server.port(), get("/api/state"));
    CHECK(has(state, "at home"));                                        // and the log still says what came before
    CHECK(has(state, "identified as 'at home'"));
}

// ------------------------------------------------------------------------------------------------ places

TEST(unfinishedWebRequestsDoNotHoldThePage)
{
    ServerProcess server(Strangers);
    std::vector<Peer> crowd;
    for (int i = 0; i < 40; i++) { crowd.emplace_back(server.port(), "127.0.0.2"); crowd.back().send("GET / HTTP/1.1\r\nHost: lo"); }
    std::this_thread::sleep_for(300ms);
    CHECK(has(http(server.port(), get("/api/state")), "200 OK"));        // strangers cannot take the owner's places
    crowd.clear();
    for (int i = 0; i < 40; i++) { crowd.emplace_back(server.port()); crowd.back().send("GET / HTTP/1.1\r\nHost: lo"); }
    std::this_thread::sleep_for(12s);
    CHECK(has(http(server.port(), get("/api/state")), "200 OK"));        // and even at home it is only for a while
}

TEST(strangersWhoDoNotListenLoseTheirPlace)
{
    ServerProcess server(with(Strangers, {"--idle-seconds", "2"}));
    Peer idle(server.port(), "127.0.0.2");
    idle.send(hello());
    bool closed = false;
    idle.read(5, SIZE_MAX, &closed);
    CHECK(closed);
    Peer listening(server.port(), "127.0.0.2");
    listening.send(hello() + set(0, 1) + set(102, 6) + set(1, 1));
    listening.read(5, SIZE_MAX, &closed);
    CHECK(!closed);
    Peer deaf(server.port(), "127.0.0.3", 4096);                          // asks for a stream and never reads it
    deaf.send(hello() + set(0, 1) + set(102, 4) + set(1, 1));
    bool gone = false;
    for (int i = 0; i < 150 && !gone; i++) { std::this_thread::sleep_for(200ms); gone = has(server.log(), "listens to nothing: closing") && has(server.log().substr(server.log().rfind("listens to nothing") - 40), "127.0.0.3"); }
    CHECK(gone);
    Peer home(server.port());
    home.send(hello());
    home.read(4, SIZE_MAX, &closed);
    CHECK(!closed);
}

// ------------------------------------------------------------------------------------------------ the web page

TEST(anotherSiteCannotUseTheOwnersBrowser)
{
    ServerProcess server;
    const std::string body = "{\"centre_hz\":7150000}", plain = "Content-Type: text/plain\r\n";
    const std::string evil = "Host: 192.168.1.50\r\nOrigin: http://evil.example\r\n", rebound = "Host: evil.example\r\nOrigin: http://evil.example\r\nContent-Type: application/json\r\n";
    for (const std::string path : {"/api/settings", "/api/disconnect", "/api/control", "/api/directory", "/api/bans", "/api/usage"}) {
        CHECK_MSG(has(http(server.port(), post(path, body, evil + plain)), "403 Forbidden"), "%s from another site", path.c_str());
        CHECK_MSG(has(http(server.port(), post(path, body, rebound)), "403 Forbidden"), "%s under another name", path.c_str());
        CHECK_MSG(has(http(server.port(), post(path, body, "Host: 192.168.1.50\r\nOrigin: null\r\n" + plain)), "403 Forbidden"), "%s from a page without a site", path.c_str());
    }
    for (const std::string path : {"/api/state", "/api/directory", "/api/bans", "/api/usage", "/api/visitors", "/api/listening/30", "/events"})
        CHECK_MSG(has(http(server.port(), get(path, "Host: evil.example\r\n"), "127.0.0.1", 0.5), "403 Forbidden"), "%s read under another name", path.c_str());
    CHECK(!has(http(server.port(), get("/api/state")), "\"centre_hz\":7150000"));
    for (const std::string host : {"192.168.1.50", "192.168.1.50:8080", "raspberrypi", "raspberrypi.local", "radio.lan", "localhost:5555", "[::1]:80"})
        CHECK_MSG(has(http(server.port(), post("/api/settings", body, "Host: " + host + "\r\nOrigin: http://" + host + "\r\nContent-Type: application/json\r\n")), "200 OK"), "%s", host.c_str());
    CHECK(has(http(server.port(), post("/api/settings", body, "Host: localhost\r\n")), "200 OK"));                    // curl sends no Origin
    ServerProcess named({"--web-host", "radio.example.org"});
    CHECK(has(http(named.port(), get("/api/state", "Host: radio.example.org\r\n")), "200 OK"));
}

TEST(strangersDoNotSeeWhoListens)
{
    ServerProcess server(Strangers);
    Peer other(server.port(), "127.0.0.3");
    other.send(hello("somebody"));
    other.read(0.3);
    for (const std::string path : {"/api/state", "/events"}) {
        const std::string seen = http(server.port(), get(path), "127.0.0.2", 1);
        CHECK_MSG(!has(seen, "127.0.0.3") && !has(seen, "127.0.0.1"), "%s", path.c_str());
        CHECK(has(http(server.port(), get(path), "127.0.0.1", 1), "127.0.0.3"));
    }
}

TEST(oddWebRequestsAreRefusedQuietly)
{
    ServerProcess server;
    for (const std::string path : {"/../../etc/passwd", "/%2e%2e/etc/passwd"}) CHECK(has(http(server.port(), get(path)), "404 Not Found"));
    const std::vector<std::string> bad = {"GET / HTTP/1.1\r\n" + std::string(70000, 'a'), "POST /api/settings HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n",
                                          "POST /api/settings HTTP/1.1\r\nContent-Length: -1\r\n\r\n", "GET /\r\n\r\n", "POST \r\n\r\n"};
    for (const std::string& r : bad)
        CHECK(!has(http(server.port(), r, "127.0.0.1", 1), "200 OK"));
    const std::string j = "Host: localhost\r\nContent-Type: application/json\r\n";
    for (const std::string b : {"{", "{\"a\"", "{\"a\":", "[]", "{\"rate\":1e999}", "{\"centre_hz\":\"nan\"}", "{\"buffer_seconds\":-1}", "{\"fft_size\":3}", "{\"quality\":\"floor:99999\"}"})
        CHECK_MSG(has(http(server.port(), post("/api/settings", b, j)), "400 Bad Request"), "%s", b.c_str());
    CHECK(serves(server));
}

TEST(aTokenIsNeededWhereOneIsSet)
{
    ServerProcess server({"--web-token", "right"});
    const std::string b = "{\"centre_hz\":7150000}", h = "Host: localhost\r\nContent-Type: application/json\r\n";
    for (const std::string path : {"/api/settings", "/api/disconnect", "/api/control", "/api/directory", "/api/bans", "/api/usage"}) {
        CHECK_MSG(has(http(server.port(), post(path, b, h)), "401 Unauthorized"), "%s", path.c_str());
        CHECK_MSG(has(http(server.port(), post(path, b, h + "Authorization: Bearer wrong\r\n")), "401 Unauthorized"), "%s", path.c_str());
    }
    CHECK(has(http(server.port(), post("/api/settings", b, h + "Authorization: Bearer right\r\n")), "200 OK"));
    ServerProcess fixed({"--web-readonly"});
    CHECK(has(http(fixed.port(), post("/api/bans", "{\"ip\":\"8.8.8.8\",\"banned\":true}", h)), "403 Forbidden"));
}

// ------------------------------------------------------------------------------------------------ what clients send

TEST(aNameCannotForgeALineOfTheLog)
{
    ServerProcess server(Strangers);
    Peer p(server.port(), "127.0.0.2");
    p.send(hello("x\n12:00:00.000 error   forged\x1b[31m"));
    p.read(0.5);
    CHECK(!has(server.log(), "\n12:00:00.000 error") && !has(server.log(), "\x1b"));
    CHECK(has(server.log(), "forged"));
}

TEST(damagedMessagesNeverHarmTheServer)
{
    const char* scale = std::getenv("OSS_FUZZ_ROUNDS");
    const int rounds = scale ? std::atoi(scale) : 300;
    std::mt19937 g(20261222);
    auto below = [&](size_t n) { return size_t(g()) % n; };
    ServerProcess server(with(Strangers, {"--max-clients", "8"}));
    const std::string page = post("/api/settings", "{\"centre_hz\":7150000,\"quality\":\"floor:6\",\"fft_size\":2048}", "Host: localhost\r\nContent-Type: application/json\r\n");
    for (int i = 0; i < rounds; i++) {
        std::string m;
        switch (below(4)) {
        case 0:
            m = hello("fuzz") + set(0, 5) + set(1, 1);
            for (int k = 0; k < 20; k++) m += set(uint32_t(std::vector<int>{0, 1, 2, 100, 101, 102, 103, 200, 201, 202, 203, 204, 205, 206, 207}[below(15)]), below(2) ? uint32_t(g()) : uint32_t(below(20)));
            break;
        case 1:
            m = ossMessage(OssHello, "name=fuzz\nproto_min=1\nproto_max=2\ncaps=0x3\ncentre_hz=7100000\nrate=192000\n") + ossMessage(OssSet, "quality=bits:12\natt_db=6\n") + ossMessage(OssPing, "12345678");
            break;
        case 2: m = page; break;
        default: for (size_t k = below(200); k > 0; k--) m += char(g()); break;
        }
        for (size_t k = below(6); k > 0 && !m.empty(); k--) {
            const size_t at = below(m.size());
            switch (below(4)) {
            case 0: m[at] = char(g()); break;
            case 1: m[at] = char(m[at] ^ (1 << below(8))); break;
            case 2: m.erase(at, below(9)); break;
            default: m.insert(at, m.substr(below(m.size()), below(40))); break;
            }
        }
        Peer p(server.port(), below(2) ? "127.0.0.1" : "127.0.0.2");
        const size_t cut = m.empty() ? 0 : below(m.size());
        p.send(m.substr(0, cut));
        if (below(4) == 0) std::this_thread::sleep_for(2ms);
        p.send(m.substr(cut));
        p.read(0.02);
        if (!server.alive()) { CHECK_MSG(false, "the server ended in round %d", i); std::printf("%s\n", server.log().substr(server.log().size() > 3000 ? server.log().size() - 3000 : 0).c_str()); return; }
    }
    std::this_thread::sleep_for(300ms);
    CHECK(serves(server));
    CHECK(!has(server.log(), "runtime error"));
}

TEST(aDamagedSettingsFileDoesNotStopTheServer)
{
    const std::string cfg = "/tmp/oss_test_damaged_" + std::to_string(getpid()) + ".conf";
    std::mt19937 g(7);
    for (int i = 0; i < 12; i++) {
        std::string text = "centre_hz=7100000\nrate=768000\nbanned=1.2.3.4,,x,999.1.1.1\nbudget_samples=99999999999999999999\nquality=\ndirectory_location=1,2,3\ndirectory_outside_max=-1\n";
        for (int k = 0; k < i * 4; k++) text[size_t(g()) % text.size()] = char(g());
        for (const char* end : {"", ".usage", ".visitors", ".listening"}) { std::ofstream f(cfg + end); f << text; }
        ServerProcess server({"--config", cfg});
        CHECK(serves(server));
    }
    for (const char* end : {"", ".usage", ".visitors", ".listening"}) std::remove((cfg + end).c_str());
}

// ------------------------------------------------------------------------------------------------ limits and refusals

TEST(everyPlaceTakenIsSaidOrClosed)
{
    ServerProcess server({"--max-clients", "1"});
    Peer first(server.port());
    first.send(hello());
    CHECK(first.read(2, 20).size() == 20);
    bool closed = false;
    Peer oss(server.port());
    oss.send(ossMessage(OssHello, "name=x\n"));
    CHECK(has(oss.read(2, SIZE_MAX, &closed), "already has its 1 clients") && closed);
    Peer spy(server.port());
    spy.send(hello());
    CHECK(spy.read(2, SIZE_MAX, &closed).empty() && closed);
}

TEST(oneOutsideAddressGetsTwoPlaces)
{
    ServerProcess server(with(Strangers, {"--max-clients", "8"}));
    const std::string j = "Host: localhost\r\nContent-Type: application/json\r\n";
    CHECK(has(http(server.port(), post("/api/directory", "{\"directory_outside_max\":5}", j)), "200 OK"));
    Peer a(server.port(), "127.0.0.2"), b(server.port(), "127.0.0.2"), other(server.port(), "127.0.0.3");
    for (Peer* p : {&a, &b}) { p->send(hello()); CHECK(p->read(2, 20).size() == 20); }
    bool closed = false;
    Peer c(server.port(), "127.0.0.2");
    c.send(hello());
    CHECK(c.read(2, SIZE_MAX, &closed).empty() && closed);
    Peer d(server.port(), "127.0.0.2");
    d.send(ossMessage(OssHello, "name=x\n"));
    CHECK(has(d.read(2, SIZE_MAX, &closed), "as many listeners as it may") && closed);
    other.send(hello());
    CHECK(other.read(2, 20).size() == 20);
    std::vector<Peer> home;
    for (int i = 0; i < 4; i++) { home.emplace_back(server.port()); home.back().send(hello()); CHECK(home.back().read(2, 20).size() == 20); }
}

TEST(strangersRetuneOnlySoOften)
{
    const std::string cfg = "/tmp/oss_test_retune_" + std::to_string(getpid()) + ".conf";
    const std::string j = "Host: localhost\r\nContent-Type: application/json\r\n";
    auto count = [](const std::string& s) { int n = 0; for (size_t at = 0; (at = s.find("radio set to", at)) != std::string::npos; at++) n++; return n; };
    {
        ServerProcess server(with(Strangers, {"--config", cfg}));
        CHECK(has(http(server.port(), get("/api/directory")), "\"directory_outside_tunes_per_sec\":5,"));
        CHECK(has(http(server.port(), post("/api/directory", "{\"directory_outside_tune\":true}", j)), "200 OK"));
        auto drag = [&](const char* from) {                              // 60 steps in about 1.2 s
            Peer p(server.port(), from);
            p.send(hello());
            p.read(0.2);
            const int before = count(server.log());
            for (uint32_t i = 1; i <= 60; i++) { p.send(set(101, 7000000 + 1000 * i)); std::this_thread::sleep_for(20ms); }
            std::this_thread::sleep_for(600ms);
            CHECK(has(http(server.port(), get("/api/state")), "\"centre_hz\":7060000"));      // it ends where it was let go
            return count(server.log()) - before;
        };
        const int five = drag("127.0.0.2");
        CHECK_MSG(five >= 5 && five <= 11, "%d", five);
        CHECK(has(http(server.port(), post("/api/directory", "{\"directory_outside_tunes_per_sec\":20}", j)), "200 OK"));
        const int twenty = drag("127.0.0.2");
        CHECK_MSG(twenty > 11 && twenty <= 38, "%d", twenty);
        const int home = drag("127.0.0.1");
        CHECK_MSG(home >= 59, "%d", home);                               // no limit at home
        for (const char* bad : {"-1", "0.01", "101", "\"x\"", "\"\""}) CHECK_MSG(has(http(server.port(), post("/api/directory", std::string("{\"directory_outside_tunes_per_sec\":") + bad + "}", j)), "400 Bad"), "%s", bad);
    }
    ServerProcess again({"--config", cfg});
    CHECK(has(http(again.port(), get("/api/directory")), "\"directory_outside_tunes_per_sec\":20,"));      // kept
    std::remove(cfg.c_str());
    std::remove((cfg + ".usage").c_str());
}

TEST(brokenOpeningsAreClosed)
{
    ServerProcess server;
    const std::string v2 = ossMessage(OssHello, "name=x\nproto_min=1\nproto_max=2\ncaps=0x3\n");
    auto flagged = [](std::string m) { m[3] = 1; return m; };
    const std::vector<std::string> broken = {
        command(0, le(9u << 24)), command(0, "x"),                        // a Hello of another version, and one too short
        ossMessage(OssPing, "12345678"),                                  // no Hello first
        ossMessage(OssHello, "proto_min=90\nproto_max=99\n"),
        v2 + flagged(ossMessage(OssPing, std::string("\xff\xff", 2))),    // extensions longer than the message
        v2 + flagged(ossMessage(OssPing, std::string("\x04\0\0\x80\0\0", 6))),       // one it must know and does not
        std::string("OS\x11\0\xff\xff\xff\xff", 8), std::string("\xff\xfe\xfd\xfc\xfb\xfa\xf9\xf8zzzz")};
    for (size_t i = 0; i < broken.size(); i++) {
        Peer p(server.port());
        p.send(broken[i]);
        bool closed = false;
        p.read(7, SIZE_MAX, &closed);                                     // the server waits 5 s for the rest of an opening
        CHECK_MSG(closed, "number %zu", i);
    }
    CHECK(serves(server));
}

TEST(theTwoPortsKeepToTheirOwn)
{
    int web = 0;                                                          // a free port
    { const int fd = socket(AF_INET, SOCK_STREAM, 0); sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a); socklen_t n = sizeof a; getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n); web = ntohs(a.sin_port); close(fd); }
    ServerProcess server({"--web-port", std::to_string(web), "--web-bind", "127.0.0.1"});
    CHECK(has(http(uint16_t(web), get("/")), "200 OK"));
    CHECK(http(server.port(), get("/")).empty());                         // what the router forwards has no web page
    Peer p{uint16_t(web)};
    p.send(hello());
    bool closed = false;
    CHECK(p.read(2, SIZE_MAX, &closed).empty() && closed);
    ServerProcess taken({"--web-port", std::to_string(web), "--web-bind", "127.0.0.1"});
    std::this_thread::sleep_for(300ms);
    CHECK(!taken.alive() && has(taken.log(), "cannot listen for web UI"));
}

TEST(settingsThatCannotBeSavedAreStillUsed)
{
    ServerProcess server({"--config", "/nonexistent/settings.conf"});
    const std::string h = "Host: localhost\r\nContent-Type: application/json\r\n";
    for (const std::string coding : {"samples", "transform", "auto"})
        CHECK(has(http(server.port(), post("/api/settings", "{\"coding\":\"" + coding + "\"}", h)), "200 OK"));
    CHECK(has(http(server.port(), post("/api/settings", "{\"coding\":\"other\"}", h)), "400 Bad Request"));
    CHECK(has(http(server.port(), post("/api/settings", "{\"allow_control\":false,\"centre_hz\":7150000}", h)), "\"centre_hz\":7150000"));
    CHECK(has(server.log(), "cannot save settings"));
    CHECK(has(http(server.port(), post("/api/disconnect", "{\"id\":999}", h)), "404 Not Found"));
    CHECK(has(http(server.port(), post("/api/control", "{\"id\":999}", h)), "404 Not Found"));
    CHECK(has(http(server.port(), post("/api/control", "{}", h)), "404 Not Found"));
}
