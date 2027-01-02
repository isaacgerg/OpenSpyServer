// SPDX-License-Identifier: AGPL-3.0-only
// Browser clients: the OpenShannon messages in WebSocket frames at /ws, off until switched on, and always treated as
// clients from outside.
#include "check.h"
#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include "../src/clientqueue.h"
#include "../src/websocket.h"
#include "serverproc.h"

using namespace std::chrono;

static int connectTo(uint16_t port)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { close(fd); return -1; }
    return fd;
}

static void sendAll(int fd, const std::string& s)
{
    for (size_t at = 0; at < s.size();) { const ssize_t k = send(fd, s.data() + at, s.size() - at, 0); if (k <= 0) return; at += size_t(k); }
}

static std::string httpExchange(uint16_t port, const std::string& req)
{
    const int fd = connectTo(port);
    sendAll(fd, req);
    std::string resp;
    char buf[65536];
    for (;;) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 5000) <= 0) break;
        const ssize_t k = recv(fd, buf, sizeof buf, 0);
        if (k <= 0) break;
        resp.append(buf, size_t(k));
    }
    close(fd);
    return resp;
}

static std::string post(uint16_t port, const std::string& path, const std::string& body)
{
    return httpExchange(port, "POST " + path + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " +
                                  std::to_string(body.size()) + "\r\n\r\n" + body);
}

/// A browser client, as far as the wire can tell.
struct WsClient {
    int fd = -1;
    std::string handshake;      // the server's answer to the upgrade
    std::string in;             // bytes after it, not read yet

    WsClient(uint16_t port, const std::string& extra = "Sec-WebSocket-Protocol: openspyserver.v1\r\n", const std::string& path = "/ws")
    {
        fd = connectTo(port);
        sendAll(fd, "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n" + (extra.find("Origin:") == std::string::npos ? "Origin: https://example.org\r\n" : "") + extra + "\r\n");
        while (handshake.find("\r\n\r\n") == std::string::npos && fill(5000)) {}
        const size_t end = handshake.find("\r\n\r\n");
        if (end != std::string::npos) { in = handshake.substr(end + 4); handshake.resize(end + 4); }
    }
    ~WsClient() { if (fd >= 0) close(fd); }
    bool fill(int ms)
    {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, ms) <= 0) return false;
        char buf[65536];
        const ssize_t k = recv(fd, buf, sizeof buf, 0);
        if (k <= 0) return false;
        (handshake.find("\r\n\r\n") == std::string::npos ? handshake : in).append(buf, size_t(k));
        return true;
    }
    /// The next frame from the server: its opcode (-1 when none comes in time) and payload.
    int next(std::string& payload, double seconds = 5)
    {
        const auto end = steady_clock::now() + duration_cast<steady_clock::duration>(duration<double>(seconds));
        for (;;) {
            if (in.size() >= 2) {
                const auto* d = reinterpret_cast<const uint8_t*>(in.data());
                if (d[1] & 0x80) return -2;                                 // a server never masks
                uint64_t len = d[1] & 0x7F;
                size_t at = 2;
                if (len == 126 && in.size() >= 4) { len = uint64_t(d[2]) << 8 | d[3]; at = 4; }
                else if (len == 127 && in.size() >= 10) { len = 0; for (int i = 0; i < 8; i++) len = len << 8 | d[2 + i]; at = 10; }
                if ((d[1] & 0x7F) < 126 || at > 2) {
                    if (in.size() >= at + len) {
                        const int op = d[0] & 0x0F;
                        payload = in.substr(at, size_t(len));
                        in.erase(0, at + size_t(len));
                        return op;
                    }
                }
            }
            const int left = int(duration_cast<milliseconds>(end - steady_clock::now()).count());
            if (left <= 0 || !fill(left)) return -1;
        }
    }
    void sendFrame(uint8_t opcode, const std::string& payload, bool fin = true)
    {
        std::string f;
        f += char((fin ? 0x80 : 0) | opcode);
        if (payload.size() < 126) f += char(0x80 | payload.size());
        else { f += char(0x80 | 126); f += char(payload.size() >> 8); f += char(payload.size() & 0xFF); }
        const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
        f.append(reinterpret_cast<const char*>(mask), 4);
        for (size_t i = 0; i < payload.size(); i++) f += char(uint8_t(payload[i]) ^ mask[i & 3]);
        sendAll(fd, f);
    }
};

/// An OpenShannon message: 'O' 'S' type 0, the length (u32 little-endian), the payload.
static std::string ossMessage(uint8_t type, const std::string& body)
{
    std::string m = {'O', 'S', char(type), 0};
    for (int i = 0; i < 4; i++) m += char((body.size() >> (8 * i)) & 0xFF);
    return m + body;
}
static int ossType(const std::string& m) { return m.size() >= 8 && m[0] == 'O' && m[1] == 'S' ? uint8_t(m[2]) : -1; }
static uint32_t ossLength(const std::string& m)
{
    uint32_t n = 0;
    for (int i = 3; i >= 0; i--) n = n << 8 | uint8_t(m[4 + i]);
    return n;
}

static void switchOn(uint16_t port) { post(port, "/api/websocket", "{\"websocket_enabled\":\"true\"}"); }

TEST(websocketKeysAndFramesFollowTheRfc)
{
    CHECK(oss::ws::acceptKey("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");      // RFC 6455 section 1.3
    CHECK(oss::ws::base64(oss::ws::sha1("abc")) == "qZk+NkcGgWq6PiVxeFDCbJzQ2J0=");
    CHECK(oss::ws::frameHeader(2, 5).size() == 2);
    CHECK(oss::ws::frameHeader(2, 300).size() == 4);
    CHECK(oss::ws::frameHeader(2, 70000).size() == 10);

    const uint8_t unmasked[] = {0x82, 0x01, 0x00};
    oss::ws::Frame f;
    size_t used = 0;
    uint16_t code = 0;
    CHECK(oss::ws::parseFrame(unmasked, sizeof unmasked, 100, f, used, code) == oss::ws::Parse::Bad && code == 1002);
    const uint8_t masked[] = {0x82, 0x83, 1, 2, 3, 4, 'a' ^ 1, 'b' ^ 2, 'c' ^ 3};
    CHECK(oss::ws::parseFrame(masked, 5, 100, f, used, code) == oss::ws::Parse::NeedMore);
    CHECK(oss::ws::parseFrame(masked, sizeof masked, 100, f, used, code) == oss::ws::Parse::Frame);
    CHECK(f.opcode == 2 && f.fin && std::string(f.payload.begin(), f.payload.end()) == "abc" && used == sizeof masked);
    CHECK(oss::ws::parseFrame(masked, sizeof masked, 2, f, used, code) == oss::ws::Parse::Bad && code == 1009);
}

TEST(queueNeverLeavesOutAMessageWhoseFrameHeaderHasGone)
{
    auto iq = [](uint64_t index) {
        oss::Item it;
        it.iq = true;
        it.index = index;
        it.count = 100;
        it.bytes = std::make_shared<std::vector<uint8_t>>(800, 0);
        return it;
    };
    oss::ClientQueue q(150);
    q.push(iq(0));
    q.startFront();                            // its header went: the rest of it must follow
    q.push(iq(100));                           // too much: the waiting IQ goes, all but the started one
    CHECK(q.front().second == 800);
    CHECK(q.droppedSamples() == 0);
    q.push(iq(200));
    CHECK(q.droppedSamples() == 100);
    q.consumed(800);
    CHECK(!q.frontStarted());
}

TEST(websocketIsOffUntilSwitchedOn)
{
    ServerProcess server;
    WsClient off(server.port());
    CHECK(off.handshake.find("404 Not Found") != std::string::npos);
    CHECK(post(server.port(), "/api/websocket", "{\"websocket_enabled\":\"true\"}").find("\"websocket_enabled\":true") != std::string::npos);
    WsClient on(server.port());
    CHECK(on.handshake.find("101 Switching Protocols") != std::string::npos);
}

TEST(websocketClientGetsInfoAtOnceAndTheStreamOnStreaming)
{
    ServerProcess server;
    switchOn(server.port());
    WsClient c(server.port());
    CHECK(c.handshake.find("101 Switching Protocols") != std::string::npos);
    CHECK(c.handshake.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos);
    CHECK(c.handshake.find("Sec-WebSocket-Protocol: openspyserver.v1") != std::string::npos);
    std::string m;
    CHECK(c.next(m) == 2);
    CHECK(ossType(m) == 1 && m[3] == 0 && ossLength(m) == m.size() - 8);      // Info, one whole message a frame
    CHECK(m.find("device=") != std::string::npos);
    c.sendFrame(2, ossMessage(16, "name=wasm test\nstreaming=1\n"));
    bool state = false, iq = false, status = false;
    const auto end = steady_clock::now() + seconds(5);
    while (steady_clock::now() < end && !(state && iq && status)) {
        if (c.next(m, 2) != 2) break;
        CHECK(ossLength(m) == m.size() - 8);
        state = state || ossType(m) == 2;
        iq = iq || ossType(m) == 3;
        status = status || ossType(m) == 4;
        if (ossType(m) == 2) CHECK(m.find("control=0") != std::string::npos);      // an outsider: listeners from outside may not tune
    }
    CHECK(state && iq && status);
    c.sendFrame(9, "hi");
    bool pong = false;
    for (int i = 0; i < 400 && !pong; i++) { const int op = c.next(m, 2); if (op < 0) break; pong = op == 0xA && m == "hi"; }
    CHECK(pong);
}

TEST(websocketClientIsListedAsOneFromOutsideAndATextFrameClosesIt)
{
    ServerProcess server;
    switchOn(server.port());
    WsClient c(server.port(), "");        // no subprotocol offered: it is let in all the same
    CHECK(c.handshake.find("101 Switching Protocols") != std::string::npos);
    CHECK(c.handshake.find("Sec-WebSocket-Protocol") == std::string::npos);
    std::string m;
    CHECK(c.next(m) == 2 && ossType(m) == 1);
    c.sendFrame(2, ossMessage(16, "name=browser\n"));
    usleep(200000);
    const std::string state = httpExchange(server.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(state.find("(WebSocket)") != std::string::npos);
    CHECK(httpExchange(server.port(), "GET /api/websocket HTTP/1.1\r\nHost: localhost\r\n\r\n").find("\"clients\":1") != std::string::npos);
    c.sendFrame(1, "hello");
    int op = 0;
    for (int i = 0; i < 400; i++) { op = c.next(m, 2); if (op < 0 || op == 8) break; }
    CHECK(op == 8 && m.size() >= 2 && uint8_t(m[0]) == 0x03 && uint8_t(m[1]) == 0xEB);      // 1003
}

TEST(theSerialNumberIsHiddenUntilShown)
{
    ServerProcess server;
    switchOn(server.port());
    const std::string state = httpExchange(server.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(state.find("\"hide_serial\":true") != std::string::npos);
    const size_t at = state.find("\"serial\":\"");
    CHECK(at != std::string::npos && state.compare(at, 11, "\"serial\":\"\"") != 0);      // the home network sees it
    std::string m;
    {
        WsClient c(server.port());
        CHECK(c.next(m) == 2 && ossType(m) == 1);
        CHECK(m.find("\nserial=\n") != std::string::npos);
    }
    CHECK(post(server.port(), "/api/settings", "{\"hide_serial\":false}").find("\"hide_serial\":false") != std::string::npos);
    WsClient c(server.port());
    CHECK(c.next(m) == 2 && ossType(m) == 1);
    CHECK(m.find("\nserial=\n") == std::string::npos && m.find("\nserial=") != std::string::npos);
}

TEST(websocketTakesOnlyTheAllowedSites)
{
    ServerProcess server({"--ws-allow-origin", "https://gergltd.com"});
    switchOn(server.port());
    WsClient other(server.port());                                   // its page is from https://example.org
    CHECK(other.handshake.find("403 Forbidden") != std::string::npos);
    WsClient none(server.port(), "", "/ws");
    CHECK(none.handshake.find("403 Forbidden") != std::string::npos);
    CHECK(server.log().find("its page is from https://example.org") != std::string::npos);
    WsClient ours(server.port(), "Origin: https://GergLtd.com/\r\n");
    CHECK(ours.handshake.find("101 Switching Protocols") != std::string::npos);
}

TEST(websocketBehindATrustedProxyIsTheBrowsersAddressAndWorksOnTheSdrPort)
{
    char dir[] = "/tmp/oss-ws-XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const std::string config = std::string(dir) + "/settings.conf";
    std::ofstream(config) << "websocket_enabled=1\n";
    {
        ServerProcess server({"--web-port", "0", "--config", config, "--trusted-proxy", "127.0.0.1"});      // no web page: /ws only
        WsClient c(server.port(), "X-Forwarded-For: 198.51.100.4, 203.0.113.9\r\n");
        CHECK(c.handshake.find("101 Switching Protocols") != std::string::npos);
        std::string m;
        CHECK(c.next(m) == 2 && ossType(m) == 1);
        c.sendFrame(2, ossMessage(16, "name=behind caddy\n"));
        usleep(300000);
        CHECK(server.log().find("203.0.113.9") != std::string::npos);
        const auto through = [&](const char* forwarded, const char* name) {      // one at a time: one outside listener is allowed
            WsClient one(server.port(), std::string("X-Forwarded-For: ") + forwarded + "\r\n");
            std::string got;
            CHECK_MSG(one.next(got) == 2 && ossType(got) == 1, "%s", forwarded);
            one.sendFrame(2, ossMessage(16, std::string("name=") + name + "\n"));
            usleep(300000);
        };
        c.sendFrame(8, "");
        usleep(300000);
        through("198.51.100.4, 2001:DB8:0:0::7", "on six");          // IPv6, written the long way
        through("::ffff:198.51.100.77", "mapped");                   // IPv4 written as IPv6
        through("2001:db8::zz", "junk");                             // not an address: it stays the proxy's
        CHECK(server.log().find("client 2001:db8::7:") != std::string::npos);
        CHECK(server.log().find("client 198.51.100.77:") != std::string::npos);
        CHECK(server.log().find("2001:db8::zz") == std::string::npos);
        const std::string page = httpExchange(server.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(page.find("200 OK") == std::string::npos);      // the SDR port serves no page
    }
    std::filesystem::remove_all(dir);
}

TEST(aListenOnlyBrowserClientChoosesItsOwnPacking)
{
    ServerProcess server;
    switchOn(server.port());
    WsClient c(server.port());
    std::string m;
    CHECK(c.next(m) == 2 && ossType(m) == 1);
    CHECK(m.find("\niq_coders=rice,arith,arith2\n") != std::string::npos);
    c.sendFrame(2, ossMessage(16, "iq_coders=rice,arith\niq_coder=arith\n"));
    c.sendFrame(2, ossMessage(18, "done"));                    // a Ping: its Pong follows the answer to the Set
    bool chosen = false, listenOnly = false, pong = false;
    while (!pong && c.next(m, 2) == 2) {
        CHECK(ossType(m) != 5);                                // no warning about changing the radio
        if (ossType(m) == 2) {
            listenOnly = m.find("\ncontrol=0\n") != std::string::npos;
            chosen = m.find("\niq_coder=arith\n") != std::string::npos;
        }
        pong = ossType(m) == 7;
    }
    CHECK(pong && listenOnly && chosen);
}
