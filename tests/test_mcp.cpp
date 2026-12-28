// SPDX-License-Identifier: AGPL-3.0-only
// The MCP endpoint at /mcp: off until switched on, then the tools against the simulated radio (noise of sigma 0.001
// in I and Q, a carrier of 0.1 at 7 100 000 Hz and one of 0.003 at 7 130 000 Hz).
#include "check.h"
#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include "../src/json.h"
#include "serverproc.h"

using namespace std::chrono;
using oss::json::Json;

static std::string httpExchange(uint16_t port, const std::string& req, double seconds = 30)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { close(fd); return {}; }
    for (size_t at = 0; at < req.size();) { const ssize_t k = send(fd, req.data() + at, req.size() - at, 0); if (k <= 0) break; at += size_t(k); }
    std::string resp;
    char buf[65536];
    const auto end = steady_clock::now() + duration_cast<steady_clock::duration>(duration<double>(seconds));
    for (;;) {
        const int left = int(duration_cast<milliseconds>(end - steady_clock::now()).count());
        if (left <= 0) break;
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, left) <= 0) break;
        const ssize_t k = recv(fd, buf, sizeof buf, 0);
        if (k <= 0) break;
        resp.append(buf, size_t(k));
    }
    close(fd);
    return resp;
}

static std::string post(uint16_t port, const std::string& path, const std::string& body, const std::string& extra = "")
{
    return httpExchange(port, "POST " + path + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n" + extra +
                          "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
}

static std::string bodyOf(const std::string& resp) { const size_t at = resp.find("\r\n\r\n"); return at == std::string::npos ? std::string() : resp.substr(at + 4); }

static Json parse(const std::string& s) { auto j = oss::json::JsonParser(s).parse(); return j ? *j : Json(); }

/// A tool's answer: its text parsed as JSON, and whether it failed. The picture, if any, in png.
struct ToolOut { Json text; bool failed = true; std::string raw, png; };
static ToolOut call(uint16_t port, const std::string& tool, const std::string& args, const std::string& extra = "")
{
    ToolOut o;
    o.raw = bodyOf(post(port, "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"" + tool + "\",\"arguments\":" + args + "}}", extra));
    const Json r = parse(o.raw);
    const Json* res = r.get("result");
    if (!res) return o;
    o.failed = res->get("isError") && res->get("isError")->boolean();
    if (const Json* c = res->get("content"); c && c->array() && !c->array()->empty()) {
        const std::string t = (*c->array())[0].get("text") ? (*c->array())[0].get("text")->string() : std::string();
        o.text = parse(t);
        if (o.text.isNull()) o.text = Json(t);
        if (c->array()->size() > 1 && (*c->array())[1].get("data")) o.png = (*c->array())[1].get("data")->string();
    }
    return o;
}

static void switchOn(uint16_t port) { post(port, "/api/mcp", "{\"mcp_enabled\":\"true\"}"); }

TEST(mcpIsOffUntilSwitchedOnAndThenSpeaksJsonRpc)
{
    ServerProcess server;
    CHECK(post(server.port(), "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}").find("404 Not Found") != std::string::npos);
    const std::string on = post(server.port(), "/api/mcp", "{\"mcp_enabled\":\"true\"}");
    CHECK(on.find("\"mcp_enabled\":true") != std::string::npos);
    const Json init = parse(bodyOf(post(server.port(), "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}}")));
    CHECK(init.get("result") && init.get("result")->get("protocolVersion")->string() == "2025-06-18");
    CHECK(post(server.port(), "/mcp", "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}").find("202 Accepted") != std::string::npos);
    const Json list = parse(bodyOf(post(server.port(), "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}")));
    std::string names;
    if (const Json* r = list.get("result"); r && r->get("tools") && r->get("tools")->array())
        for (auto& t : *r->get("tools")->array()) names += t.get("name")->string() + " ";
    CHECK_MSG(names == "radio_info spectrum capture_iq clients usage ", "%s", names.c_str());
    CHECK(bodyOf(post(server.port(), "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"nope\"}")).find("-32601") != std::string::npos);
    CHECK(post(server.port(), "/mcp", "not json").find("400 Bad Request") != std::string::npos);
    CHECK(httpExchange(server.port(), "GET /mcp HTTP/1.1\r\nHost: localhost\r\n\r\n").find("405") != std::string::npos);
    // and off again
    post(server.port(), "/api/mcp", "{\"mcp_enabled\":\"false\"}");
    CHECK(post(server.port(), "/mcp", "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}").find("404 Not Found") != std::string::npos);
}

TEST(mcpRadioInfoSaysWhatTheRadioCanDo)
{
    ServerProcess server;
    switchOn(server.port());
    const ToolOut o = call(server.port(), "radio_info", "{}");
    CHECK_MSG(!o.failed, "%s", o.raw.c_str());
    const Json* info = o.text.get("info");
    CHECK(info && info->get("device")->string() == "Simulated radio");
    CHECK(info && info->get("rates") && info->get("rates")->array() && info->get("rates")->array()->size() == 7);
    CHECK(info && info->get("max_hz")->number() == 260e6);
    CHECK(o.text.get("state") && o.text.get("state")->get("att_db")->isNumber());
    CHECK(o.text.get("may_tune") && o.text.get("may_tune")->boolean());
}

TEST(mcpSpectrumFindsTheCarriersAtTheirLevels)
{
    ServerProcess server;
    switchOn(server.port());
    const ToolOut o = call(server.port(), "spectrum", "{\"centre_hz\":7100000,\"rate\":192000,\"seconds\":1}");
    CHECK_MSG(!o.failed, "%s", o.raw.substr(0, 400).c_str());
    CHECK(o.text.get("centre_hz") && o.text.get("centre_hz")->number() == 7100000);
    const Json* sigs = o.text.get("signals");
    CHECK(sigs && sigs->array() && sigs->array()->size() == 2);
    if (sigs && sigs->array() && sigs->array()->size() == 2) {
        const Json& a = (*sigs->array())[0];
        const Json& b = (*sigs->array())[1];
        CHECK(std::fabs(a.get("peak_hz")->number() - 7100000) <= 50);
        CHECK(std::fabs(a.get("peak_dbfs")->number() + 20) <= 0.5);             // 0.1 is -20 dBFS
        CHECK(std::fabs(b.get("peak_hz")->number() - 7130000) <= 50);
        CHECK(std::fabs(b.get("peak_dbfs")->number() + 50.5) <= 0.5);           // 0.003 is -50.5 dBFS
        CHECK(a.get("on_fraction")->number() == 1);
    }
    CHECK(o.png.rfind("iVBORw0KGgo", 0) == 0);                                 // a PNG
}

TEST(mcpCapturesAPieceOfTheBandToDownload)
{
    ServerProcess server;
    switchOn(server.port());
    const ToolOut o = call(server.port(), "capture_iq", "{\"centre_hz\":7100000,\"rate\":192000,\"seconds\":0.5,\"frequency_hz\":7130000,\"bandwidth_hz\":5000}");
    CHECK_MSG(!o.failed, "%s", o.raw.substr(0, 400).c_str());
    const double rate = o.text.get("sample_rate") ? o.text.get("sample_rate")->number() : 0;
    CHECK(rate >= 5000 && rate < 10000);
    CHECK(o.text.get("centre_hz") && o.text.get("centre_hz")->number() == 7130000);
    CHECK(o.text.get("mean_power_dbfs") && std::fabs(o.text.get("mean_power_dbfs")->number() + 50.5) <= 1);   // the carrier, now at 0 Hz
    const std::string url = o.text.get("data_url") ? o.text.get("data_url")->string() : std::string();
    const size_t at = url.find("/mcp/files/");
    CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    const std::string got = httpExchange(server.port(), "GET " + url.substr(at) + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
    const std::string data = bodyOf(got);
    CHECK(got.find("200 OK") != std::string::npos);
    CHECK_MSG(data.size() == size_t(o.text.get("samples")->number()) * 8, "%zu bytes", data.size());
    // the samples: a carrier at 0 Hz, steady in power
    if (data.size() >= 800 * 8) {
        const float* x = reinterpret_cast<const float*>(data.data());
        double p = 0;
        for (size_t i = 400; i < 800; i++) p += double(x[2 * i]) * x[2 * i] + double(x[2 * i + 1]) * x[2 * i + 1];
        CHECK(std::fabs(10 * std::log10(p / 400) + 50.5) <= 1);
    }
    CHECK(httpExchange(server.port(), "GET /mcp/files/..%2fetc HTTP/1.1\r\nHost: localhost\r\n\r\n").find("404") != std::string::npos);
    CHECK(httpExchange(server.port(), "GET /mcp/files/../x HTTP/1.1\r\nHost: localhost\r\n\r\n").find("200 OK") == std::string::npos);
}

TEST(mcpShowsWhoIsConnected)
{
    ServerProcess server;
    switchOn(server.port());
    const ToolOut o = call(server.port(), "clients", "{}");
    CHECK_MSG(!o.failed, "%s", o.raw.substr(0, 400).c_str());
    CHECK(o.text.get("clients") && o.text.get("clients")->array());
    CHECK(o.text.get("daily_budgets") && o.text.get("daily_budgets")->object());
    const ToolOut u = call(server.port(), "usage", "{\"days\":30}");
    CHECK(!u.failed && u.text.get("listening_days")->number() == 30);
}

TEST(mcpRetunesOnlyForThoseWhoMayChangeSettings)
{
    ServerProcess server({"--web-token", "tok9"});
    post(server.port(), "/api/mcp", "{\"mcp_enabled\":\"true\"}", "Authorization: Bearer tok9\r\n");
    // from home without the token: it may look, not retune
    const ToolOut look = call(server.port(), "spectrum", "{\"seconds\":0.2}");
    CHECK_MSG(!look.failed, "%s", look.raw.substr(0, 300).c_str());
    const ToolOut tune = call(server.port(), "spectrum", "{\"centre_hz\":7000000,\"seconds\":0.2}");
    CHECK(tune.failed);
    CHECK(tune.text.string().find("may not change") != std::string::npos);
    const ToolOut ok = call(server.port(), "spectrum", "{\"centre_hz\":7000000,\"seconds\":0.2}", "Authorization: Bearer tok9\r\n");
    CHECK_MSG(!ok.failed && ok.text.get("centre_hz")->number() == 7000000, "%s", ok.raw.substr(0, 300).c_str());
}
