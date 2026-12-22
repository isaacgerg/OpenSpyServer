// SPDX-License-Identifier: AGPL-3.0-only
#include "webui.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace oss::web {

namespace {

std::string toLower(std::string_view s)
{
    std::string out(s);
    for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

std::string fmtDouble(double v, int prec = 3)
{
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", prec, v);
    return buf;
}

} // namespace

HttpParse parseHttpRequest(const uint8_t* data, size_t n, HttpRequest& out, size_t& consumed)
{
    consumed = 0;
    std::string_view sv(reinterpret_cast<const char*>(data), n);
    const size_t hdrEnd = sv.find("\r\n\r\n");
    if (hdrEnd == std::string_view::npos) {
        if (n > MaxHttpHeaderBytes) return HttpParse::Bad;
        return HttpParse::NeedMore;
    }
    if (hdrEnd > MaxHttpHeaderBytes) return HttpParse::Bad;

    out = HttpRequest{};
    const size_t lineEnd = sv.find("\r\n");
    const std::string_view reqLine = sv.substr(0, lineEnd);
    const size_t sp1 = reqLine.find(' ');
    if (sp1 == std::string_view::npos) return HttpParse::Bad;
    const size_t sp2 = reqLine.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) return HttpParse::Bad;

    out.method = std::string(reqLine.substr(0, sp1));
    std::string_view rawPath = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
    if (const size_t q = rawPath.find('?'); q != std::string_view::npos) rawPath = rawPath.substr(0, q);
    out.path = std::string(rawPath);

    size_t pos = lineEnd + 2;
    while (pos < hdrEnd) {
        const size_t next = sv.find("\r\n", pos);
        const std::string_view line = sv.substr(pos, next - pos);
        pos = next + 2;
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        out.headers[toLower(trim(line.substr(0, colon)))] = std::string(trim(line.substr(colon + 1)));
    }

    size_t contentLen = 0;
    if (auto it = out.headers.find("content-length"); it != out.headers.end()) {
        char* end = nullptr;
        const unsigned long v = std::strtoul(it->second.c_str(), &end, 10);
        if (!end || *end != '\0' || v > MaxHttpBodyBytes) return HttpParse::Bad;
        contentLen = size_t(v);
    }

    const size_t total = hdrEnd + 4 + contentLen;
    if (n < total) return HttpParse::NeedMore;
    out.body.assign(reinterpret_cast<const char*>(data + hdrEnd + 4), contentLen);
    consumed = total;
    return HttpParse::Ok;
}

std::string httpResponse(int statusCode, const char* statusText, const char* contentType,
                         std::string_view body, const char* extraHeaders)
{
    std::string r = "HTTP/1.1 " + std::to_string(statusCode) + " " + statusText + "\r\n";
    r += "Content-Type: ";
    r += contentType;
    r += "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    r += "Cache-Control: no-store\r\n";
    if (extraHeaders && *extraHeaders) r += extraHeaders;
    r += "Connection: close\r\n\r\n";
    r.append(body.data(), body.size());
    return r;
}

std::string sseHeaders()
{
    return "HTTP/1.1 200 OK\r\n"
           "Content-Type: text/event-stream\r\n"
           "Cache-Control: no-cache\r\n"
           "Connection: keep-alive\r\n"
           "X-Accel-Buffering: no\r\n\r\n";
}

std::string sseEvent(std::string_view json)
{
    std::string out;
    out.reserve(json.size() + 8);
    out += "data: ";
    out.append(json.data(), json.size());
    out += "\n\n";
    return out;
}

std::string jsonEscape(std::string_view s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", unsigned(c));
                out += buf;
            } else {
                out += char(c);
            }
            break;
        }
    }
    return out;
}

bool parseFlatJsonObject(std::string_view json, std::map<std::string, std::string>& out)
{
    out.clear();
    size_t i = 0;
    const size_t n = json.size();
    auto skipWs = [&] {
        while (i < n && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) i++;
    };
    auto parseString = [&](std::string& dst) -> bool {
        if (i >= n || json[i] != '"') return false;
        i++;
        dst.clear();
        while (i < n) {
            char c = json[i++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i >= n) return false;
                char e = json[i++];
                switch (e) {
                case '"': dst += '"'; break;
                case '\\': dst += '\\'; break;
                case '/': dst += '/'; break;
                case 'n': dst += '\n'; break;
                case 'r': dst += '\r'; break;
                case 't': dst += '\t'; break;
                default: dst += e; break;
                }
            } else {
                dst += c;
            }
        }
        return false;
    };

    skipWs();
    if (i >= n || json[i] != '{') return false;
    i++;
    skipWs();
    if (i < n && json[i] == '}') return true;

    while (i < n) {
        skipWs();
        std::string key;
        if (!parseString(key)) return false;
        skipWs();
        if (i >= n || json[i] != ':') return false;
        i++;
        skipWs();
        if (i >= n) return false;

        std::string val;
        if (json[i] == '"') {
            if (!parseString(val)) return false;
        } else {
            const size_t start = i;
            while (i < n && json[i] != ',' && json[i] != '}' &&
                   json[i] != ' ' && json[i] != '\t' && json[i] != '\r' && json[i] != '\n') {
                i++;
            }
            if (i == start) return false;
            val.assign(json.substr(start, i - start));
        }
        out[key] = val;
        skipWs();
        if (i >= n) return false;
        if (json[i] == '}') return true;
        if (json[i] != ',') return false;
        i++;
    }
    return false;
}

std::string extractAuthToken(const HttpRequest& req)
{
    if (auto it = req.headers.find("x-auth-token"); it != req.headers.end() && !it->second.empty()) {
        return it->second;
    }
    if (auto it = req.headers.find("authorization"); it != req.headers.end()) {
        const std::string& v = it->second;
        if (v.size() > 7 && toLower(std::string_view(v).substr(0, 7)) == "bearer ") {
            return std::string(trim(std::string_view(v).substr(7)));
        }
    }
    return {};
}

bool fromOwnPage(const HttpRequest& req, const std::vector<std::string>& names)
{
    const auto host = req.headers.find("host"), origin = req.headers.find("origin");
    const std::string full = host == req.headers.end() ? "" : toLower(host->second);
    if (origin != req.headers.end()) {
        const std::string from = toLower(origin->second);
        if (full.empty() || (from != "http://" + full && from != "https://" + full)) return false;
    }
    if (full.empty()) return true;                                       // no browser leaves it out
    if (full.front() == '[') return true;                                // an IPv6 address
    std::string name = full.substr(0, full.find(':'));
    if (!name.empty() && name.back() == '.') name.pop_back();
    if (name.find('.') == std::string::npos) return true;                // localhost, raspberrypi
    const size_t dot = name.rfind('.');
    if (name.find_first_not_of("0123456789", dot + 1) == std::string::npos) return true;      // no name ends in a number
    for (const char* local : {".local", ".lan", ".home", ".internal", ".localhost", ".localdomain", ".home.arpa"})
        if (name.size() > std::strlen(local) && name.compare(name.size() - std::strlen(local), std::string::npos, local) == 0) return true;
    for (const auto& known : names) if (name == toLower(known)) return true;
    return false;
}

std::string serializeStateJson(const StateSnapshot& st)
{
    std::string j = "{";
    j += "\"server\":\"" + jsonEscape(st.serverVersion) + "\",";
    j += "\"device\":\"" + jsonEscape(st.deviceName) + "\",";
    j += "\"serial\":\"" + jsonEscape(st.serial) + "\",";
    j += "\"firmware\":\"" + jsonEscape(st.firmware) + "\",";
    j += "\"station\":\"" + jsonEscape(st.station) + "\",";
    j += "\"antenna\":\"" + jsonEscape(st.antenna) + "\",";
    j += "\"radio_running\":" + std::string(st.radioRunning ? "true" : "false") + ",";
    j += "\"centre_hz\":" + fmtDouble(st.centreHz, 0) + ",";
    j += "\"rate\":" + std::to_string(st.rate) + ",";
    j += "\"rates\":[";
    for (size_t i = 0; i < st.rates.size(); i++) {
        if (i) j += ',';
        j += std::to_string(st.rates[i]);
    }
    j += "],";
    j += "\"min_hz\":" + fmtDouble(st.minHz, 0) + ",";
    j += "\"max_hz\":" + fmtDouble(st.maxHz, 0) + ",";
    j += "\"att_db\":" + fmtDouble(st.attDb, 1) + ",";
    j += "\"gain\":" + fmtDouble(st.attDb, 1) + ",";
    j += "\"agc\":" + std::string(st.agc ? "true" : "false") + ",";
    j += "\"lna\":" + std::string(st.lna ? "true" : "false") + ",";
    j += "\"bias_t\":" + std::string(st.lna ? "true" : "false") + ",";
    j += "\"quality\":\"" + jsonEscape(st.quality) + "\",";
    j += "\"coding\":\"" + jsonEscape(st.coding) + "\",";
    j += "\"buffer_seconds\":" + fmtDouble(st.bufferSeconds, 2) + ",";
    j += "\"fft_size\":" + std::to_string(st.fftSize) + ",";
    j += "\"fft_fps\":" + std::to_string(st.fftFps) + ",";
    j += "\"allow_control\":" + std::string(st.allowControl ? "true" : "false") + ",";
    j += "\"read_only\":" + std::string(st.readOnly ? "true" : "false") + ",";
    j += "\"auth_required\":" + std::string(st.authRequired ? "true" : "false") + ",";
    j += "\"radio_lost\":" + std::to_string(st.radioLost) + ",";
    j += "\"rf_clipped\":" + std::to_string(st.rfClipped) + ",";
    j += "\"total_tx_mbps\":" + fmtDouble(st.totalTxMbps, 3) + ",";
    j += "\"stream_mbps\":" + fmtDouble(st.streamMbps, 3) + ",";
    j += "\"bits_per_sample\":" + fmtDouble(st.bitsPerSample, 2) + ",";
    j += "\"encode_ms\":" + fmtDouble(st.encodeMs, 3) + ",";
    j += "\"psd_db\":[";
    for (size_t i = 0; i < st.psdDb.size(); i++) {
        if (i) j += ',';
        j += fmtDouble(st.psdDb[i], 1);
    }
    j += "],";
    j += "\"budget_samples\":" + std::to_string(st.budgetSamples) + ",\"budget_free_rate\":" + std::to_string(st.budgetFreeRate) + ",";
    j += "\"clients\":[";
    for (size_t i = 0; i < st.clients.size(); i++) {
        if (i) j += ',';
        const auto& c = st.clients[i];
        j += "{";
        j += "\"id\":" + std::to_string(c.id) + ",";
        j += "\"peer\":\"" + jsonEscape(c.peer) + "\",";
        j += "\"protocol\":\"" + jsonEscape(c.protocol) + "\",";
        j += "\"name\":\"" + jsonEscape(c.name) + "\",";
        j += "\"format\":\"" + jsonEscape(c.format) + "\",";
        j += "\"can_control\":" + std::string(c.canControl ? "true" : "false") + ",";
        j += "\"home\":" + std::string(c.home ? "true" : "false") + ",";
        j += "\"fft_only\":" + std::string(c.fftOnly ? "true" : "false") + ",";
        j += "\"samples_today\":" + std::to_string(c.samplesToday) + ",";
        j += "\"budget_used\":" + std::to_string(c.budgetUsed) + ",";
        j += "\"streaming\":" + std::string(c.streaming ? "true" : "false") + ",";
        j += "\"rate\":" + std::to_string(c.rate) + ",";
        j += "\"decimation\":" + std::to_string(c.decimation) + ",";
        j += "\"tx_kbps\":" + fmtDouble(c.txMbps * 1000.0, 1) + ",";
        j += "\"tx_mbps\":" + fmtDouble(c.txMbps, 3) + ",";
        j += "\"dropped_samples\":" + std::to_string(c.droppedSamples) + ",";
        j += "\"queue_fill_pct\":" + fmtDouble(c.queueFillPct, 1) + ",";
        j += "\"history_step_sec\":" + std::to_string(c.historyStepSec) + ",";
        j += "\"tx_history\":[";
        for (size_t k = 0; k < c.txHistoryMbps.size(); k++) {
            if (k) j += ',';
            j += fmtDouble(c.txHistoryMbps[k], 3);
        }
        j += "]}";
    }
    j += "],\"events\":[";
    for (size_t i = 0; i < st.events.size(); i++) {
        if (i) j += ',';
        const auto& ev = st.events[i];
        j += "{\"ts\":\"" + jsonEscape(ev.ts) + "\",\"ip\":\"" + jsonEscape(ev.ip) + "\",\"msg\":\"" + jsonEscape(ev.msg) + "\"}";
    }
    j += "]}";
    return j;
}

std::string_view dashboardHtml()
{
    static constexpr std::string_view Html = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>OpenSpyServer</title>
<style>
:root{--bg:#0f1419;--panel:#182028;--line:#2a3542;--fg:#e6edf3;--muted:#8b98a8;--accent:#3b82f6;--ok:#22c55e;--warn:#f59e0b}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.45 system-ui,-apple-system,sans-serif;padding:20px;max-width:1100px;margin:0 auto}
header{display:flex;justify-content:space-between;align-items:baseline;border-bottom:1px solid var(--line);padding-bottom:12px;margin-bottom:18px}
h1{font-size:18px;margin:0}
.badge{font-size:12px;padding:3px 8px;border-radius:999px;background:var(--panel);border:1px solid var(--line)}
.badge.on{border-color:var(--ok);color:var(--ok)}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(170px,1fr));gap:10px;margin-bottom:18px}
.card{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:12px}
.card .k{font-size:11px;text-transform:uppercase;color:var(--muted);letter-spacing:.04em}
.card .v{font-size:18px;font-weight:600;margin-top:4px;font-variant-numeric:tabular-nums}
section{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:14px;margin-bottom:18px}
h2{font-size:14px;margin:0 0 12px 0;color:var(--muted);text-transform:uppercase;letter-spacing:.04em}
table{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums}
th,td{text-align:left;padding:7px 8px;border-bottom:1px solid var(--line);font-size:13px}
th{color:var(--muted);font-weight:500}
.form{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:10px;align-items:end}
label{display:flex;flex-direction:column;gap:4px;font-size:12px;color:var(--muted)}
input,select,button{background:var(--bg);color:var(--fg);border:1px solid var(--line);border-radius:6px;padding:7px 9px;font-size:13px}
button{background:var(--accent);border-color:var(--accent);color:#fff;font-weight:600;cursor:pointer}
button:disabled{opacity:.5;cursor:not-allowed}
.msg{margin-top:10px;font-size:12px;color:var(--muted)}
.logbox{max-height:240px;overflow-y:auto;font:12px/1.5 ui-monospace,SFMono-Regular,Menlo,monospace;background:var(--bg);border:1px solid var(--line);border-radius:6px;padding:8px 10px}
.logrow{display:grid;grid-template-columns:72px 145px 1fr;gap:10px;padding:2px 0;border-bottom:1px solid rgba(42,53,66,.45)}
.logrow:last-child{border-bottom:none}
.logts{color:var(--muted)}
.logip{color:var(--accent)}
.bar{display:inline-block;width:80px;height:8px;border-radius:4px;background:var(--line);overflow:hidden;margin-right:8px;vertical-align:middle}
.bar i{display:block;height:100%}
.canban{cursor:pointer;justify-self:start}
.canban:hover{text-decoration:underline}
.btn-sm{padding:3px 8px;font-size:12px;background:#dc2626;border-color:#dc2626}
.btn-sm:hover:not(:disabled){background:#b91c1c}
.chartbox{background:var(--bg);border:1px solid var(--line);border-radius:6px;padding:8px 10px}
.chartbox svg{display:block;width:100%;height:170px}
.legend{display:flex;flex-wrap:wrap;gap:14px;margin-top:8px;font-size:12px;color:var(--muted)}
.swatch{display:inline-block;width:10px;height:10px;border-radius:2px;margin-right:6px;vertical-align:middle}
</style>
</head>
<body>
<header>
  <div><h1 id="title">OpenSpyServer</h1><div id="sub" style="color:var(--muted);font-size:12px">Connecting...</div></div>
  <span id="status" class="badge">Disconnected</span>
</header>
<div class="grid">
  <div class="card"><div class="k">Centre Frequency</div><div class="v" id="freq">-</div></div>
  <div class="card"><div class="k">Sample Rate (BW)</div><div class="v" id="rate">-</div></div>
  <div class="card"><div class="k">Band Span (Min – Max)</div><div class="v" id="span" style="font-size:15px">-</div></div>
  <div class="card"><div class="k">Total Outbound</div><div class="v" id="tx">-</div></div>
  <div class="card"><div class="k">OpenShannon Stream</div><div class="v" id="oss">-</div></div>
  <div class="card"><div class="k">RF Overruns / Clipped</div><div class="v" id="rf">-</div></div>
  <div class="card"><div class="k">DSP Encode</div><div class="v" id="enc">-</div></div>
</div>
<section>
  <h2>Live Band PSD (32k FFT · 5 s)</h2>
  <div class="chartbox">
    <svg id="psd-svg" viewBox="0 0 920 155" preserveAspectRatio="none"></svg>
  </div>
</section>
<section>
  <h2>Connected Clients</h2>
  <table>
    <thead><tr><th>Peer</th><th>Protocol</th><th>Name</th><th>Format</th><th>Control</th><th>Rate</th><th>Bitrate</th><th>Dropped</th><th>Queue</th><th>Samples today</th><th>Daily budget</th><th>Action</th></tr></thead>
    <tbody id="clients"><tr><td colspan="12" style="color:var(--muted)">No clients connected</td></tr></tbody>
  </table>
</section>
<section>
  <h2>Client Traffic (Last 10 Minutes)</h2>
  <div class="chartbox">
    <svg id="traffic-svg" viewBox="0 0 920 170" preserveAspectRatio="none"></svg>
    <div id="traffic-legend" class="legend"><span>No active traffic history</span></div>
  </div>
</section>
<section id="ctrl-panel">
  <h2>Live Radio Control</h2>
  <form id="settings" class="form">
    <label>Centre (Hz)<input name="centre_hz" type="number" step="1"></label>
    <label>Sample Rate<select name="rate"></select></label>
    <label>Attenuation (dB)<input name="att_db" type="number" min="0" max="48" step="6"></label>
    <label>AGC<select name="agc"><option value="true">On</option><option value="false">Off</option></select></label>
    <label>Preamp / LNA<select name="lna"><option value="false">Off</option><option value="true">On</option></select></label>
    <label>Quality<input name="quality" type="text" placeholder="floor:6 or bits:16"></label>
    <label>Coding<select name="coding"><option value="auto">auto</option><option value="samples">samples</option><option value="transform">transform</option></select></label>
    <label>Buffer (s)<input name="buffer_seconds" type="number" min="0.5" max="60" step="0.5"></label>
    <label>FFT Size<select name="fft_size"><option value="512">512</option><option value="1024">1024</option><option value="2048">2048</option><option value="4096">4096</option><option value="8192">8192</option><option value="16384">16384</option><option value="32768">32768</option><option value="65536">65536</option></select></label>
    <label>FFT FPS<input name="fft_fps" type="number" min="1" max="60" step="1"></label>
    <label>Client Control<select name="allow_control"><option value="true">Allowed</option><option value="false">Locked</option></select></label>
    <label id="tok-wrap" style="display:none">Auth Token<input id="token" type="password" placeholder="Bearer token"></label>
    <button id="apply" type="submit">Apply</button>
  </form>
  <div class="msg" id="msg"></div>
</section>
<section id="dir-panel" style="display:none">
  <h2>Airspy Directory</h2>
  <form id="directory" class="form">
    <label>List this server publicly<select name="directory_enabled"><option value="false">Off</option><option value="true">On</option></select></label>
    <label>Antenna<input name="directory_antenna" type="text" maxlength="200"></label>
    <label>Location (lat, long)<input name="directory_location" type="text" placeholder="48.858, 2.294"></label>
    <label>Description<input name="directory_description" type="text" maxlength="200"></label>
    <label>Owner name (optional)<input name="directory_owner_name" type="text" maxlength="200" autocomplete="off"></label>
    <label>Owner e-mail (optional)<input name="directory_owner_email" type="text" maxlength="200" autocomplete="off"></label>
    <label>Outside listeners at a time<input name="directory_outside_max" type="number" min="0" step="1"></label>
    <label>Outside listeners may tune<select name="directory_outside_tune"><option value="false">No</option><option value="true">Yes</option></select></label>
    <label>Outside retunes per second<input name="directory_outside_tunes_per_sec" type="number" min="0" max="100" step="any" title="0 = no limit"></label>
    <button type="submit">Apply</button>
  </form>
  <div class="msg" id="dir-status"></div>
  <div class="msg">Everything typed here is public, and so is this network's internet address. An approximate location is enough.</div>
</section>
<section>
  <h2>Activity Log (UTC)</h2>
  <div id="log" class="logbox"><div style="color:var(--muted)">Waiting for events...</div></div>
  <div class="msg" id="ban-status">Click an address to ban it. Drag across it to copy it.</div>
</section>
<section id="usage-panel" style="display:none">
  <h2>Used Today (Outside Addresses)</h2>
  <table>
    <thead><tr><th>Address</th><th>Name</th><th>Samples</th><th>Daily budget</th><th>Last seen</th><th>Action</th></tr></thead>
    <tbody id="usage"></tbody>
  </table>
  <form id="budget" class="form" style="margin-top:14px">
    <label>Free up to (kS/s)<input name="free" type="number" min="0" step="any"></label>
    <label>Daily budget (billion samples, 0 = no limit)<input name="daily" type="number" min="0" step="any"></label>
    <button type="submit">Apply</button>
  </form>
  <div class="msg" id="budget-status"></div>
</section>
<section>
  <h2>Banned Addresses</h2>
  <table><tbody id="bans"><tr><td style="color:var(--muted)">Nobody is banned</td></tr></tbody></table>
</section>
<script>
const $=id=>document.getElementById(id);
const esc=v=>String(v||'').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');
const form=$('settings');
let dirty=false, ratesInit=false;
form.addEventListener('input',()=>dirty=true);
const fmtSamples=n=>n>=1e9?(n/1e9).toFixed(2)+' G':n>=1e6?(n/1e6).toFixed(1)+' M':(n/1e3).toFixed(0)+' k';
const fmtTime=sec=>sec>=5400?(sec/3600).toFixed(1)+' h':sec>=60?Math.round(sec/60)+' min':Math.round(sec)+' s';
function budgetBar(used,all){
  const p=Math.min(100,100*used/all);
  return '<span class="bar"><i style="width:'+p.toFixed(0)+'%;background:'+(p>=100?'#dc2626':p>=80?'#f59e0b':'#22c55e')+'"></i></span>'+(p>=100?'used up':p.toFixed(0)+'%');
}
function budgetText(c,s){
  if(c.home)return 'no limit (home)';
  if(!s.budget_samples)return 'no limit';
  if(c.fft_only||c.rate<=s.budget_free_rate)return 'free (narrow)'+(c.budget_used?', '+Math.min(100,100*c.budget_used/s.budget_samples).toFixed(0)+'% used':'');
  const left=s.budget_samples-c.budget_used;
  return budgetBar(c.budget_used,s.budget_samples)+(left>0?', '+fmtTime(left/c.rate)+' left':'');
}
// The server refuses to ban these.
const atHome=ip=>!/^\d+\.\d+\.\d+\.\d+$/.test(ip)||/^(10\.|192\.168\.|169\.254\.|172\.(1[6-9]|2\d|3[01])\.|127\.0\.0\.1$)/.test(ip);
// Redraws a list only when it changed, and never while text in it is selected, so that it can be copied.
function setList(el,html){
  if(el.drawn===html)return;
  const sel=getSelection();
  if(sel&&!sel.isCollapsed&&(el.contains(sel.anchorNode)||el.contains(sel.focusNode)))return;
  el.innerHTML=html;el.drawn=html;
}
function render(s){
  $('title').textContent=s.server||'OpenSpyServer';
  $('sub').textContent=[s.device||'No device',s.serial?('SN '+s.serial):'',s.station].filter(Boolean).join(' · ');
  const st=$('status');
  st.textContent=s.radio_running?'Radio Streaming':'Radio Idle';
  st.className='badge'+(s.radio_running?' on':'');
  $('freq').textContent=(s.centre_hz/1e6).toFixed(6)+' MHz';
  $('rate').textContent=(s.rate/1e3).toFixed(0)+' kS/s';
  const fMin=(s.centre_hz-s.rate/2)/1e6, fMax=(s.centre_hz+s.rate/2)/1e6;
  $('span').textContent=fMin.toFixed(3)+' – '+fMax.toFixed(3)+' MHz';
  renderPsd(s.psd_db||[],s.centre_hz,s.rate,s.radio_running);
  $('tx').textContent=s.total_tx_mbps.toFixed(2)+' Mbps';
  $('oss').textContent=s.stream_mbps.toFixed(2)+' Mbps ('+s.bits_per_sample.toFixed(1)+' b/s)';
  $('rf').textContent=s.radio_lost+' / '+s.rf_clipped;
  $('enc').textContent=s.encode_ms.toFixed(2)+' ms';
  $('tok-wrap').style.display=s.auth_required?'flex':'none';
  $('apply').disabled=!!s.read_only;
  if(!ratesInit&&s.rates&&s.rates.length){
    const sel=form.elements.rate;sel.innerHTML='';
    for(const r of s.rates){const o=document.createElement('option');o.value=r;o.textContent=(r/1e3)+' kS/s';sel.appendChild(o);}
    ratesInit=true;
  }
  if(!dirty){
    form.elements.centre_hz.value=s.centre_hz;
    if(ratesInit)form.elements.rate.value=s.rate;
    form.elements.att_db.value=s.att_db;
    form.elements.agc.value=String(s.agc);
    form.elements.lna.value=String(s.lna);
    form.elements.quality.value=s.quality;
    form.elements.coding.value=s.coding;
    form.elements.buffer_seconds.value=s.buffer_seconds;
    form.elements.fft_size.value=String(s.fft_size);
    form.elements.fft_fps.value=s.fft_fps;
    form.elements.allow_control.value=String(s.allow_control);
  }
  const fmtRate=mbps=>mbps>=1?mbps.toFixed(2)+' Mbps':(mbps*1000).toFixed(0)+' kbps';
  const tb=$('clients');
  if(!s.clients||!s.clients.length){setList(tb,'<tr><td colspan="12" style="color:var(--muted)">No clients connected</td></tr>');}
  else{setList(tb,s.clients.map(c=>'<tr><td>'+esc(c.peer)+'</td><td>'+esc(c.protocol)+'</td><td>'+esc(c.name)+'</td><td>'+esc(c.format||'-')+'</td><td>'+(c.can_control?'Yes':'No')+'</td><td>'+(c.rate/1e3).toFixed(1)+' kS/s'+(c.decimation?(' (/'+(1<<c.decimation)+')'):'')+'</td><td>'+fmtRate(c.tx_mbps)+'</td><td>'+c.dropped_samples+'</td><td>'+c.queue_fill_pct.toFixed(0)+'%</td><td>'+fmtSamples(c.samples_today)+'</td><td>'+budgetText(c,s)+'</td><td><button type="button" class="btn-sm" '+(s.read_only?'disabled ':'')+'onclick="disconnectClient('+c.id+')">Disconnect</button></td></tr>').join(''));}
  renderTrafficChart(s.clients||[]);
  const lg=$('log');
  if(s.events&&s.events.length){
    setList(lg,s.events.slice().reverse().map(e=>'<div class="logrow"><span class="logts">'+esc(e.ts)+'</span><span class="logip'+(atHome(e.ip)?'':' canban" title="Click to ban')+'">'+esc(e.ip)+'</span><span>'+esc(e.msg)+'</span></div>').join(''));
  }
}
const COLORS=['#22c55e','#3b82f6','#f59e0b','#a855f7','#ec4899','#14b8a6'];
function renderPsd(bins,fc,rate,running){
  const svg=$('psd-svg');
  const W=920, H=155, L=52, R=12, T=10, B=24, PW=W-L-R, PH=H-T-B;
  if(!running||!bins.length){
    svg.innerHTML='<text x="'+(W/2)+'" y="'+(H/2)+'" text-anchor="middle" fill="#8b98a8" font-size="12" font-family="system-ui,sans-serif">'+(running?'Waiting for spectrum...':'Radio idle — start a client stream to view live PSD')+'</text>';
    return;
  }
  let lo=1e9, hi=-1e9;
  for(const v of bins){if(v<lo)lo=v;if(v>hi)hi=v;}
  const yMin=Math.max(-140,Math.floor((lo-6)/10)*10);
  const yMax=Math.min(0,Math.max(yMin+30,Math.ceil((hi+8)/10)*10));
  let out='<defs><linearGradient id="psdg" x1="0" y1="0" x2="0" y2="1"><stop offset="0%" stop-color="#38bdf8" stop-opacity="0.35"/><stop offset="100%" stop-color="#38bdf8" stop-opacity="0.02"/></linearGradient></defs>';
  for(let i=0;i<=3;i++){
    const frac=i/3, y=T+PH*(1-frac), db=yMin+(yMax-yMin)*frac;
    out+='<line x1="'+L+'" y1="'+y.toFixed(1)+'" x2="'+(W-R)+'" y2="'+y.toFixed(1)+'" stroke="#233040" stroke-width="1"/>';
    out+='<text x="'+(L-6)+'" y="'+(y+4).toFixed(1)+'" text-anchor="end" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">'+db.toFixed(0)+' dB</text>';
  }
  const cx=L+PW/2;
  out+='<line x1="'+cx.toFixed(1)+'" y1="'+T+'" x2="'+cx.toFixed(1)+'" y2="'+(T+PH)+'" stroke="#3b82f6" stroke-width="1" stroke-dasharray="4,4" opacity="0.6"/>';
  const fMin=(fc-rate/2)/1e6, fMid=fc/1e6, fMax=(fc+rate/2)/1e6;
  out+='<text x="'+L+'" y="'+(H-5)+'" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">'+fMin.toFixed(3)+' MHz</text>';
  out+='<text x="'+cx.toFixed(1)+'" y="'+(H-5)+'" text-anchor="middle" fill="#93c5fd" font-size="10" font-family="ui-monospace,monospace">'+fMid.toFixed(3)+' MHz</text>';
  out+='<text x="'+(W-R)+'" y="'+(H-5)+'" text-anchor="end" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">'+fMax.toFixed(3)+' MHz</text>';
  const pts=[];
  const n=bins.length;
  for(let i=0;i<n;i++){
    const x=L+(i/(n-1))*PW;
    const norm=Math.max(0,Math.min(1,(bins[i]-yMin)/(yMax-yMin)));
    const y=T+PH*(1-norm);
    pts.push(x.toFixed(1)+','+y.toFixed(1));
  }
  const poly=L+','+(T+PH)+' '+pts.join(' ')+' '+(W-R)+','+(T+PH);
  out+='<polygon fill="url(#psdg)" points="'+poly+'"/>';
  out+='<polyline fill="none" stroke="#38bdf8" stroke-width="1.6" points="'+pts.join(' ')+'"/>';
  svg.innerHTML=out;
}
function renderTrafficChart(clients){
  const svg=$('traffic-svg'), leg=$('traffic-legend');
  const W=920, H=170, L=58, R=12, T=12, B=24, PW=W-L-R, PH=H-T-B;
  const active=clients.filter(c=>c.tx_history&&c.tx_history.length);
  if(!active.length){
    svg.innerHTML='<text x="'+(W/2)+'" y="'+(H/2)+'" text-anchor="middle" fill="#8b98a8" font-size="12" font-family="system-ui,sans-serif">Waiting for client traffic...</text>';
    leg.innerHTML='<span>No active clients</span>';
    return;
  }
  let maxVal=0.1;
  for(const c of active)for(const v of c.tx_history)if(v>maxVal)maxVal=v;
  maxVal*=1.12;
  let out='';
  for(let i=0;i<=3;i++){
    const frac=i/3, y=T+PH*(1-frac), val=maxVal*frac;
    const lbl=val>=1?val.toFixed(1)+'M':Math.round(val*1000)+'k';
    out+='<line x1="'+L+'" y1="'+y.toFixed(1)+'" x2="'+(W-R)+'" y2="'+y.toFixed(1)+'" stroke="#233040" stroke-width="1"/>';
    out+='<text x="'+(L-6)+'" y="'+(y+4).toFixed(1)+'" text-anchor="end" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">'+lbl+'</text>';
  }
  out+='<text x="'+L+'" y="'+(H-5)+'" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">-10m</text>';
  out+='<text x="'+(L+PW/2)+'" y="'+(H-5)+'" text-anchor="middle" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">-5m</text>';
  out+='<text x="'+(W-R)+'" y="'+(H-5)+'" text-anchor="end" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">now</text>';
  const legItems=[];
  active.forEach((c,idx)=>{
    const col=COLORS[idx%COLORS.length];
    const hist=c.tx_history, step=c.history_step_sec||1, n=hist.length;
    const pts=[];
    for(let i=0;i<n;i++){
      const ageSec=(n-1-i)*step;
      const x=W-R-Math.min(1,ageSec/600)*PW;
      const y=T+PH*(1-Math.min(1,hist[i]/maxVal));
      pts.push(x.toFixed(1)+','+y.toFixed(1));
    }
    if(pts.length===1){
      const [cx,cy]=pts[0].split(',');
      out+='<circle cx="'+cx+'" cy="'+cy+'" r="3.5" fill="'+col+'"/>';
    }else{
      out+='<polyline fill="none" stroke="'+col+'" stroke-width="2" points="'+pts.join(' ')+'"/>';
    }
    const fmt=c.tx_mbps>=1?c.tx_mbps.toFixed(2)+' Mbps':(c.tx_mbps*1000).toFixed(0)+' kbps';
    legItems.push('<span><span class="swatch" style="background:'+col+'"></span>'+esc(c.peer)+' · '+esc(c.protocol)+' ('+esc(c.name)+') — <strong style="color:var(--fg)">'+fmt+'</strong></span>');
  });
  svg.innerHTML=out;
  leg.innerHTML=legItems.join('');
}
async function disconnectClient(id){
  const headers={'Content-Type':'application/json'};
  const tok=$('token').value.trim();
  if(tok)headers['Authorization']='Bearer '+tok;
  try{
    const r=await fetch('/api/disconnect',{method:'POST',headers,body:JSON.stringify({id})});
    const txt=await r.text();
    $('msg').textContent=r.ok?'Client #'+id+' disconnected.':'Error '+r.status+': '+txt;
    if(r.ok)render(JSON.parse(txt));
  }catch(err){$('msg').textContent='Request failed: '+err;}
}
form.addEventListener('submit',async e=>{
  e.preventDefault();
  const payload={
    centre_hz:Number(form.elements.centre_hz.value),
    rate:Number(form.elements.rate.value),
    att_db:Number(form.elements.att_db.value),
    agc:form.elements.agc.value==='true',
    lna:form.elements.lna.value==='true',
    quality:form.elements.quality.value.trim(),
    coding:form.elements.coding.value,
    buffer_seconds:Number(form.elements.buffer_seconds.value),
    fft_size:Number(form.elements.fft_size.value),
    fft_fps:Number(form.elements.fft_fps.value),
    allow_control:form.elements.allow_control.value==='true'
  };
  const headers={'Content-Type':'application/json'};
  const tok=$('token').value.trim();
  if(tok)headers['Authorization']='Bearer '+tok;
  try{
    const r=await fetch('/api/settings',{method:'POST',headers,body:JSON.stringify(payload)});
    const txt=await r.text();
    $('msg').textContent=r.ok?'Settings applied.':'Error '+r.status+': '+txt;
    if(r.ok)dirty=false;
  }catch(err){$('msg').textContent='Request failed: '+err;}
});
const dform=$('directory');
let ddirty=false;
dform.addEventListener('input',()=>ddirty=true);
function dirHeaders(){
  const h={'Content-Type':'application/json'}, tok=$('token').value.trim();
  if(tok)h['Authorization']='Bearer '+tok;
  return h;
}
function renderDirectory(d){
  $('dir-panel').style.display='';
  if(!ddirty)for(const el of dform.elements)if(el.name)el.value=String(d[el.name]);
  dform.elements.directory_outside_max.max=d.max_clients-1;
  $('dir-status').textContent=!d.directory_enabled?'Not listed.':!d.status?'Sending the listing...':'At '+new Date(d.time*1000).toLocaleTimeString()+': '+d.status+'.';
}
async function pollDirectory(){
  try{const r=await fetch('/api/directory',{headers:dirHeaders()});if(r.ok)renderDirectory(await r.json());}catch(_){}
}
dform.addEventListener('submit',async e=>{
  e.preventDefault();
  const payload={};
  for(const el of dform.elements)if(el.name)payload[el.name]=el.value;
  try{
    const r=await fetch('/api/directory',{method:'POST',headers:dirHeaders(),body:JSON.stringify(payload)});
    const d=await r.json();
    if(r.ok){ddirty=false;renderDirectory(d);}else $('dir-status').textContent='Not applied: '+d.error;
  }catch(err){$('dir-status').textContent='Request failed: '+err;}
});
const bform=$('budget');
let bdirty=false;
function budgetHours(){
  const n=Number(bform.elements.daily.value)*1e9;
  $('budget-status').textContent=(n>0?fmtTime(n/bform.rate)+' of the full band at '+(bform.rate/1e3)+' kS/s per address and day.':'No daily limit.')+' Streams up to '+bform.elements.free.value+' kS/s and the waterfall are free. The home network is never limited.';
}
bform.addEventListener('input',()=>{bdirty=true;budgetHours();});
function renderUsage(d){
  $('usage-panel').style.display='';
  bform.rate=d.rate;
  if(!bdirty){bform.elements.free.value=d.budget_free_rate/1e3;bform.elements.daily.value=d.budget_samples/1e9;budgetHours();}
  setList($('usage'),d.today.length?d.today.sort((a,b)=>b.counted-a.counted||b.samples-a.samples).map(u=>'<tr><td><span'+(atHome(u.ip)?'':' class="canban" title="Click to ban"')+'>'+esc(u.ip)+'</span></td><td>'+esc(u.name)+'</td><td>'+fmtSamples(u.samples)+'</td><td>'+(d.budget_samples?budgetBar(u.counted,d.budget_samples):'no limit')+'</td><td>'+new Date(u.last*1000).toLocaleTimeString()+'</td><td><button type="button" class="btn-sm" onclick="postUsage({reset:\''+esc(u.ip)+'\'})">Reset</button></td></tr>').join(''):'<tr><td colspan="6" style="color:var(--muted)">Nobody from outside today</td></tr>');
}
async function pollUsage(){
  try{const r=await fetch('/api/usage',{headers:dirHeaders()});if(r.ok)renderUsage(await r.json());}catch(_){}
}
async function postUsage(what){
  try{
    const r=await fetch('/api/usage',{method:'POST',headers:dirHeaders(),body:JSON.stringify(what)});
    const d=await r.json();
    if(r.ok){if(!what.reset)bdirty=false;renderUsage(d);}else $('budget-status').textContent='Not applied: '+d.error;
  }catch(err){$('budget-status').textContent='Request failed: '+err;}
}
bform.addEventListener('submit',e=>{
  e.preventDefault();
  postUsage({budget_samples:String(Math.round(Number(bform.elements.daily.value)*1e9)),budget_free_rate:String(Math.round(Number(bform.elements.free.value)*1e3))});
});
pollUsage();setInterval(pollUsage,3000);
function renderBans(d){
  setList($('bans'),!d.banned.length?'<tr><td style="color:var(--muted)">Nobody is banned</td></tr>':d.banned.map(ip=>'<tr><td>'+esc(ip)+'</td><td><button type="button" class="btn-sm" onclick="setBan(\''+esc(ip)+'\',false)">Remove</button></td></tr>').join(''));
}
async function pollBans(){
  try{const r=await fetch('/api/bans',{headers:dirHeaders()});if(r.ok)renderBans(await r.json());}catch(_){}
}
async function setBan(ip,banned){
  try{
    const r=await fetch('/api/bans',{method:'POST',headers:dirHeaders(),body:JSON.stringify({ip,banned})});
    const d=await r.json();
    $('ban-status').textContent=!r.ok?'Not changed: '+d.error:banned?ip+' is banned. To undo it, use Remove in the list below.':'The ban on '+ip+' is removed.';
    if(r.ok)renderBans(d);
  }catch(err){$('ban-status').textContent='Request failed: '+err;}
}
// A single click bans. A double click or a drag selects the address to copy it, so the click waits a moment to be sure.
let banTimer=0;
for(const list of ['log','usage'])$(list).addEventListener('click',e=>{
  clearTimeout(banTimer);
  const el=e.target.closest('.canban');
  if(!el||e.detail>1||!getSelection().isCollapsed)return;
  const ip=el.textContent;
  banTimer=setTimeout(()=>setBan(ip,true),400);
});
for(const list of ['log','usage'])$(list).addEventListener('dblclick',()=>clearTimeout(banTimer));
pollBans();setInterval(pollBans,3000);
pollDirectory();setInterval(pollDirectory,3000);
const es=new EventSource('/events');
es.onmessage=e=>{try{render(JSON.parse(e.data));}catch(_){}};
es.onerror=()=>{$('status').textContent='Reconnecting...';$('status').className='badge';};
fetch('/api/state').then(r=>r.json()).then(render).catch(()=>{});
</script>
</body>
</html>
)HTML";
    return Html;
}

} // namespace oss::web
