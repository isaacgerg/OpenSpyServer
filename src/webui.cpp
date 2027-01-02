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
    j += "\"att_steps\":[";
    for (size_t i = 0; i < st.attSteps.size(); i++) {
        if (i) j += ',';
        j += fmtDouble(st.attSteps[i], 1);
    }
    j += "],";
    j += "\"has_agc\":" + std::string(st.hasAgc ? "true" : "false") + ",";
    j += "\"has_lna\":" + std::string(st.hasLna ? "true" : "false") + ",";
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
    j += "\"hide_serial\":" + std::string(st.hideSerial ? "true" : "false") + ",";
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
        j += "\"place\":\"" + jsonEscape(c.place) + "\",";
        j += "\"format\":\"" + jsonEscape(c.format) + "\",";
        j += "\"packing\":\"" + jsonEscape(c.packing) + "\",";
        j += "\"tuned_hz\":" + fmtDouble(c.tunedHz, 0) + ",\"in_band\":" + (c.inBand ? "true" : "false") + ",\"connected_sec\":" + std::to_string(c.connectedSec) + ",";
        j += "\"can_control\":" + std::string(c.canControl ? "true" : "false") + ",";
        j += "\"control_given\":" + std::string(c.controlGiven ? "true" : "false") + ",";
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
        j += "{\"time\":" + std::to_string(ev.time) + ",\"ip\":\"" + jsonEscape(ev.ip) + "\",\"msg\":\"" + jsonEscape(ev.msg) + "\"}";
    }
    j += "]}";
    return j;
}

std::string_view dashboardHtml()
{
    // In pieces, because Visual C++ takes no more than 16 kB in one literal.
    static const std::string Html = std::string(R"HTML(<!DOCTYPE html>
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
header .right{display:flex;align-items:center;gap:8px}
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
.logrow{display:grid;grid-template-columns:72px 250px 1fr;gap:10px;padding:2px 0;border-bottom:1px solid rgba(42,53,66,.45)}
.logrow:last-child{border-bottom:none}
.logts{color:var(--muted)}
.logip{color:var(--accent)}
.logip small{display:block;color:var(--muted);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.live-dot{display:inline-block;width:9px;height:9px;border-radius:50%;background:#2fbf4a;box-shadow:0 0 5px 3px rgba(61,220,92,.55);margin-right:8px;vertical-align:middle}
.bar{display:inline-block;width:80px;height:8px;border-radius:4px;background:var(--line);overflow:hidden;margin-right:8px;vertical-align:middle}
.bar i{display:block;height:100%}
.btn-sm{padding:3px 8px;font-size:12px;background:#dc2626;border-color:#dc2626}
.btn-sm:hover:not(:disabled){background:#b91c1c}
.quiet,.quiet:hover:not(:disabled){background:var(--bg);border-color:var(--line);color:var(--fg)}
.quiet:hover:not(:disabled){border-color:var(--muted)}
td .btn-sm+.btn-sm{margin-left:6px}
td.act{white-space:nowrap}
.acts{display:inline-flex;flex-wrap:wrap;gap:4px 6px}
.acts .btn-sm+.btn-sm{margin-left:0}
td small{color:var(--muted)}
dialog{background:var(--panel);color:var(--fg);border:1px solid var(--line);border-radius:8px;padding:18px;max-width:400px}
dialog::backdrop{background:rgba(0,0,0,.6)}
dialog p{margin:0 0 16px}
dialog form{display:flex;justify-content:flex-end;gap:8px}
.chartbox{background:var(--bg);border:1px solid var(--line);border-radius:6px;padding:8px 10px}
.chartbox svg{display:block;width:100%;height:170px}
.legend{display:flex;flex-wrap:wrap;gap:14px;margin-top:8px;font-size:12px;color:var(--muted)}
#world{height:auto;aspect-ratio:920/363}
.mapbox{position:relative}
#world.zoomed{cursor:grab}
#world .halo{animation:halo 2s ease-in-out infinite}
@keyframes halo{50%{opacity:.6}}
.tip{position:absolute;display:none;pointer-events:none;max-width:320px;background:var(--panel);border:1px solid var(--line);border-radius:6px;padding:7px 10px;font-size:12px;z-index:2;overflow-wrap:anywhere}
.tip small{color:var(--muted)}
.hours{display:flex;flex-wrap:wrap;gap:18px;align-items:flex-start}
.hours .chartbox{flex:0 1 690px;min-width:0}
.hours .side{flex:1 1 260px}
#squares{height:auto}
#squares text{fill:var(--muted);font:11px system-ui,sans-serif}
.side h3{font-size:12px;font-weight:600;margin:0 0 4px;color:var(--muted)}
.side table{margin-bottom:16px}
.side td{padding:4px 8px 4px 0}
.side td:last-child{text-align:right}
.picks{display:flex;flex-wrap:wrap;gap:16px;margin-bottom:12px}
.seg{display:inline-flex}
.seg button{background:var(--bg);border-color:var(--line);color:var(--muted);border-radius:0;padding:4px 11px;font-size:12px;margin-left:-1px}
.seg button:first-child{border-radius:6px 0 0 6px}
.seg button:last-child{border-radius:0 6px 6px 0}
.seg button[aria-pressed=true]{background:var(--line);color:var(--fg)}
.level{display:inline-block;width:11px;height:11px;border-radius:2px;margin-left:3px;vertical-align:middle}
.swatch{display:inline-block;width:10px;height:10px;border-radius:2px;margin-right:6px;vertical-align:middle}
section{scroll-margin-top:56px}
nav.jump{position:sticky;top:0;z-index:3;display:flex;flex-wrap:wrap;gap:6px;background:var(--bg);padding:8px 0;margin:-8px 0 10px}
nav.jump a{color:var(--muted);text-decoration:none;font-size:12px;padding:6px 12px;border:1px solid var(--line);border-radius:999px}
nav.jump a:hover,nav.jump a:focus-visible{color:var(--fg);border-color:var(--muted)}
.badge.bad{border-color:#f87171;color:#fca5a5}
.ro-badge{display:none;border-color:var(--warn);color:var(--warn)}
body.ro .ro-badge{display:inline-block}
#lost{display:none;position:fixed;top:0;left:0;right:0;z-index:6;background:#7f1d1d;border-bottom:1px solid #f87171;color:#fff;padding:9px 16px;font-size:13px;text-align:center}
body.lost #lost{display:block}
body.lost .live{opacity:.45}
#say{display:none;position:fixed;left:50%;bottom:16px;transform:translateX(-50%);width:max-content;max-width:min(560px,calc(100vw - 32px));background:var(--panel);border:1px solid var(--muted);border-radius:8px;padding:10px 14px;font-size:13px;z-index:5;box-shadow:0 6px 24px rgba(0,0,0,.5)}
#say.err,.msg.err{color:#fca5a5}
#say.err{border-color:#f87171}
label.changed input,label.changed select{border-color:var(--accent)}
input[aria-invalid=true],select[aria-invalid=true]{border-color:#f87171}
.holder{display:inline-block;font-size:12px;padding:2px 8px;border-radius:999px;border:1px solid var(--ok);color:var(--ok);white-space:nowrap}
.formacts{display:flex;gap:8px}
.formacts button{flex:1}
.btn-sm.quiet{background:var(--bg);border-color:var(--line)}
.scrollx{overflow-x:auto}
#psd-svg{height:155px}
@media(max-width:700px){
body{padding:12px}
.grid{grid-template-columns:1fr 1fr}
#clients-table thead{display:none}
#clients tr[data-id]{display:grid;grid-template-columns:1fr 1fr;gap:6px 12px;padding:12px 0;border-bottom:1px solid var(--line)}
#clients tr[data-id] td{border:0;padding:0}
#clients td[data-l]::before{content:attr(data-l);display:block;font-size:12px;color:var(--muted)}
#clients td.wide{grid-column:1/-1}
#clients .acts{gap:8px}
#clients .btn-sm{padding:13px 14px;font-size:13px;min-height:44px}
.logrow{grid-template-columns:72px 1fr}
.logrow span:last-child{grid-column:1/-1}
.hours .chartbox{overflow-x:auto}
#squares{min-width:560px}
}
</style>
</head>
<body>
<header>
  <div><h1 id="title">OpenSpyServer</h1><div id="sub" style="color:var(--muted);font-size:12px">Connecting...</div></div>
  <div class="right"><button type="button" class="btn-sm quiet" id="clock" title="Changes every time on this page">Times: local</button><span class="badge ro-badge" title="The server was started with --web-readonly: nothing can be changed from this page">Read-only</span><span id="status" class="badge">Connecting...</span></div>
</header>
<div id="lost" role="alert"></div>
<nav class="jump" aria-label="Parts of this page"><a href="#now">Now</a><a href="#visitors-panel">People</a><a href="#listening-panel">History</a><a href="#dir-panel">Settings</a></nav>
<div class="grid live">
  <div class="card"><div class="k">Centre Frequency</div><div class="v" id="freq">-</div></div>
  <div class="card"><div class="k">Sample Rate (BW)</div><div class="v" id="rate">-</div></div>
  <div class="card"><div class="k">Band Span (Min – Max)</div><div class="v" id="span" style="font-size:15px">-</div></div>
  <div class="card"><div class="k">Total Outbound</div><div class="v" id="tx">-</div></div>
  <div class="card"><div class="k">OpenShannon Stream</div><div class="v" id="oss">-</div></div>
  <div class="card"><div class="k">RF Overruns / Clipped</div><div class="v" id="rf">-</div></div>
  <div class="card"><div class="k">DSP Encode</div><div class="v" id="enc">-</div></div>
</div>
<section id="now" class="live">
  <h2>Live Band PSD (32k FFT · 5 s)</h2>
  <div class="chartbox">
    <svg id="psd-svg" viewBox="0 0 920 155" preserveAspectRatio="none"></svg>
  </div>
</section>
<section id="clients-panel" class="live" style="overflow-x:auto">
  <h2>Connected Clients</h2>
  <table id="clients-table">
    <thead><tr><th>Peer and location</th><th>Name</th><th>Listening to</th><th>Format and codec</th><th>Control</th><th>Rate</th><th>Bitrate</th><th>Dropped</th><th>Queue</th><th>Samples today</th><th>Daily budget</th><th>Action</th></tr></thead>
    <tbody id="clients"><tr><td colspan="12" style="color:var(--muted)">No clients connected</td></tr></tbody>
  </table>
</section>
<section id="ctrl-panel">
  <h2>Live Radio Control</h2>
  <form id="settings" class="form">
    <label>Centre (Hz)<input name="centre_hz" type="number" step="1"></label>
    <label>Sample Rate<select name="rate"></select></label>
    <label>Attenuation (dB)<select name="att_db"></select></label>
    <label>AGC<select name="agc"><option value="true">On</option><option value="false">Off</option></select></label>
)HTML")
    + std::string(R"HTML(    <label>Preamp / LNA<select name="lna"><option value="false">Off</option><option value="true">On</option></select></label>
    <label>Quality<input name="quality" type="text" placeholder="floor:6 or bits:16"></label>
    <label>Coding<select name="coding"><option value="auto">auto</option><option value="samples">samples</option><option value="transform">transform</option></select></label>
    <label>Buffer (s)<input name="buffer_seconds" type="number" min="0.5" max="60" step="0.5"></label>
    <label>FFT Size<select name="fft_size"><option value="512">512</option><option value="1024">1024</option><option value="2048">2048</option><option value="4096">4096</option><option value="8192">8192</option><option value="16384">16384</option><option value="32768">32768</option><option value="65536">65536</option></select></label>
    <label>FFT FPS<input name="fft_fps" type="number" min="1" max="60" step="1"></label>
    <label>Client Control<select name="allow_control"><option value="true">Allowed</option><option value="false">Locked</option></select></label>
    <label title="Keep the radio's serial number from SDR clients and from pages outside the home network">Serial Number<select name="hide_serial"><option value="true">Hidden</option><option value="false">Shown</option></select></label>
    <label id="tok-wrap" style="display:none">Auth Token<input id="token" type="password" placeholder="Bearer token"></label>
    <div class="formacts"><button id="apply" type="submit" disabled>Apply</button><button id="revert" type="button" class="quiet" disabled title="Drop what you changed here and show the radio's own settings again">Revert</button></div>
  </form>
  <div class="msg" id="apply-note"></div>
  <div class="msg" id="msg" role="status"></div>
</section>
<section id="traffic-panel" class="live">
  <h2>Client Traffic (Last 10 Minutes)</h2>
  <div class="chartbox">
    <svg id="traffic-svg" viewBox="0 0 920 170" preserveAspectRatio="none"></svg>
    <div id="traffic-legend" class="legend"><span>No active traffic history</span></div>
  </div>
</section>
<section id="log-panel">
  <h2>Activity Log <span class="zone"></span></h2>
  <div id="log" class="logbox"><div style="color:var(--muted)">Waiting for events...</div></div>
</section>
<section id="visitors-panel" style="display:none">
  <h2>Today, Since Midnight</h2>
  <p style="color:var(--muted);margin:-4px 0 8px">Everyone outside the home network who connected since midnight, through the tunnel too. The daily budget also starts again at midnight.</p>
  <div class="chartbox mapbox">
    <svg id="world" viewBox="0 0 920 363" role="img" aria-label="World map of the addresses in the table below"><path id="land" fill="#2a3542" d=""/><g id="dots"></g></svg>
    <div class="tip" id="tip"></div>
  </div>
  <div class="legend">
    <span><span class="swatch" style="background:#2fbf4a;border-radius:50%;box-shadow:0 0 5px 3px rgba(61,220,92,.55)"></span>Streaming now</span>
    <span><span class="swatch" style="background:#3987e5;border-radius:50%"></span>SDR client</span>
    <span><span class="swatch" style="background:#d95926;border-radius:50%"></span>Turned away, not recognized, or web page only</span>
    <span id="visitors-note"></span>
  </div>
  <div class="scrollx"><table style="margin-top:12px">
    <thead><tr><th>Address</th><th>Client</th><th>Connections</th><th>Samples</th><th>Daily budget</th><th>First <span class="zone"></span></th><th>Last <span class="zone"></span></th><th>Action</th></tr></thead>
    <tbody id="visitors"></tbody>
  </table></div>
  <form id="budget" class="form" style="margin-top:14px">
    <label>Free up to (kS/s)<input name="free" type="number" min="0" step="any"></label>
    <label>Daily budget (billion samples, 0 = no limit)<input name="daily" type="number" min="0" step="any"></label>
    <button type="submit">Apply</button>
  </form>
  <div class="msg" id="budget-status"></div>
  <div class="msg">Scroll on the map to zoom, drag to move it, double-click to see all of it. Locations are approximate, and an address behind a VPN shows where the VPN is. <a href="https://db-ip.com" style="color:var(--accent)">IP Geolocation by DB-IP</a></div>
</section>
<section id="bans-panel">
  <h2>Banned Addresses</h2>
  <table><tbody id="bans"><tr><td style="color:var(--muted)">Nobody is banned</td></tr></tbody></table>
  <div class="msg" id="ban-status"></div>
</section>
<section id="listening-panel" style="display:none">
  <h2>Listening by Hour and Frequency <span class="zone"></span></h2>
  <div class="picks">
    <span class="seg" id="pick-who"><button type="button" data-v="all">Everyone</button><button type="button" data-v="out">Outside only</button></span>
    <span class="seg" id="pick-days"><button type="button" data-v="7">7 days</button><button type="button" data-v="30">30 days</button><button type="button" data-v="90">90 days</button></span>
  </div>
  <div class="hours">
    <div class="chartbox mapbox">
      <svg id="squares" role="img" aria-label="Listening time for each band and hour of the day"></svg>
      <div class="tip" id="square-tip"></div>
    </div>
    <div class="side">
      <h3>Top frequencies</h3><table><tbody id="top-freqs"></tbody></table>
      <h3>Stream width</h3><table><tbody id="widths"></tbody></table>
    </div>
  </div>
  <div class="legend"><span>Less <span id="levels"></span> More</span><span id="listening-note"></span></div>
  <div class="msg"><span id="hours-note"></span> A frequency counts once a client has stayed on it for 10 seconds. A full-band stream counts at its center.</div>
</section>
<section id="dir-panel" style="display:none">
  <h2>Airspy Directory</h2>
  <form id="directory" class="form">
    <label>List this server publicly<select name="directory_enabled"><option value="false">Off</option><option value="true">On</option></select></label>
    <label>Antenna<input name="directory_antenna" type="text" maxlength="200"></label>
    <label>Location (lat °N, long °E)<input name="directory_location" type="text" placeholder="48.858, 2.294"></label>
    <label>Description<input name="directory_description" type="text" maxlength="200"></label>
    <label>Owner name (optional)<input name="directory_owner_name" type="text" maxlength="200" autocomplete="off"></label>
    <label>Owner e-mail (optional)<input name="directory_owner_email" type="text" maxlength="200" autocomplete="off"></label>
    <label>Outside listeners at a time<input name="directory_outside_max" type="number" min="0" step="1"></label>
    <label>Outside listeners may tune<select name="directory_outside_tune"><option value="false">No</option><option value="true">Yes</option></select></label>
    <label>Outside retunes per second<input name="directory_outside_tunes_per_sec" type="number" min="0" max="100" step="any" title="0 = no limit"></label>
    <button type="submit">Apply</button>
  </form>
  <div class="msg" id="dir-status"></div>
  <div class="msg" id="dir-place"></div>
  <div class="msg">Everything typed here is public, and so is this network's internet address. An approximate location is enough.</div>
</section>
<section id="ws-panel" style="display:none">
  <h2>Browser Clients (WebSocket)</h2>
  <form id="wsf" class="form">
    <label>Browser clients<select name="websocket_enabled"><option value="false">Off</option><option value="true">On</option></select></label>
    <label>Browser clients may tune<select name="websocket_tune"><option value="false">No, they only listen</option><option value="true">When listeners from outside may</option></select></label>
    <button type="submit">Apply</button>
  </form>
  <div class="msg" id="ws-status"></div>
  <div class="msg">When on, programs that run in a web browser (such as WebAssembly ones) can connect at /ws and get the OpenShannon stream in WebSocket frames. Anyone may connect, from any web page; each is treated as a listener from outside, wherever it is, so the limits for outside listeners and the daily budget apply. They only listen unless they may tune here, and even then only if listeners from outside may tune. --ws-allow-origin lets only pages of the sites it names connect. A page served over https needs wss://: put a proxy such as Caddy or Nginx in front, and name it with --trusted-proxy.</div>
</section>
<section id="mcp-panel" style="display:none">
  <h2>AI Assistant (MCP)</h2>
  <form id="mcp" class="form">
    <label>MCP endpoint<select name="mcp_enabled"><option value="false">Off</option><option value="true">On</option></select></label>
    <button type="submit">Apply</button>
  </form>
  <div class="msg" id="mcp-status"></div>
  <div class="msg">When on, an AI assistant such as Claude can read what the radio can do, look at the band (a picture and a list of signals), record IQ samples to study, and see who is connected and how the server is used. It answers only the home network, or others with the auth token, and it retunes the radio only for those who may change settings here.</div>
</section>
<div id="say" role="status" aria-live="polite"></div>
<dialog id="ban-ask">
  <p>Ban <strong id="ban-ip"></strong><span id="ban-who"></span>? It is cut off at once and refused until you remove the ban.</p>
  <form method="dialog"><button value="no" class="quiet" autofocus>Cancel</button><button value="yes" class="btn-sm">Ban</button></form>
</dialog>
<script>
const $=id=>document.getElementById(id);
let lastState=null, readOnly=false, sayT=0;
// What an action did, said where it can be seen whatever part of the page is in view.
function say(text,bad){
  const el=$('say');
  el.textContent=text;el.className=bad?'err':'';el.style.display='block';
  clearTimeout(sayT);sayT=setTimeout(()=>el.style.display='none',bad?12000:6000);
}
// The server's refusal in words: its "error" if it sent one, and never the raw reply.
function errText(status,txt){
  let e='';
  try{e=JSON.parse(txt).error||'';}catch(_){}
  return e?e.charAt(0).toUpperCase()+e.slice(1)+'.':status===401?'The auth token is missing or wrong.':'The server answered '+status+' and changed nothing.';
}
const redraw=()=>setTimeout(()=>lastState&&render(lastState));   // after the mouse counts as up again
const whoIs=id=>{const c=((lastState||{}).clients||[]).find(c=>c.id===id);return c?c.peer+(c.name?' ('+c.name+')':''):'The client';};
)HTML")
    + R"HTML(const places=new Map();                                     // address -> where it is, from the clients and the visitors
const ipOf=p=>p.lastIndexOf(':')>0?p.slice(0,p.lastIndexOf(':')).replace(/^\[|\]$/g,''):p;
const homes=new Map();                                      // address -> whether the server counts it as the home network
function placeOf(ip){return places.get(ip)||(atHome(ip)?'Home network':'');}
function isLoop(ip){return ip==='127.0.0.1'||ip==='::1';}
function placeLine(ip){const p=placeOf(ip);return p?'<br><small>'+esc(p)+'</small>':'';}
const esc=v=>String(v||'').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');
// Every time on the page is shown in one zone, this browser's or UTC, by the button at the top. It is remembered here.
let utc=false;
try{utc=localStorage.getItem('times')==='utc';}catch(_){}
const clock=(t,more)=>new Date(t*1000).toLocaleString([],{hour:'2-digit',minute:'2-digit',hourCycle:'h23',...(utc?{timeZone:'UTC'}:{}),...more});
const withSeconds={second:'2-digit'};
const got={};                                               // what was last drawn with times in it, to draw it again
function showZone(){
  $('clock').textContent='Times: '+(utc?'UTC':'local');
  for(const el of document.querySelectorAll('.zone'))el.textContent=utc?'(UTC)':'(local)';
  $('hours-note').textContent=utc?'Hours are in UTC.':"Hours are the server's own time.";
}
showZone();
$('clock').addEventListener('click',()=>{
  utc=!utc;
  try{localStorage.setItem('times',utc?'utc':'local');}catch(_){}
  showZone();
  setTimeout(()=>{                                          // when the mouse counts as up again
    if(got.events)renderLog(got.events);
    if(got.directory)renderDirectory(got.directory);
    if(got.usage)renderUsage(got.usage);
    if(got.visitors)renderVisitors(got.visitors);
    if(heard.recorded_days)renderListening();
  });
});
function renderLog(events){
  got.events=events;
  setList($('log'),events.slice().reverse().map(e=>'<div class="logrow"><span class="logts">'+clock(e.time,withSeconds)+'</span><span class="logip">'+esc(e.ip)+(e.ip&&placeOf(e.ip)?'<small>'+esc(placeOf(e.ip))+'</small>':'')+'</span><span>'+esc(e.msg)+'</span></div>').join(''));
}
const form=$('settings');
let ratesInit=false;
const changed=new Set();                                    // the fields edited here; only these are sent, the rest follow the radio
const RADIO=['centre_hz','rate','att_db','agc','lna','quality','coding'];
function showChanged(){
  for(const el of form.elements)if(el.name)el.parentNode.classList.toggle('changed',changed.has(el.name));
  $('apply').disabled=readOnly||!changed.size;
  $('revert').disabled=!changed.size;
  const n=((lastState||{}).clients||[]).length;
  $('apply-note').textContent=n&&RADIO.some(k=>changed.has(k))?'Applying this changes what '+(n===1?'the one connected listener receives':'all '+n+' connected listeners receive')+' at once.':'';
}
form.addEventListener('input',e=>{
  if(!e.target.name)return;
  changed.add(e.target.name);e.target.removeAttribute('aria-invalid');
  showChanged();
});
$('revert').addEventListener('click',()=>{
  changed.clear();
  for(const el of form.elements)el.removeAttribute('aria-invalid');
  $('msg').textContent='';
  if(lastState)render(lastState);
  showChanged();
});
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
// The server refuses to ban these. It says which they are; an address it has said nothing about can be banned.
const atHome=ip=>homes.has(ip)?homes.get(ip):isLoop(ip);
// Redraws a list only when it changed, and never while text in it is selected, so that it can be copied.
let pressed=false;                                          // nor while the mouse is down, or a click on a button would be lost
addEventListener('pointerdown',()=>pressed=true,true);
for(const ev of ['pointerup','pointercancel'])addEventListener(ev,()=>setTimeout(()=>pressed=false),true);
function setList(el,html){
  if(el.drawn===html||pressed)return;
  const sel=getSelection();
  if(sel&&!sel.isCollapsed&&(el.contains(sel.anchorNode)||el.contains(sel.focusNode)))return;
  el.innerHTML=html;el.drawn=html;
}
// Draws the rows of a table in place, one for each id, and only the cells that changed: a button keeps the keyboard's
// focus, and a click on it is never lost to a redraw.
function patchRows(tb,rows,empty){
  const sel=getSelection();
  if(sel&&!sel.isCollapsed&&(tb.contains(sel.anchorNode)||tb.contains(sel.focusNode)))return;
  if(!rows.length){if(tb.keyed&&!pressed){tb.keyed=false;tb.drawn=null;}if(!tb.keyed)setList(tb,empty);return;}
  if(!tb.keyed){if(pressed)return;tb.innerHTML='';tb.drawn=null;tb.keyed=true;}
  const have=new Map([...tb.children].map(tr=>[tr.dataset.id,tr]));
  let at=null;
  for(const r of rows){
    let tr=have.get(String(r.id));
    if(!tr){
      tr=document.createElement('tr');tr.dataset.id=r.id;
      for(const c of r.cells){const td=document.createElement('td');if(c.l)td.dataset.l=c.l;if(c.wide)td.className='wide';tr.appendChild(td);}
    }
    have.delete(String(r.id));
    const want=at?at.nextSibling:tb.firstChild;
    if(want!==tr)tb.insertBefore(tr,want);
    r.cells.forEach((c,i)=>{
      const td=tr.children[i];
      if(td.drawn===c.html||(pressed&&td.querySelector('button')))return;
      const k=td.contains(document.activeElement)?document.activeElement.dataset.k:'';
      td.innerHTML=c.html;td.drawn=c.html;
      if(k){const b=td.querySelector('[data-k="'+k+'"]');if(b&&!b.disabled)b.focus();}
    });
    at=tr;
  }
  for(const tr of have.values())tr.remove();
}
let armed=0, armT=0;                                        // the client whose Disconnect was pressed once
function render(s){
  lastState=s;
  if(readOnly!==!!s.read_only){
    readOnly=!!s.read_only;
    document.body.classList.toggle('ro',readOnly);
    for(const el of document.querySelectorAll('form:not([method=dialog]) input,form:not([method=dialog]) select,form:not([method=dialog]) button'))if(el.id!=='token')el.disabled=readOnly;
    showChanged();
    if(got.usage)renderUsage(got.usage);
  }
  const gone=document.body.classList.contains('lost'), off=readOnly||gone?'disabled ':'';
  $('title').textContent=s.server||'OpenSpyServer';
  const now=new Set((s.clients||[]).filter(c=>c.streaming&&!c.home&&c.peer!=='hidden').map(c=>ipOf(c.peer)));
  for(const c of s.clients||[])if(c.peer!=='hidden'){if(c.home)homes.set(ipOf(c.peer),true);if(c.home||c.place)places.set(ipOf(c.peer),c.home?'Home network':c.place);}
  if([...now].join()!==[...live].join()){live=now;if(spots.length)drawMap();if(got.usage)renderUsage(got.usage);}
  $('sub').textContent=[s.device||'No device',s.serial?('SN '+s.serial):'',s.station].filter(Boolean).join(' · ');
  const st=$('status');
  if(!gone){st.textContent=s.radio_running?'Radio Streaming':'Radio Idle';st.className='badge'+(s.radio_running?' on':'');}
  $('freq').textContent=(s.centre_hz/1e6).toFixed(6)+' MHz';
  $('rate').textContent=(s.rate/1e3).toFixed(0)+' kS/s';
  const fMin=(s.centre_hz-s.rate/2)/1e6, fMax=(s.centre_hz+s.rate/2)/1e6;
  $('span').textContent=fMin.toFixed(3)+' – '+fMax.toFixed(3)+' MHz';
  colorClients(s.clients||[]);
  renderPsd(s.psd_db||[],s.centre_hz,s.rate,s.radio_running,s.clients||[]);
  $('tx').textContent=s.total_tx_mbps.toFixed(2)+' Mbps';
  $('oss').textContent=s.stream_mbps.toFixed(2)+' Mbps ('+s.bits_per_sample.toFixed(1)+' b/s)';
  $('rf').textContent=s.radio_lost+' / '+s.rf_clipped;
  $('enc').textContent=s.encode_ms.toFixed(2)+' ms';
  $('tok-wrap').style.display=s.auth_required?'flex':'none';
  if(!ratesInit&&s.rates&&s.rates.length){
    const sel=form.elements.rate;sel.innerHTML='';
    for(const r of s.rates){const o=document.createElement('option');o.value=r;o.textContent=(r/1e3)+' kS/s';sel.appendChild(o);}
    ratesInit=true;
    const att=form.elements.att_db;att.innerHTML='';
    for(const a of s.att_steps){const o=document.createElement('option');o.value=a;o.textContent=a;att.appendChild(o);}
    form.elements.agc.parentNode.style.display=s.has_agc?'':'none';
    form.elements.lna.parentNode.style.display=s.has_lna?'':'none';
  }
  const put=(name,v)=>{if(!changed.has(name))form.elements[name].value=v;};   // what was edited here is left alone
  put('centre_hz',s.centre_hz);
  if(ratesInit)put('rate',s.rate);
  if(ratesInit)put('att_db',s.att_steps.reduce((b,a)=>Math.abs(a-s.att_db)<Math.abs(b-s.att_db)?a:b,s.att_steps[0]));
  put('agc',String(s.agc));
  put('lna',String(s.lna));
  put('quality',s.quality);
  put('coding',s.coding);
  put('buffer_seconds',s.buffer_seconds);
  put('fft_size',String(s.fft_size));
  put('fft_fps',s.fft_fps);
  put('allow_control',String(s.allow_control));
  put('hide_serial',String(s.hide_serial));
  showChanged();
  const fmtRate=mbps=>mbps>=1?mbps.toFixed(2)+' Mbps':(mbps*1000).toFixed(0)+' kbps';
  const tb=$('clients');
  const holder=(s.clients||[]).find(c=>c.can_control);
  patchRows(tb,(s.clients||[]).map(c=>{
    const ip=c.peer==='hidden'?'':ipOf(c.peer);
    const give='<button type="button" class="btn-sm quiet" data-k="give" '+(off||!s.allow_control||c.can_control?'disabled ':'')+'title="'+(c.can_control?'This client has control of the radio':!s.allow_control?'Client Control is locked':'Let this client tune the radio, whatever the settings for outside and browser clients say.'+(holder?' '+esc(holder.peer)+' will only listen.':''))+'" onclick="giveControl('+c.id+')">Give control</button>';
    const back=c.control_given?'<button type="button" class="btn-sm quiet" data-k="back" '+off+'title="Take control back from this client. The settings then choose who tunes." onclick="takeBack()">Take back</button>':'';
)HTML"
    + R"HTML(    const cut='<button type="button" class="btn-sm'+(armed===c.id?'':' quiet')+'" data-k="cut" '+off+'onclick="disconnectClient('+c.id+')">'+(armed===c.id?'Confirm disconnect':'Disconnect')+'</button>';
    const ban=ip&&!c.home&&!isLoop(ip)&&!banned.has(ip)?'<button type="button" class="btn-sm quiet" data-k="ban" '+off+'onclick="askBan(\''+esc(ip)+'\')">Ban</button>':'';
    return {id:c.id,cells:[
      {wide:1,html:'<span style="white-space:nowrap"><span class="swatch" style="background:'+c.color+'"></span>'+esc(c.peer)+'</span><br><small style="color:var(--muted)">'+(c.home?'Home network':esc(c.place||'Location unknown'))+'</small>'},
      {l:'Name',html:esc(c.name)+'<br><small>for '+(c.connected_sec<60?'under a minute':fmtTime(c.connected_sec))+'</small>'},
      {l:'Listening to',html:tunedText(c)},
      {l:'Format and codec',html:esc(c.format||'-')+'<br><small>'+(c.packing?'Codec: '+esc(c.packing.replace('+',' + '))+' · ':'')+esc(c.protocol)+'</small>'},
      {l:'Control',html:c.can_control?'<span class="holder">Controls the radio</span>':'Listens'},
      {l:'Rate',html:(c.rate/1e3).toFixed(1)+' kS/s'+(c.decimation?(' (/'+(1<<c.decimation)+')'):'')},
      {l:'Bitrate',html:fmtRate(c.tx_mbps)},
      {l:'Dropped',html:String(c.dropped_samples)},
      {l:'Queue',html:c.queue_fill_pct.toFixed(0)+'%'},
      {l:'Samples today',html:fmtSamples(c.samples_today)},
      {l:'Daily budget',html:budgetText(c,s)},
      {wide:1,html:'<span class="acts">'+give+back+cut+ban+'</span>'}]};
  }),'<tr><td colspan="12" style="color:var(--muted)">No clients connected</td></tr>');
  renderTrafficChart(s.clients||[]);
  if(s.events&&s.events.length)renderLog(s.events);
}
const slots=new Map();                                      // client -> color, kept for as long as it is connected
function colorClients(clients){
  for(const id of slots.keys())if(!clients.some(c=>c.id===id))slots.delete(id);
  for(const c of clients){
    if(!slots.has(c.id)){let i=0;while([...slots.values()].includes(i))i++;slots.set(c.id,i);}
    c.color=COLORS[slots.get(c.id)%COLORS.length];
  }
}
function tunedText(c){
  if(!c.tuned_hz)return c.fft_only?'Waterfall only':'<small>Nothing yet</small>';
  return '<span style="white-space:nowrap">'+(c.tuned_hz/1e6).toFixed(3)+' MHz</span><br><small>'+(!c.in_band?'Outside the radio\'s band':c.decimation?bandOf(c.tuned_hz/1e3).name:'Full band')+'</small>';
}
const COLORS=['#22c55e','#3b82f6','#f59e0b','#a855f7','#ec4899','#14b8a6'];
function renderPsd(bins,fc,rate,running,clients){
  const svg=$('psd-svg');
  const W=Math.max(300,Math.round(svg.clientWidth)||920), H=155, L=52, R=12, T=10, B=24, PW=W-L-R, PH=H-T-B;
  svg.setAttribute('viewBox','0 0 '+W+' '+H);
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
  // where each client listens: a bar on top in its color, and a shade below it unless that is the whole band
  clients.filter(c=>c.tuned_hz&&c.in_band).forEach((c,i)=>{
    const at=hz=>L+Math.max(0,Math.min(1,(hz-(fc-rate/2))/rate))*PW, x=at(c.tuned_hz-c.rate/2), w=Math.max(2,at(c.tuned_hz+c.rate/2)-x);
    const box='x="'+x.toFixed(1)+'" width="'+w.toFixed(1)+'" fill="'+c.color+'"';
    if(c.decimation)out+='<rect '+box+' y="'+T+'" height="'+PH+'" opacity="0.16"/>';
    out+='<rect '+box+' y="'+(T-9+i%3*3)+'" height="2.5"><title>'+esc(c.name)+'</title></rect>';
  });
  svg.innerHTML=out;
}
function renderTrafficChart(clients){
  const svg=$('traffic-svg'), leg=$('traffic-legend');
  const W=Math.max(300,Math.round(svg.clientWidth)||920), H=170, L=68, R=12, T=12, B=24, PW=W-L-R, PH=H-T-B;
  svg.setAttribute('viewBox','0 0 '+W+' '+H);
  const active=clients.filter(c=>c.tx_history&&c.tx_history.length);
  if(!active.length){
    svg.innerHTML='<text x="'+(W/2)+'" y="'+(H/2)+'" text-anchor="middle" fill="#8b98a8" font-size="12" font-family="system-ui,sans-serif">Waiting for client traffic...</text>';
    leg.innerHTML='<span>No active clients</span>';
    return;
  }
  let maxVal=0.1;
  for(const c of active)for(const v of c.tx_history)if(v>maxVal)maxVal=v;
  // round steps, so that the scale stays put until the traffic outgrows it
  const third=maxVal*1.05/3, ten=Math.pow(10,Math.floor(Math.log10(third))), tick=ten*[1,2,2.5,5,10].find(m=>m*ten>=third*0.999999);
  maxVal=3*tick;
  let out='';
  for(let i=0;i<=3;i++){
    const frac=i/3, y=T+PH*(1-frac), val=maxVal*frac;
    const lbl=maxVal>=1?+val.toFixed(3)+' Mbps':Math.round(val*1000)+' kbps';
    out+='<line x1="'+L+'" y1="'+y.toFixed(1)+'" x2="'+(W-R)+'" y2="'+y.toFixed(1)+'" stroke="#233040" stroke-width="1"/>';
    out+='<text x="'+(L-6)+'" y="'+(y+4).toFixed(1)+'" text-anchor="end" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">'+lbl+'</text>';
  }
  out+='<text x="'+L+'" y="'+(H-5)+'" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">-10m</text>';
  out+='<text x="'+(L+PW/2)+'" y="'+(H-5)+'" text-anchor="middle" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">-5m</text>';
  out+='<text x="'+(W-R)+'" y="'+(H-5)+'" text-anchor="end" fill="#8b98a8" font-size="10" font-family="ui-monospace,monospace">now</text>';
  const legItems=[];
  active.forEach(c=>{
    const col=c.color;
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
    legItems.push('<span><span class="swatch" style="background:'+col+'"></span>'+esc(c.peer)+(placeOf(ipOf(c.peer))?' · '+esc(placeOf(ipOf(c.peer))):'')+' · '+esc(c.protocol)+' ('+esc(c.name)+') — <strong style="color:var(--fg)">'+fmt+'</strong></span>');
  });
  svg.innerHTML=out;
  leg.innerHTML=legItems.join('');
}
async function clientAction(path,id,done){
  const who=whoIs(id);
  try{
    const r=await fetch(path,{method:'POST',headers:dirHeaders(),body:JSON.stringify({id})});
    const txt=await r.text();
    if(r.ok){say(done(who));render(JSON.parse(txt));}else say(errText(r.status,txt),true);
  }catch(err){say('The server did not answer, so nothing was changed.',true);}
}
// Disconnect takes two presses of the same button: the first asks, and the question goes away by itself.
function disconnectClient(id){
  clearTimeout(armT);
  if(armed!==id){armed=id;armT=setTimeout(()=>{armed=0;redraw();},4000);redraw();return;}
  armed=0;
  return clientAction('/api/disconnect',id,who=>who+' is disconnected. It can connect again; Ban keeps an address out.');
}
function giveControl(id){
  const was=((lastState||{}).clients||[]).find(c=>c.can_control);
  return clientAction('/api/control',id,who=>who+' now controls the radio.'+(was&&was.id!==id?' '+was.peer+' only listens.':''));
}
function takeBack(){return clientAction('/api/control',0,()=>'Control is taken back. The settings choose who tunes.');}
form.addEventListener('submit',async e=>{
  e.preventDefault();
  const el=form.elements, num=k=>Number(el[k].value), yes=k=>el[k].value==='true';
  const read={centre_hz:num,rate:num,att_db:num,buffer_seconds:num,fft_size:num,fft_fps:num,agc:yes,lna:yes,allow_control:yes,hide_serial:yes,quality:k=>el[k].value.trim(),coding:k=>el[k].value};
  const payload={}, msg=$('msg');
  const fail=(text,field)=>{
    msg.textContent=text;msg.className='msg err';say(text,true);
    if(field){el[field].setAttribute('aria-invalid','true');el[field].focus();}
  };
  for(const k of changed){
    if(el[k].value.trim()==='')return fail(el[k].parentNode.firstChild.textContent.trim()+' needs a value.',k);
    payload[k]=read[k](k);
  }
  try{
    const r=await fetch('/api/settings',{method:'POST',headers:dirHeaders(),body:JSON.stringify(payload)});
    const txt=await r.text();
    if(!r.ok){
      const text=errText(r.status,txt), field=[...changed].find(k=>text.toLowerCase().includes(k.split('_')[0]));
      return fail(text+(field==='quality'?' Quality is floor:N, for N dB below the noise floor, or bits:N.':''),field);
    }
    changed.clear();
    msg.className='msg';msg.textContent='Settings applied at '+clock(Date.now()/1000,withSeconds)+(utc?' UTC':'')+'.';
    say(msg.textContent);
    try{render(JSON.parse(txt));}catch(_){showChanged();}
  }catch(err){fail('The server did not answer, so nothing was changed.');}
});
)HTML"
    + R"HTML(const dform=$('directory');
let ddirty=false;
// Says which way the numbers point, since a forgotten minus puts the station on the other side of the world.
function readLocation(){
  const text=dform.elements.directory_location.value.trim(), m=/^([+-]?\d+(?:\.\d*)?)\s*,\s*([+-]?\d+(?:\.\d*)?)$/.exec(text);
  const good=m&&Math.abs(m[1])<=90&&Math.abs(m[2])<=180, side=(s,plus,minus)=>s.replace(/^[+-]/,'')+'° '+(s[0]==='-'?minus:plus);
  $('dir-place').textContent=(!text?'':good?'This location is '+side(m[1],'N','S')+', '+side(m[2],'E','W')+'. ':'This location cannot be read. ')+
    'Location is latitude, longitude in degrees. North and east are positive; south and west are negative, such as 40.713, -74.006 for New York.';
}
dform.addEventListener('input',()=>{ddirty=true;readLocation();});
function dirHeaders(){
  const h={'Content-Type':'application/json'}, tok=$('token').value.trim();
  if(tok)h['Authorization']='Bearer '+tok;
  return h;
}
function renderDirectory(d){
  got.directory=d;
  $('dir-panel').style.display='';
  if(!ddirty)for(const el of dform.elements)if(el.name)el.value=String(d[el.name]);
  readLocation();
  dform.elements.directory_outside_max.max=d.max_clients-1;
  $('dir-status').textContent=!d.directory_enabled?'Not listed.':!d.status?'Sending the listing...':'At '+clock(d.time,withSeconds)+(utc?' UTC':'')+': '+d.status+'.';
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
  got.usage=d;
  $('visitors-panel').style.display='';
  bform.rate=d.rate;
  if(!bdirty){bform.elements.free.value=d.budget_free_rate/1e3;bform.elements.daily.value=d.budget_samples/1e9;budgetHours();}
  renderToday();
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
  banned.clear();for(const ip of d.banned)banned.add(ip);
  setList($('bans'),!d.banned.length?'<tr><td style="color:var(--muted)">Nobody is banned</td></tr>':d.banned.map(ip=>'<tr><td>'+esc(ip)+placeLine(ip)+'</td><td><button type="button" class="btn-sm quiet" '+(readOnly?'disabled ':'')+'onclick="setBan(\''+esc(ip)+'\',false)">Remove</button></td></tr>').join(''));
}
async function pollBans(){
  try{const r=await fetch('/api/bans',{headers:dirHeaders()});if(r.ok)renderBans(await r.json());}catch(_){}
}
async function setBan(ip,banned){
  try{
    const r=await fetch('/api/bans',{method:'POST',headers:dirHeaders(),body:JSON.stringify({ip,banned})});
    const d=await r.json();
    $('ban-status').textContent=!r.ok?'Not changed: '+d.error:banned?ip+' is banned. To undo it, use Remove under Banned Addresses.':'The ban on '+ip+' is removed.';
    say($('ban-status').textContent,!r.ok);
    if(r.ok){renderBans(d);pollUsage();pollVisitors();redraw();}
  }catch(err){$('ban-status').textContent='The server did not answer, so nothing was changed.';say($('ban-status').textContent,true);}
}
const banned=new Set();
const banButton=ip=>atHome(ip)?'':banned.has(ip)?'<small style="margin-left:6px">Banned</small>':'<button type="button" class="btn-sm" '+(readOnly?'disabled ':'')+'onclick="askBan(\''+esc(ip)+'\')">Ban</button>';
let known=[];                                               // the visitors, to say who an address is
function askBan(ip){
  const v=known.find(v=>v.ip===ip);
  $('ban-ip').textContent=ip;
  $('ban-who').textContent=v&&(v.name||v.country)?' ('+[v.name,v.country?where(v):''].filter(Boolean).join(', ')+')':'';
  const ask=$('ban-ask');
  ask.returnValue='no';
  ask.onclose=()=>{if(ask.returnValue==='yes')setBan(ip,true);};
  ask.showModal();
}
pollBans();setInterval(pollBans,3000);
// name, from kHz, to kHz; where two overlap the first one counts
const BANDS=[['LW broadcast',148.5,283.5],['630 m ham',472,479],['MW broadcast',530,1700],['160 m ham',1800,2000],['120 m broadcast',2300,2495],['90 m broadcast',3200,3400],['80 m ham',3500,4000],['60 m broadcast',4750,5060],['60 m ham',5330,5410],['49 m broadcast',5900,6200],['40 m ham',7000,7300],['41 m broadcast',7300,7450],['31 m broadcast',9400,9900],['30 m ham',10100,10150],['25 m broadcast',11600,12100],['22 m broadcast',13570,13870],['20 m ham',14000,14350],['19 m broadcast',15100,15830],['16 m broadcast',17480,17900],['17 m ham',18068,18168],['15 m ham',21000,21450],['13 m broadcast',21450,21850],['12 m ham',24890,24990],['CB',26965,27405],['10 m ham',28000,29700],['6 m ham',50000,54000],['FM broadcast',87500,108000],['Aircraft',108000,137000],['2 m ham',144000,148000],['1.25 m ham',222000,225000]];
function bandOf(khz){
  const b=BANDS.find(b=>khz>=b[1]&&khz<b[2]);
  if(b)return {name:b[0],lo:b[1]};
  const step=khz<30000?1000:10000, lo=Math.floor(khz/step)*step;     // what has no name goes by its MHz
  return {name:lo/1000+'–'+(lo+step)/1000+' MHz',lo};
}
const LEVELS=['#1c2530','#184f95','#256abf','#3987e5','#86b6ef'];
$('levels').innerHTML=LEVELS.map(c=>'<span class="level" style="background:'+c+'"></span>').join('');
const fmtMHz=khz=>(khz/1000).toFixed(3)+' MHz';
const fmtWidth=r=>(r/1e3>=10?Math.round(r/1e3):+(r/1e3).toFixed(1))+' kHz';
const WIDTHS=[['Under 16 kHz',16e3],['16 to 64 kHz',64e3],['64 to 256 kHz',256e3],['Over 256 kHz',1/0]];
const sumBy=(rows,key)=>{const m=new Map();for(const r of rows)m.set(key(r),(m.get(key(r))||0)+r[4]);return [...m].sort((a,b)=>b[1]-a[1]);};
const picked={who:'all',days:'30'};
let heard={rows:[],recorded_days:0};
function renderListening(){
  $('listening-panel').style.display='';
  for(const k of ['who','days'])for(const b of $('pick-'+k).children)b.setAttribute('aria-pressed',b.dataset.v===picked[k]);
  const rows=heard.rows.filter(r=>picked.who==='all'||r[3]), bands=new Map(), L=118, P=22, T=20;
  for(const r of rows){
    const b=bandOf(r[1]);
    if(!bands.has(b.name))bands.set(b.name,{...b,cells:Array.from({length:24},()=>[])});
    bands.get(b.name).cells[r[utc?5:0]].push(r);
  }
  const list=[...bands.values()].sort((a,b)=>b.lo-a.lo), sum=c=>c.reduce((n,r)=>n+r[4],0);
  const most=Math.max(1,...list.flatMap(b=>b.cells.map(sum))), H=T+Math.max(1,list.length)*P;
  let out='';
  for(let h=0;h<24;h+=3)out+='<text x="'+(L+h*P)+'" y="12">'+String(h).padStart(2,'0')+'</text>';
  if(!list.length)out+='<text x="'+(L+12*P)+'" y="'+(T+15)+'" text-anchor="middle">Nothing yet</text>';
  list.forEach((b,i)=>{
    out+='<text x="'+(L-8)+'" y="'+(T+i*P+13)+'" text-anchor="end">'+b.name+'</text>';
    b.cells.forEach((c,h)=>{const s=sum(c);out+='<rect x="'+(L+h*P)+'" y="'+(T+i*P)+'" width="19" height="19" rx="3" fill="'+LEVELS[s?Math.max(1,Math.ceil(4*Math.sqrt(s/most))):0]+'" data-b="'+i+'" data-h="'+h+'"/>';});
  });
  const svg=$('squares');
  svg.bands=list;
  svg.setAttribute('viewBox','0 0 '+(L+24*P)+' '+H);
  if(svg.drawn!==out){svg.innerHTML=out;svg.drawn=out;}
  const all=sum(rows), none='<tr><td style="color:var(--muted)">Nothing yet</td></tr>';
  setList($('top-freqs'),sumBy(rows,r=>r[1]).slice(0,8).map(([f,s])=>'<tr><td>'+fmtMHz(f)+'</td><td style="color:var(--muted)">'+bandOf(f).name+'</td><td>'+fmtTime(s)+'</td></tr>').join('')||none);
  const wide=new Map(sumBy(rows,r=>WIDTHS.find(w=>r[2]<w[1])[0]));
  setList($('widths'),all?WIDTHS.map(([n])=>'<tr><td>'+n+'</td><td><span class="bar"><i style="width:'+(100*(wide.get(n)||0)/all).toFixed(0)+'%;background:#3987e5"></i></span></td><td>'+fmtTime(wide.get(n)||0)+'</td></tr>').join(''):none);
  $('listening-note').textContent=(all?fmtTime(all)+' of listening. ':'')+(heard.recorded_days?'Recorded for '+heard.recorded_days+(heard.recorded_days===1?' day':' days')+' so far.':'');
}
function placeTip(tip,box,e){
  tip.style.display='block';
  const px=e.clientX-box.left+10, w=box.width+20;
  tip.style.left=Math.max(4,px+14+tip.offsetWidth>w?px-14-tip.offsetWidth:px+14)+'px';
  tip.style.top=(e.clientY-box.top+16)+'px';
}
for(const ev of ['pointermove','pointerdown'])$('squares').addEventListener(ev,e=>{
  const tip=$('square-tip'), d=e.target.dataset;
  if(d.h===undefined){tip.style.display='none';return;}
  const b=$('squares').bands[d.b], c=b.cells[d.h], hh=n=>String(n).padStart(2,'0')+':00';
  tip.innerHTML='<strong>'+b.name+'</strong>, '+hh(+d.h)+' to '+hh((+d.h+1)%24)+'<br>'+(c.length?fmtTime(c.reduce((n,r)=>n+r[4],0))+sumBy(c,r=>fmtMHz(r[1])+', '+fmtWidth(r[2])+' wide').slice(0,5).map(([t,s])=>'<br><small>'+t+': '+fmtTime(s)+'</small>').join(''):'<small>No listening</small>');
  placeTip(tip,$('squares').getBoundingClientRect(),e);
});
$('squares').addEventListener('pointerleave',()=>$('square-tip').style.display='none');
async function pollListening(){
  try{const days=picked.days, r=await fetch('/api/listening/'+days,{headers:dirHeaders()});if(r.ok){const d=await r.json();if(days===picked.days){heard=d;renderListening();}}}catch(_){}
}
for(const k of ['who','days'])$('pick-'+k).addEventListener('click',e=>{
  const b=e.target.closest('button');
  if(!b)return;
  picked[k]=b.dataset.v;renderListening();pollListening();
});
pollListening();setInterval(pollListening,15000);
const KINDS={client:'SDR client',refused:'Turned away',web:'Web page',unknown:'Not recognized',silent:'Sent nothing'};
const what=v=>v.kind==='client'?(v.name||KINDS.client):KINDS[v.kind];
const where=v=>[v.city,v.region!==v.city?v.region:'',v.country].filter(Boolean).join(', ')||'Unknown';
const when=t=>clock(t,{weekday:'short'});
let spots=[];
let live=new Set();                                         // the outside addresses that stream now
const view={x:0,y:0,w:920};                                 // the part of the map that is shown, 920 by 363 in all
function drawMap(){
  const k=view.w/920;                                       // dots keep their size on the screen
  view.x=Math.max(0,Math.min(920-view.w,view.x));
  view.y=Math.max(0,Math.min(363*(1-k),view.y));
  $('world').setAttribute('viewBox',[view.x,view.y,view.w,363*k].map(n=>n.toFixed(3)).join(' '));
  $('world').classList.toggle('zoomed',k<1);
  for(const s of spots)s.live=s.list.some(v=>live.has(v.ip));
  const order=spots.slice().sort((a,b)=>(a.live-b.live)||(a.client-b.client));       // streaming on top
  $('dots').innerHTML='<defs><radialGradient id="halo-glow"><stop offset="0" stop-color="#4ef06c" stop-opacity="1"/><stop offset="0.2" stop-color="#3ddc5c" stop-opacity="0.75"/><stop offset="0.5" stop-color="#2fbf4a" stop-opacity="0.3"/><stop offset="1" stop-color="#2fbf4a" stop-opacity="0"/></radialGradient></defs>'+order.map(s=>{
    const c='cx="'+s.x.toFixed(2)+'" cy="'+s.y.toFixed(2)+'"';
    const halo=s.live?'<circle class="halo" '+c+' r="'+(s.r*6*k).toFixed(3)+'" fill="url(#halo-glow)"/>':'';
    return halo+'<circle '+c+' r="'+(s.r*k).toFixed(3)+'" fill="'+(s.live?'#2fbf4a':s.client?'#3987e5':'#d95926')+'"'+(s.live?'':' stroke="#0f1419" stroke-width="'+(1.5*k).toFixed(3)+'"')+'/>';
  }).join('');
}
function renderVisitors(d){
  got.visitors=d;
  $('visitors-panel').style.display='';
  known=d.visitors;
  for(const v of known)homes.set(v.ip,!!v.home);
  for(const v of known)if(v.country||v.city)places.set(v.ip,where(v));
  const all=d.visitors.sort((a,b)=>b.last-a.last), at={};
  for(const v of all)if(v.lat!==undefined){
    const key=v.lat.toFixed(1)+','+v.lon.toFixed(1);        // one dot for each place
    (at[key]=at[key]||{x:(v.lon+180)*920/360,y:Math.max(4,Math.min(359,(84-v.lat)*920/360)),list:[]}).list.push(v);
  }
  spots=Object.values(at);
  for(const s of spots){s.client=s.list.some(v=>v.kind==='client');s.r=Math.min(12,4+1.5*Math.sqrt(s.list.length-1));}
  spots.sort((a,b)=>a.client-b.client);                     // clients on top
  drawMap();
  const lost=all.filter(v=>v.lat===undefined).length, n=all.length;
  $('visitors-note').textContent=n+(n===1?' address':' addresses')+(!d.locations?'. No location database: see deploy/get-locations.sh':lost?', '+lost+' without a known location':'');
)HTML"
    + R"HTML(  renderToday();
}
const lastOf=r=>Math.max(r.v?r.v.last:0,r.u?r.u.last:0);
function renderToday(){              // the visitors and the samples of the day, one row for each address
  const rows=new Map(), u=got.usage;
  for(const v of got.visitors?got.visitors.visitors:[])rows.set(v.ip,{ip:v.ip,v});
  for(const x of u?u.today:[]){if(!rows.has(x.ip))rows.set(x.ip,{ip:x.ip});rows.get(x.ip).u=x;}
  const list=[...rows.values()].sort((a,b)=>(b.u?b.u.counted:0)-(a.u?a.u.counted:0)||(b.u?b.u.samples:0)-(a.u?a.u.samples:0)||lastOf(b)-lastOf(a));
  setList($('visitors'),list.length?list.map(r=>'<tr><td><span style="white-space:nowrap">'+(live.has(r.ip)?'<span class="live-dot" title="Streaming now"></span>':'')+esc(r.ip)+'</span>'+(isLoop(r.ip)?'<br><small>Through the tunnel (address not passed on)</small>':placeLine(r.ip))+'</td><td>'+esc(r.v?what(r.v):r.u.name)+'</td><td>'+(r.v?r.v.count:'')+'</td><td>'+(r.u?fmtSamples(r.u.samples):'')+'</td><td>'+(!r.u?'':u.budget_samples?budgetBar(r.u.counted,u.budget_samples):'no limit')+'</td><td>'+(r.v?when(r.v.first):'')+'</td><td>'+when(lastOf(r))+'</td><td class="act">'+(r.u?'<button type="button" class="btn-sm quiet" '+(readOnly?'disabled ':'')+'onclick="postUsage({reset:\''+esc(r.ip)+'\'})">Reset</button>':'')+banButton(r.ip)+'</td></tr>').join(''):'<tr><td colspan="8" style="color:var(--muted)">Nobody from outside since midnight</td></tr>');
}
function showTip(e){
  const box=$('world').getBoundingClientRect(), k=view.w/box.width, x=view.x+(e.clientX-box.left)*k, y=view.y+(e.clientY-box.top)*k, tip=$('tip');
  const near=spots.map(s=>({s,d:Math.hypot(s.x-x,s.y-y)-s.r*view.w/920})).filter(o=>o.d<8*k).sort((a,b)=>a.d-b.d).flatMap(o=>o.s.list);
  if(!near.length){tip.style.display='none';return;}
  tip.innerHTML=near.slice(0,6).map(v=>'<div><strong>'+esc(v.ip)+'</strong> '+esc(where(v))+'<br><small>'+esc(what(v))+', last '+when(v.last)+'</small></div>').join('')+(near.length>6?'<small>and '+(near.length-6)+' more</small>':'');
  placeTip(tip,box,e);
}
for(const ev of ['pointermove','pointerdown'])$('world').addEventListener(ev,showTip);
$('world').addEventListener('pointerleave',()=>$('tip').style.display='none');
$('world').addEventListener('wheel',e=>{
  const w=Math.max(920/40,Math.min(920,view.w*Math.exp(Math.max(-100,Math.min(100,e.deltaY*(e.deltaMode?33:1)))*0.002)));
  if(w===view.w&&w===920)return;                            // all of it is shown: the page scrolls on
  e.preventDefault();
  const box=$('world').getBoundingClientRect(), fx=(e.clientX-box.left)/box.width, fy=(e.clientY-box.top)/box.height;
  view.x+=fx*(view.w-w);view.y+=fy*(view.w-w)*363/920;view.w=w;     // what is under the pointer stays there
  drawMap();showTip(e);
},{passive:false});
let drag=null;
$('world').addEventListener('pointerdown',e=>{
  if(e.pointerType!=='mouse'||e.button!==0||view.w===920)return;
  drag={x:e.clientX,y:e.clientY};$('world').setPointerCapture(e.pointerId);
});
$('world').addEventListener('pointermove',e=>{
  if(!drag)return;
  const k=view.w/$('world').getBoundingClientRect().width;
  view.x-=(e.clientX-drag.x)*k;view.y-=(e.clientY-drag.y)*k;
  drag={x:e.clientX,y:e.clientY};
  drawMap();showTip(e);
});
for(const ev of ['pointerup','pointercancel'])$('world').addEventListener(ev,()=>drag=null);
$('world').addEventListener('dblclick',()=>{view.w=920;drawMap();});
async function pollVisitors(){
  try{
    const r=await fetch('/api/visitors',{headers:dirHeaders()});
    if(!r.ok)return;
    const d=await r.json();
    if(!$('land').getAttribute('d')){const w=await fetch('/world.txt');if(w.ok)$('land').setAttribute('d',await w.text());}
    renderVisitors(d);
  }catch(_){}
}
pollVisitors();setInterval(pollVisitors,10000);
pollDirectory();setInterval(pollDirectory,3000);
const mform=$('mcp');
let mdirty=false;
mform.addEventListener('input',()=>{mdirty=true;});
function renderMcp(d){
  $('mcp-panel').style.display='';
  if(!mdirty)mform.elements.mcp_enabled.value=String(d.mcp_enabled);
  const url=location.protocol+'//'+location.host+'/mcp';
  $('mcp-status').textContent=!d.mcp_enabled?'Off.':'On at '+url+(d.running?' ('+d.running+' tool'+(d.running>1?'s':'')+' listening now)':'')+
    '. To add it to Claude Code: claude mcp add --transport http openspyserver '+url+(d.token?' --header "Authorization: Bearer TOKEN"':'');
}
async function pollMcp(){
  try{const r=await fetch('/api/mcp',{headers:dirHeaders()});if(r.ok)renderMcp(await r.json());}catch(_){}
}
mform.addEventListener('submit',async e=>{
  e.preventDefault();
  try{
    const r=await fetch('/api/mcp',{method:'POST',headers:dirHeaders(),body:JSON.stringify({mcp_enabled:mform.elements.mcp_enabled.value})});
    const d=await r.json();
    if(r.ok){mdirty=false;renderMcp(d);}else $('mcp-status').textContent='Not applied: '+d.error;
  }catch(err){$('mcp-status').textContent='Request failed: '+err;}
});
pollMcp();setInterval(pollMcp,3000);
const wform=$('wsf');
let wdirty=false;
wform.addEventListener('input',()=>{wdirty=true;});
function renderWs(d){
  $('ws-panel').style.display='';
  if(!wdirty){wform.elements.websocket_enabled.value=String(d.websocket_enabled);wform.elements.websocket_tune.value=String(d.websocket_tune);}
  const host=location.hostname+':'+d.port;
  $('ws-status').textContent=!d.websocket_enabled?'Off.':'On at ws://'+host+'/ws'+(d.web_port!==d.port?' and ws://'+location.host+'/ws':'')+
    ' ('+d.clients+' connected now). Browser clients '+(d.websocket_tune&&d.outside_tune?'may tune, as listeners from outside may.':'only listen.');
}
async function pollWs(){
  try{const r=await fetch('/api/websocket',{headers:dirHeaders()});if(r.ok)renderWs(await r.json());}catch(_){}
}
wform.addEventListener('submit',async e=>{
  e.preventDefault();
  try{
    const r=await fetch('/api/websocket',{method:'POST',headers:dirHeaders(),body:JSON.stringify({websocket_enabled:wform.elements.websocket_enabled.value,websocket_tune:wform.elements.websocket_tune.value})});
    const d=await r.json();
    if(r.ok){wdirty=false;renderWs(d);}else $('ws-status').textContent='Not applied: '+d.error;
  }catch(err){$('ws-status').textContent='Request failed: '+err;}
});
pollWs();setInterval(pollWs,3000);
const es=new EventSource('/events');
let lastAt=0;                                               // when the server was last heard from
// Says so across the page when the server is gone, and stops offering what cannot be done meanwhile.
function alive(ok){
  if(ok)lastAt=Date.now()/1000;
  if(document.body.classList.contains('lost')===!ok)return;
  document.body.classList.toggle('lost',!ok);
  if(!ok){
    $('lost').textContent='The connection to the server is lost. '+(lastAt?'This page shows what it last sent, at '+clock(lastAt,withSeconds)+(utc?' UTC':'')+'.':'Nothing has arrived yet.')+' Trying again...';
    $('status').textContent='Connection lost';$('status').className='badge bad';
    if(lastState)render(lastState);
  }
}
es.onmessage=e=>{let s;try{s=JSON.parse(e.data);}catch(_){return;}alive(true);render(s);};
es.onerror=()=>alive(false);
fetch('/api/state').then(r=>r.json()).then(s=>{alive(true);render(s);}).catch(()=>alive(false));
</script>
</body>
</html>
)HTML";
    return Html;
}

} // namespace oss::web
