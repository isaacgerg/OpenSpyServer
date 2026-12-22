// SPDX-License-Identifier: AGPL-3.0-only
// Composite integration tests: exercise openspyserver, oss-bridge, OpenShannon v1/v2,
// SpyServer IQ/FFT/subband tuning, split --web-port HTTP/SSE control, and client disconnect
// together as a complete system over loopback TCP.
#include "check.h"
#include "serverproc.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <oss/client.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

using namespace std::chrono;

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

void put32(uint8_t* p, uint32_t v)
{
    p[0] = uint8_t(v & 0xff); p[1] = uint8_t((v >> 8) & 0xff);
    p[2] = uint8_t((v >> 16) & 0xff); p[3] = uint8_t((v >> 24) & 0xff);
}
uint32_t get32(const uint8_t* p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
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

bool spyHello(int fd, const char* name, uint32_t& deviceCentre, uint32_t& iqCentre)
{
    const size_t nlen = std::strlen(name);
    std::vector<uint8_t> m(8 + 4 + nlen);
    put32(m.data() + 0, 0);
    put32(m.data() + 4, uint32_t(4 + nlen));
    put32(m.data() + 8, (2u << 24) | 1921u);
    std::memcpy(m.data() + 12, name, nlen);
    if (!sendAll(fd, m.data(), m.size())) return false;
    uint8_t hdr[20];
    if (!recvExact(fd, hdr, 20) || get32(hdr + 16) != 48) return false;
    uint8_t di[48];
    if (!recvExact(fd, di, 48)) return false;
    if (!recvExact(fd, hdr, 20) || get32(hdr + 16) != 40) return false;
    uint8_t cs[40];
    if (!recvExact(fd, cs, 40)) return false;
    deviceCentre = get32(cs + 8);
    iqCentre = get32(cs + 12);
    return true;
}

bool spySet(int fd, uint32_t setting, uint32_t value)
{
    uint8_t m[16];
    put32(m + 0, 2); put32(m + 4, 8); put32(m + 8, setting); put32(m + 12, value);
    return sendAll(fd, m, sizeof m);
}

struct BridgeProc {
    pid_t pid = -1;
    uint16_t port = 0;

    explicit BridgeProc(const std::string& remote)
    {
        int outPipe[2];
        if (pipe(outPipe) != 0) return;
        pid = fork();
        if (pid == 0) {
            dup2(outPipe[1], STDOUT_FILENO);
            close(outPipe[0]); close(outPipe[1]);
            execl(OSS_BRIDGE_PATH, OSS_BRIDGE_PATH, "--remote", remote.c_str(),
                  "--listen-bind", "127.0.0.1", "--listen-port", "0", nullptr);
            _exit(127);
        }
        close(outPipe[1]);
        std::string line;
        char ch = 0;
        while (read(outPipe[0], &ch, 1) == 1 && ch != '\n') line += ch;
        close(outPipe[0]);
        if (line.rfind("listening on ", 0) == 0) port = uint16_t(std::atoi(line.c_str() + 13));
    }
    ~BridgeProc() { stop(); }
    int stop()
    {
        if (pid <= 0) return 0;
        int status = 0;
        if (waitpid(pid, &status, WNOHANG) == 0) {
            kill(pid, SIGTERM);
            waitpid(pid, &status, 0);
        }
        pid = -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
};

} // namespace

TEST(heterogeneousClientsStreamSimultaneouslyWithSplitWebPortAndDisconnect)
{
    constexpr uint16_t WebPort = 18091;
    ServerProcess server({"--rate", "192000", "--centre", "7120000",
                          "--web-port", std::to_string(WebPort), "--web-bind", "127.0.0.1"});

    // 1. HTTP on SDR port is rejected cleanly
    CHECK(httpExchange(server.port(), "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n").empty());

    // 2. OpenShannon v2 controller client
    oss::Client v2;
    CHECK(v2.connect("127.0.0.1", server.port()));
    CHECK(v2.hello({{"name", "v2-ctrl"}, {"proto_min", "1"}, {"proto_max", "2"},
                    {"caps", oss::formatHexCaps(oss::CapTlv | oss::CapPing)}, {"streaming", "1"}}));

    // 3. Legacy OpenShannon v1 listener client
    oss::Client v1;
    CHECK(v1.connect("127.0.0.1", server.port()));
    CHECK(v1.send({{"name", "v1-listener"}, {"streaming", "1"}}));

    // 4. SpyServer subband listener client
    int spyFd = connectLoopback(server.port());
    CHECK(spyFd >= 0);
    uint32_t devFc = 0, iqFc = 0;
    CHECK(spyHello(spyFd, "CompositeSDR", devFc, iqFc));
    CHECK(spySet(spyFd, 0, 5));     // FFT+IQ
    CHECK(spySet(spyFd, 100, 2));   // Int16
    CHECK(spySet(spyFd, 102, 4));   // Subband /16
    CHECK(spySet(spyFd, 205, 256)); // 256 FFT pixels
    CHECK(spySet(spyFd, 1, 1));     // StreamingEnabled = 1

    // Drain a few blocks from each client so all three are actively streaming
    bool v2GotIq = false, v1GotIq = false, spyGotIq = false, spyGotFft = false;
    const auto end = steady_clock::now() + 5s;
    while ((!v2GotIq || !v1GotIq || !spyGotIq || !spyGotFft) && steady_clock::now() < end) {
        if (auto m = v2.read(0.1); m && m->type == oss::Msg::Iq) v2GotIq = true;
        if (auto m = v1.read(0.1); m && m->type == oss::Msg::Iq) v1GotIq = true;
        pollfd pf{spyFd, POLLIN, 0};
        if (poll(&pf, 1, 50) > 0) {
            uint8_t hdr[20];
            if (recvExact(spyFd, hdr, 20, 500)) {
                const uint32_t id = get32(hdr + 4) & 0xFFFFu;
                const uint32_t st = get32(hdr + 8);
                const uint32_t sz = get32(hdr + 16);
                std::vector<uint8_t> body(sz);
                if (sz == 0 || recvExact(spyFd, body.data(), sz, 500)) {
                    if (st == 1 && id == 101 && sz > 0) spyGotIq = true;
                    if (st == 4 && id == 301 && sz == 256) spyGotFft = true;
                }
            }
        }
    }
    CHECK(v2GotIq && v1GotIq && spyGotIq && spyGotFft);

    // 5. Web UI on dedicated port lists all three protocols and 10-min traffic history
    std::this_thread::sleep_for(1100ms);
    const std::string stJson = httpExchange(WebPort, "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(stJson.find("\"OpenShannon v2\"") != std::string::npos);
    CHECK(stJson.find("\"OpenShannon v1\"") != std::string::npos);
    CHECK(stJson.find("\"SpyServer\"") != std::string::npos);
    CHECK(stJson.find("\"Subband /16") != std::string::npos);
    CHECK(stJson.find("\"tx_history\":[") != std::string::npos);

    // 6. Disconnect the v1 client via Web UI POST /api/disconnect while v2 keeps streaming
    const size_t v1Pos = stJson.find("\"v1-listener\"");
    CHECK(v1Pos != std::string::npos);
    const size_t idKey = stJson.rfind("\"id\":", v1Pos);
    CHECK(idKey != std::string::npos);
    const uint64_t v1Id = std::strtoull(stJson.c_str() + idKey + 5, nullptr, 10);
    const std::string discBody = "{\"id\":" + std::to_string(v1Id) + "}";
    const std::string discResp = httpExchange(WebPort,
        "POST /api/disconnect HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
        std::to_string(discBody.size()) + "\r\n\r\n" + discBody);
    CHECK(discResp.find("200 OK") != std::string::npos);

    // v2 still receives fresh IQ blocks
    bool v2StillAlive = false;
    for (int i = 0; i < 30 && !v2StillAlive; i++) {
        if (auto m = v2.read(0.1); m && m->type == oss::Msg::Iq) v2StillAlive = true;
    }
    CHECK(v2StillAlive);
    close(spyFd);
}

TEST(spyServerSubbandTuningDoesNotMoveHardwareCenterButFftFrequencyDoes)
{
    ServerProcess server({"--rate", "192000", "--centre", "7120000"});

    // SpyServer client connects first (controller)
    int spyFd = connectLoopback(server.port());
    CHECK(spyFd >= 0);
    uint32_t devFc = 0, iqFc = 0;
    CHECK(spyHello(spyFd, "SubbandCtrl", devFc, iqFc));
    CHECK(devFc == 7120000);

    // Put SpyServer in subband mode (FFT+IQ, decimation /8)
    CHECK(spySet(spyFd, 0, 5));
    CHECK(spySet(spyFd, 102, 3));
    // Tune subband inside current band (+20 kHz): deviceCentre MUST NOT change!
    CHECK(spySet(spyFd, 101, 7140000));

    uint32_t lastDev = 0, lastIq = 0;
    const auto end1 = steady_clock::now() + 2s;
    while (lastIq != 7140000 && steady_clock::now() < end1) {
        uint8_t hdr[20];
        if (!recvExact(spyFd, hdr, 20, 400)) break;
        const uint32_t id = get32(hdr + 4) & 0xFFFFu;
        const uint32_t sz = get32(hdr + 16);
        std::vector<uint8_t> body(sz);
        if (sz && !recvExact(spyFd, body.data(), sz, 400)) break;
        if (id == 1 && sz == 40) { lastDev = get32(body.data() + 8); lastIq = get32(body.data() + 12); }
    }
    CHECK(lastIq == 7140000);
    CHECK(lastDev == 7120000); // hardware center did NOT jump!

    // Now move FftFrequency (setting 201) -> hardware center MUST move!
    CHECK(spySet(spyFd, 201, 7250000));
    const auto end2 = steady_clock::now() + 2s;
    while (lastDev != 7250000 && steady_clock::now() < end2) {
        uint8_t hdr[20];
        if (!recvExact(spyFd, hdr, 20, 400)) break;
        const uint32_t id = get32(hdr + 4) & 0xFFFFu;
        const uint32_t sz = get32(hdr + 16);
        std::vector<uint8_t> body(sz);
        if (sz && !recvExact(spyFd, body.data(), sz, 400)) break;
        if (id == 1 && sz == 40) { lastDev = get32(body.data() + 8); }
    }
    CHECK(lastDev == 7250000);
    close(spyFd);
}

TEST(bridgeFullPipelinePreservesSimulatedCarrierAndSupportsGuiQuit)
{
    ServerProcess server({"--rate", "192000", "--centre", "7120000"});
    BridgeProc bridge("127.0.0.1:" + std::to_string(server.port()));
    CHECK(bridge.port > 0);

    // Wait for bridge to connect upstream via OpenShannon v2
    bool ready = false;
    for (int i = 0; i < 40 && !ready; i++) {
        const std::string st = httpExchange(bridge.port, "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n");
        if (st.find("\"upstream_connected\":true") != std::string::npos) ready = true;
        else std::this_thread::sleep_for(50ms);
    }
    CHECK(ready);

    // Connect SpyServer client to bridge, request Full IQ Float32
    int fd = connectLoopback(bridge.port);
    CHECK(fd >= 0);
    uint32_t devFc = 0, iqFc = 0;
    CHECK(spyHello(fd, "FidelitySDR", devFc, iqFc));
    CHECK(spySet(fd, 0, 1));   // IQ only
    CHECK(spySet(fd, 100, 4)); // Float32
    CHECK(spySet(fd, 102, 0)); // Full IQ
    CHECK(spySet(fd, 1, 1));   // StreamingEnabled = 1

    // Collect >= 32768 Float32 complex samples and verify the simulated -20 kHz carrier (amplitude 0.1 at 7100 kHz)
    std::vector<std::complex<double>> samples;
    samples.reserve(40000);
    const auto end = steady_clock::now() + 5s;
    while (samples.size() < 32768 && steady_clock::now() < end) {
        uint8_t hdr[20];
        if (!recvExact(fd, hdr, 20, 1000)) break;
        const uint32_t id = get32(hdr + 4) & 0xFFFFu;
        const uint32_t st = get32(hdr + 8);
        const uint32_t sz = get32(hdr + 16);
        std::vector<uint8_t> body(sz);
        if (sz && !recvExact(fd, body.data(), sz, 1000)) break;
        if (st == 1 && id == 103 && sz % 8 == 0) {
            const size_t n = sz / 8;
            for (size_t i = 0; i < n; i++) {
                float re = 0, im = 0;
                std::memcpy(&re, body.data() + 8 * i, 4);
                std::memcpy(&im, body.data() + 8 * i + 4, 4);
                samples.emplace_back(double(re), double(im));
            }
        }
    }
    close(fd);
    CHECK(samples.size() >= 32768);
    if (samples.size() >= 32768) {
        // Measure tone amplitude at -20 kHz (7100 kHz - 7120 kHz) in the second half (after floor settles)
        std::complex<double> acc = 0;
        const size_t start = samples.size() / 2;
        const size_t count = samples.size() - start;
        for (size_t i = 0; i < count; i++) {
            const double phase = -2.0 * M_PI * (-20000.0) * double(i) / 192000.0;
            acc += samples[start + i] * std::polar(1.0, phase);
        }
        const double amp = std::abs(acc) / double(count);
        CHECK_MSG(std::abs(20.0 * std::log10(amp / 0.1)) < 0.3, "bridged carrier amp %.5f (expected 0.1)", amp);
    }

    // Verify POST /api/quit cleanly stops oss-bridge with exit code 0
    const std::string other = httpExchange(bridge.port, "POST /api/quit HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: http://evil.example\r\nContent-Length: 2\r\n\r\n{}");
    CHECK(other.find("403 Forbidden") != std::string::npos);          // another site cannot stop it
    const std::string qResp = httpExchange(bridge.port, "POST /api/quit HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n\r\n{}");
    CHECK(qResp.find("200 OK") != std::string::npos);
    int status = 0;
    bool exited = false;
    for (int i = 0; i < 40 && !exited; i++) {
        if (waitpid(bridge.pid, &status, WNOHANG) == bridge.pid) { exited = true; bridge.pid = -1; }
        else std::this_thread::sleep_for(50ms);
    }
    CHECK(exited && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

TEST(simZerosProducesExactZeroIqInOpenShannonAndSpyServer)
{
    ServerProcess server({"--rate", "192000", "--centre", "7200000"}, "sim:zeros");

    // OpenShannon v2 client sees exact 0+0j samples
    oss::Client c;
    CHECK(c.connect("127.0.0.1", server.port()));
    CHECK(c.hello({{"name", "zero-check"}, {"proto_min", "1"}, {"proto_max", "2"}, {"streaming", "1"}}));
    bool gotOssZero = false;
    for (int i = 0; i < 40 && !gotOssZero; i++) {
        auto m = c.read(0.2);
        if (m && m->type == oss::Msg::Iq) {
            oss::IqHeader h;
            std::vector<oss::cfloat> x;
            CHECK(oss::decodeIq(m->payload.data(), m->payload.size(), h, x));
            bool allZero = !x.empty();
            for (const auto& s : x) if (s.real() != 0.0f || s.imag() != 0.0f) { allZero = false; break; }
            CHECK(allZero);
            gotOssZero = true;
        }
    }
    CHECK(gotOssZero);

    // SpyServer client in Uint8 mode sees all 128 bytes (signed 0)
    int fd = connectLoopback(server.port());
    CHECK(fd >= 0);
    uint32_t devFc = 0, iqFc = 0;
    CHECK(spyHello(fd, "ZeroSpy", devFc, iqFc));
    CHECK(spySet(fd, 0, 1));   // IQ only
    CHECK(spySet(fd, 100, 1)); // Uint8
    CHECK(spySet(fd, 102, 0)); // Full IQ
    CHECK(spySet(fd, 1, 1));   // StreamingEnabled = 1
    bool gotSpyZero = false;
    const auto end = steady_clock::now() + 3s;
    while (!gotSpyZero && steady_clock::now() < end) {
        uint8_t hdr[20];
        if (!recvExact(fd, hdr, 20, 1000)) break;
        const uint32_t id = get32(hdr + 4) & 0xFFFFu;
        const uint32_t st = get32(hdr + 8);
        const uint32_t sz = get32(hdr + 16);
        std::vector<uint8_t> body(sz);
        if (sz && !recvExact(fd, body.data(), sz, 1000)) break;
        if (st == 1 && id == 100 && sz > 0) {
            bool all128 = true;
            for (uint8_t b : body) if (b != 128) { all128 = false; break; }
            CHECK(all128);
            gotSpyZero = true;
        }
    }
    CHECK(gotSpyZero);
    close(fd);
}
