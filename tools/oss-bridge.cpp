// SPDX-License-Identifier: AGPL-3.0-only
// oss-bridge: local SpyServer-to-OpenSpyServer shim with embedded Web GUI on the same port.
// SDR# (or any SpyServer client) connects to 127.0.0.1:5555 over fast localhost loopback,
// while oss-bridge pulls the compressed OpenSpyServer IQ stream over Wi-Fi / WAN and
// translates it in real time to Float32/Int24/Int16/Uint8 IQ + Uint8 FFT frames.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using SocketFd = SOCKET;
constexpr SocketFd InvalidSocket = INVALID_SOCKET;
#define ossPoll WSAPoll
using PollFd = WSAPOLLFD;
inline void closeSocket(SocketFd s) { closesocket(s); }
inline void setNonBlock(SocketFd s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
inline bool sockWouldBlock() { int e = WSAGetLastError(); return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
inline bool sockInterrupted() { return WSAGetLastError() == WSAEINTR; }
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketFd = int;
constexpr SocketFd InvalidSocket = -1;
#define ossPoll poll
using PollFd = pollfd;
inline void closeSocket(SocketFd s) { close(s); }
inline void setNonBlock(SocketFd s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
inline bool sockWouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS; }
inline bool sockInterrupted() { return errno == EINTR; }
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

#include <oss/protocol.h>
#include "../src/clientqueue.h"
#include "../src/mux.h"
#include "../src/spyserver.h"
#include "../src/webui.h"

namespace {

using namespace oss;

constexpr const char* BridgeVersion = OSS_VERSION;   // from CMakeLists.txt
constexpr double HandshakeTimeoutSec = 5.0;

volatile std::sig_atomic_t quitRequested = 0;
void onSignal(int) { quitRequested = 1; }

double monotonicSeconds()
{
    using Clock = std::chrono::steady_clock;
    return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

std::string utcTimeText()
{
    const std::time_t now = std::time(nullptr);
    std::tm parts{};
#ifdef _WIN32
    gmtime_s(&parts, &now);
#else
    gmtime_r(&now, &parts);
#endif
    char buf[16];
    std::snprintf(buf, sizeof buf, "%02d:%02d:%02d", parts.tm_hour, parts.tm_min, parts.tm_sec);
    return buf;
}

void logLine(const char* level, const char* fmt, ...)
{
    char text[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    std::fprintf(stderr, "%s %-7s %s\n", utcTimeText().c_str(), level, text);
    std::fflush(stderr);
}

std::string fmtDouble(double v, int prec = 2)
{
    char b[64];
    std::snprintf(b, sizeof b, "%.*f", prec, v);
    return b;
}

struct Options {
    std::string listenBind = "127.0.0.1";
    int listenPort = DefaultPort;
    std::string remoteHost;
    int remotePort = DefaultPort;
    std::string quality = "floor:6";
    std::string coding = "auto";
    uint32_t fftSize = 8192;
    uint32_t fftFps = 20;
};

struct LocalConn {
    SocketFd fd = InvalidSocket;
    uint64_t id = 0;
    std::string peer, name = "client";
    WireProtocol proto = WireProtocol::Pending;
    double acceptedAt = 0;
    std::vector<uint8_t> in;
    ClientQueue queue{0};
    bool dead = false, closeAfterFlush = false, isSse = false;
    bool clientSetIqFreq = false;
    spy::SessionState spy;
    uint64_t sentBytes = 0, sentBytesAtStat = 0;
    double lastTxMbps = 0;
    uint64_t droppedSamples = 0;
};

struct UpstreamState {
    SocketFd fd = InvalidSocket;
    bool connecting = false;
    bool connected = false;
    bool handshakeSent = false;
    bool streamingSent = false;
    double nextReconnect = 0;
    std::vector<uint8_t> in;
    ClientQueue out{0};

    // Learned from upstream Info & State
    std::string serverName, deviceName, serial, firmware, kind;
    int bits = 24;
    std::vector<uint32_t> rates;
    std::vector<float> attSteps;
    double minHz = 500, maxHz = 260e6;
    double centreHz = 7'200'000;
    uint32_t rate = 768000;
    float attDb = 0;
    bool agc = true, lna = false, canControl = true;
    std::string quality = "floor:6", coding = "auto";
    int negotiatedProto = 0;
    bool radioRunning = false;

    // Stats
    uint64_t rxBytes = 0, rxBytesAtStat = 0;
    uint64_t rxSamplesWindow = 0, rxIqBytesWindow = 0;
    uint64_t radioLost = 0, linkDropped = 0;
    double rxMbps = 0, bitsPerSample = 0;
};

std::string_view bridgeDashboardHtml()
{
    static constexpr std::string_view Html = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>OpenSpyServer Bridge</title>
<style>
:root{--bg:#0f1419;--panel:#182028;--line:#2a3542;--fg:#e6edf3;--muted:#8b98a8;--accent:#3b82f6;--ok:#22c55e;--warn:#f59e0b}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.45 system-ui,-apple-system,sans-serif;padding:20px;max-width:1100px;margin:0 auto}
header{display:flex;justify-content:space-between;align-items:baseline;border-bottom:1px solid var(--line);padding-bottom:12px;margin-bottom:18px}
h1{font-size:18px;margin:0}
.badge{font-size:12px;font-weight:600;padding:5px 12px;border-radius:999px;background:#7f1d1d;border:1px solid #ef4444;color:#fecaca}
.badge.on{background:#15803d;border-color:#22c55e;color:#fff}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(165px,1fr));gap:10px;margin-bottom:18px}
.card{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:12px}
.card .k{font-size:11px;text-transform:uppercase;color:var(--muted);letter-spacing:.04em}
.card .v{font-size:18px;font-weight:600;margin-top:4px;font-variant-numeric:tabular-nums}
section{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:14px;margin-bottom:18px}
h2{font-size:14px;margin:0 0 12px 0;color:var(--muted);text-transform:uppercase;letter-spacing:.04em}
table{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums}
th,td{text-align:left;padding:7px 8px;border-bottom:1px solid var(--line);font-size:13px}
th{color:var(--muted);font-weight:500}
.form{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:10px;align-items:end}
label{display:flex;flex-direction:column;gap:4px;font-size:12px;color:var(--muted)}
input,select,button{background:var(--bg);color:var(--fg);border:1px solid var(--line);border-radius:6px;padding:7px 9px;font-size:13px}
button{background:var(--accent);border-color:var(--accent);color:#fff;font-weight:600;cursor:pointer}
.btn-warn{background:#b45309;border-color:#b45309}
.btn-danger{background:#dc2626;border-color:#dc2626}
.msg{margin-top:10px;font-size:12px;color:var(--muted)}
.logbox{max-height:220px;overflow-y:auto;font:12px/1.5 ui-monospace,SFMono-Regular,Menlo,monospace;background:var(--bg);border:1px solid var(--line);border-radius:6px;padding:8px 10px}
.logrow{display:grid;grid-template-columns:72px 135px 1fr;gap:10px;padding:2px 0;border-bottom:1px solid rgba(42,53,66,.45)}
.logrow:last-child{border-bottom:none}
.logts{color:var(--muted)}
.logip{color:var(--accent)}
</style>
</head>
<body>
<header>
  <div>
    <h1>OpenSpyServer Bridge</h1>
    <div id="sub" style="color:var(--muted);font-size:12px">Connect SDR# to <code id="sdrurl" style="color:var(--fg);background:var(--panel);border:1px solid var(--line);padding:2px 6px;border-radius:4px">sdr://localhost:5555</code> <button type="button" id="copyurl" style="padding:2px 7px;font-size:11px;margin-left:4px">Copy</button></div>
  </div>
  <span id="status" class="badge">Disconnected</span>
</header>
<div class="grid">
  <div class="card"><div class="k">Wi-Fi In (OpenShannon)</div><div class="v" id="rx">-</div></div>
  <div class="card"><div class="k">Local Out (SDR#)</div><div class="v" id="tx">-</div></div>
  <div class="card"><div class="k">Wire Savings</div><div class="v" id="ratio">-</div></div>
  <div class="card"><div class="k">Centre / Rate</div><div class="v" id="freq">-</div></div>
  <div class="card"><div class="k">OpenShannon Bits / Sample</div><div class="v" id="bps">-</div></div>
  <div class="card"><div class="k">Drops (Radio / Link)</div><div class="v" id="drops">-</div></div>
</div>
<section>
  <h2>Upstream OpenSpyServer &amp; Local Bridge Settings</h2>
  <form id="cfg" class="form">
    <label>Remote Host<input name="remote_host" type="text" placeholder="radio-host.local"></label>
    <label>Remote Port<input name="remote_port" type="number" min="1" max="65535"></label>
    <label>Sample Rate<select name="rate"></select></label>
    <label>Centre (Hz)<input name="centre_hz" type="number" step="1"></label>
    <label>OpenShannon Quality<input name="quality" type="text" placeholder="floor:6 or bits:16"></label>
    <label>OpenShannon Coding<select name="coding"><option value="auto">auto</option><option value="samples">samples</option><option value="transform">transform</option></select></label>
    <label>Local FFT Size<select name="fft_size"><option value="1024">1024</option><option value="2048">2048</option><option value="4096">4096</option><option value="8192">8192</option><option value="16384">16384</option><option value="32768">32768</option><option value="65536">65536</option></select></label>
    <label>Local FFT FPS<input name="fft_fps" type="number" min="1" max="60"></label>
    <button type="submit">Apply / Connect</button>
    <button type="button" class="btn-warn" id="disc">Disconnect Upstream</button>
    <button type="button" class="btn-danger" id="quit">Quit Bridge</button>
  </form>
  <div class="msg" id="msg"></div>
</section>
<section>
  <h2>Local SpyServer Clients (Loopback)</h2>
  <table>
    <thead><tr><th>Peer</th><th>Name</th><th>Format</th><th>Rate</th><th>Loopback Bitrate</th><th>Dropped</th></tr></thead>
    <tbody id="clients"><tr><td colspan="6" style="color:var(--muted)">No local SpyServer clients connected</td></tr></tbody>
  </table>
</section>
<section>
  <h2>Activity Log (UTC)</h2>
  <div id="log" class="logbox"><div style="color:var(--muted)">Waiting for events...</div></div>
</section>
<script>
const $=id=>document.getElementById(id);
const esc=v=>String(v||'').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');
const fmtRate=m=>m>=1?m.toFixed(2)+' Mbps':(m*1000).toFixed(0)+' kbps';
const form=$('cfg');
let dirty=false, ratesInit=false;
form.addEventListener('input',()=>dirty=true);
function render(s){
  const st=$('status');
  if(s.upstream_connected){
    const host=s.remote_host?(s.remote_host+':'+s.remote_port):'';
    st.textContent=(s.radio_running?'● Streaming · ':'● Connected · ')+(s.device||'OpenSpyServer')+(host?(' ('+host+')'):'');
    st.className='badge on';
  }else{
    st.textContent='● Disconnected';
    st.className='badge';
  }
  const bindHost=(s.listen_bind==='0.0.0.0'||s.listen_bind==='127.0.0.1')?'localhost':s.listen_bind;
  $('sdrurl').textContent='sdr://'+bindHost+':'+s.listen_port;
  $('rx').textContent=fmtRate(s.rx_mbps);
  $('tx').textContent=fmtRate(s.tx_mbps);
  $('ratio').textContent=(s.rx_mbps>0.01&&s.tx_mbps>0.01)?((s.tx_mbps/s.rx_mbps).toFixed(1)+'x'):'-';
  $('freq').textContent=(s.centre_hz/1e6).toFixed(4)+' MHz · '+(s.rate/1e3).toFixed(0)+' kS/s';
  $('bps').textContent=s.bits_per_sample.toFixed(2)+' b/s';
  $('drops').textContent=s.radio_lost+' / '+s.link_dropped;
  if(!ratesInit&&s.rates&&s.rates.length){
    const sel=form.elements.rate;sel.innerHTML='';
    for(const r of s.rates){const o=document.createElement('option');o.value=r;o.textContent=(r/1e3)+' kS/s';sel.appendChild(o);}
    ratesInit=true;
  }
  if(!dirty){
    form.elements.remote_host.value=s.remote_host||'';
    form.elements.remote_port.value=s.remote_port||5555;
    if(ratesInit)form.elements.rate.value=s.rate;
    form.elements.centre_hz.value=s.centre_hz;
    form.elements.quality.value=s.quality;
    form.elements.coding.value=s.coding;
    form.elements.fft_size.value=String(s.fft_size);
    form.elements.fft_fps.value=s.fft_fps;
  }
  const tb=$('clients');
  if(!s.clients||!s.clients.length){tb.innerHTML='<tr><td colspan="6" style="color:var(--muted)">No local SpyServer clients connected</td></tr>';}
  else{tb.innerHTML=s.clients.map(c=>'<tr><td>'+esc(c.peer)+'</td><td>'+esc(c.name)+'</td><td>'+esc(c.format)+'</td><td>'+(c.rate/1e3).toFixed(1)+' kS/s</td><td>'+fmtRate(c.tx_mbps)+'</td><td>'+c.dropped_samples+'</td></tr>').join('');}
  const lg=$('log');
  if(s.events&&s.events.length){
    lg.innerHTML=s.events.slice().reverse().map(e=>'<div class="logrow"><span class="logts">'+esc(e.ts)+'</span><span class="logip">'+esc(e.ip)+'</span><span>'+esc(e.msg)+'</span></div>').join('');
  }
}
form.addEventListener('submit',async e=>{
  e.preventDefault();
  const payload={
    remote_host:form.elements.remote_host.value.trim(),
    remote_port:Number(form.elements.remote_port.value),
    rate:Number(form.elements.rate.value)||0,
    centre_hz:Number(form.elements.centre_hz.value)||0,
    quality:form.elements.quality.value.trim(),
    coding:form.elements.coding.value,
    fft_size:Number(form.elements.fft_size.value),
    fft_fps:Number(form.elements.fft_fps.value)
  };
  try{
    const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(payload)});
    const txt=await r.text();
    $('msg').textContent=r.ok?'Applied.':'Error '+r.status+': '+txt;
    if(r.ok){dirty=false;render(JSON.parse(txt));}
  }catch(err){$('msg').textContent='Request failed: '+err;}
});
$('disc').addEventListener('click',async()=>{
  await fetch('/api/disconnect',{method:'POST',headers:{'Content-Type':'application/json'},body:'{}'});
  $('msg').textContent='Upstream disconnected.';
});
$('quit').addEventListener('click',async()=>{
  $('msg').textContent='Shutting down bridge...';
  try{await fetch('/api/quit',{method:'POST',headers:{'Content-Type':'application/json'},body:'{}'});}catch(_){}
  $('status').textContent='● Stopped';
  $('status').className='badge';
});
$('copyurl').addEventListener('click',()=>{
  navigator.clipboard?.writeText($('sdrurl').textContent);
  $('copyurl').textContent='Copied';
  setTimeout(()=>$('copyurl').textContent='Copy',1200);
});
const es=new EventSource('/events');
es.onmessage=e=>{try{render(JSON.parse(e.data));}catch(_){}};
fetch('/api/state').then(r=>r.json()).then(render).catch(()=>{});
</script>
</body>
</html>
)HTML";
    return Html;
}

class Bridge {
public:
    explicit Bridge(Options o) : opt_(std::move(o)) {}
    int run();

private:
    bool listenOn();
    void acceptLocal();
    void startUpstream();
    void closeUpstream(const char* reason);
    void sendUpstreamSet(const Fields& f);
    void pollUpstreamRead();
    void pollUpstreamWrite();
    void handleUpstreamMsg(Msg type, const uint8_t* payload, size_t len);
    void readLocal(LocalConn& c);
    void readLocalSpy(LocalConn& c);
    void readLocalHttp(LocalConn& c);
    void flushLocal(LocalConn& c);
    void pushLocal(LocalConn& c, std::vector<uint8_t> data);
    void pushLocalStr(LocalConn& c, const std::string& s) { pushLocal(c, std::vector<uint8_t>(s.begin(), s.end())); }
    void sendSpyDeviceInfo(LocalConn& c);
    void sendSpyClientSync(LocalConn& c);
    void broadcastSpySync();
    void syncUpstreamStreaming();
    void distributeIq(const std::vector<cfloat>& samples);
    void dropDead();
    void recordEvent(const std::string& who, const std::string& msg);
    std::string buildStateJson() const;
    bool anyLocalStreaming() const;
    uint32_t spyGainIndex() const;

    Options opt_;
    SocketFd listenFd_ = InvalidSocket;
    UpstreamState up_;
    std::vector<std::unique_ptr<LocalConn>> conns_;
    uint64_t nextId_ = 1;
    std::vector<cfloat> fftHistory_;
    struct LogEntry { std::string ts, ip, msg; };
    std::deque<LogEntry> events_;
    double totalTxMbps_ = 0;
};

void Bridge::recordEvent(const std::string& who, const std::string& msg)
{
    std::string clean = who;
    if (const size_t colon = clean.rfind(':'); colon != std::string::npos) clean.resize(colon);
    events_.push_back({utcTimeText(), clean, msg});
    while (events_.size() > 100) events_.pop_front();
}

bool Bridge::anyLocalStreaming() const
{
    for (const auto& c : conns_) if (!c->dead && c->proto == WireProtocol::SpyServer && c->spy.streamingEnabled) return true;
    return false;
}

uint32_t Bridge::spyGainIndex() const
{
    if (up_.attSteps.empty()) return 0;
    size_t bestIdx = 0;
    double bestDiff = 1e9;
    for (size_t i = 0; i < up_.attSteps.size(); i++) {
        const double d = std::abs(double(up_.attSteps[i]) - double(up_.attDb));
        if (d < bestDiff) { bestDiff = d; bestIdx = i; }
    }
    return uint32_t(up_.attSteps.size() - 1 - bestIdx);
}

bool Bridge::listenOn()
{
    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ == InvalidSocket) { logLine("error", "cannot create listen socket"); return false; }
    const int one = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(opt_.listenPort));
    if (inet_pton(AF_INET, opt_.listenBind.c_str(), &a.sin_addr) != 1) {
        logLine("error", "invalid bind address: %s", opt_.listenBind.c_str());
        return false;
    }
    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(listenFd_, 16) != 0) {
        logLine("error", "cannot listen on %s:%d", opt_.listenBind.c_str(), opt_.listenPort);
        return false;
    }
    setNonBlock(listenFd_);
    socklen_t len = sizeof a;
    getsockname(listenFd_, reinterpret_cast<sockaddr*>(&a), &len);
    opt_.listenPort = ntohs(a.sin_port);
    std::printf("listening on %d\n", opt_.listenPort);
    std::fflush(stdout);
    logLine("info", "OpenSpyServer Bridge %s listening on %s:%d (SpyServer + Web UI)",
            BridgeVersion, opt_.listenBind.c_str(), opt_.listenPort);
    return true;
}

void Bridge::acceptLocal()
{
    sockaddr_in a{};
    socklen_t len = sizeof a;
    const SocketFd fd = accept(listenFd_, reinterpret_cast<sockaddr*>(&a), &len);
    if (fd == InvalidSocket) return;
    setNonBlock(fd);
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    const int sndBuf = 4 << 20;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndBuf), sizeof sndBuf);
    char ip[64] = "?";
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
    auto c = std::make_unique<LocalConn>();
    c->fd = fd;
    c->id = nextId_++;
    c->peer = std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
    c->acceptedAt = monotonicSeconds();
    conns_.push_back(std::move(c));
}

void Bridge::startUpstream()
{
    if (opt_.remoteHost.empty() || up_.fd != InvalidSocket) return;
    addrinfo hints{}, *found = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    const std::string portStr = std::to_string(opt_.remotePort);
    if (getaddrinfo(opt_.remoteHost.c_str(), portStr.c_str(), &hints, &found) != 0 || !found) {
        logLine("warning", "cannot resolve upstream %s:%d", opt_.remoteHost.c_str(), opt_.remotePort);
        up_.nextReconnect = monotonicSeconds() + 3.0;
        return;
    }
    SocketFd fd = InvalidSocket;
    for (addrinfo* ai = found; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd == InvalidSocket) continue;
        setNonBlock(fd);
        const int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        const int rcvBuf = 2 << 20;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof rcvBuf);
        const int rc = connect(fd, ai->ai_addr, int(ai->ai_addrlen));
        if (rc == 0 || sockWouldBlock()) break;
        closeSocket(fd);
        fd = InvalidSocket;
    }
    freeaddrinfo(found);
    if (fd == InvalidSocket) {
        up_.nextReconnect = monotonicSeconds() + 3.0;
        return;
    }
    up_.fd = fd;
    up_.connecting = true;
    up_.connected = false;
    up_.handshakeSent = false;
    up_.streamingSent = false;
    up_.in.clear();
    up_.out = ClientQueue{0};
    logLine("info", "connecting to upstream OpenSpyServer %s:%d", opt_.remoteHost.c_str(), opt_.remotePort);
    recordEvent("upstream", "connecting to " + opt_.remoteHost + ":" + std::to_string(opt_.remotePort));
}

void Bridge::closeUpstream(const char* reason)
{
    if (up_.fd != InvalidSocket) {
        closeSocket(up_.fd);
        up_.fd = InvalidSocket;
    }
    if (up_.connected || up_.connecting) {
        logLine("info", "upstream disconnected (%s)", reason);
        recordEvent("upstream", std::string("disconnected (") + reason + ")");
    }
    up_.connecting = false;
    up_.connected = false;
    up_.handshakeSent = false;
    up_.streamingSent = false;
    up_.radioRunning = false;
    up_.in.clear();
    up_.out = ClientQueue{0};
    fftHistory_.clear();
    up_.nextReconnect = monotonicSeconds() + 2.0;
}

void Bridge::sendUpstreamSet(const Fields& f)
{
    if (up_.fd == InvalidSocket) return;
    Item it;
    it.bytes = std::make_shared<const std::vector<uint8_t>>(textMessage(Msg::Set, f));
    up_.out.push(std::move(it));
    pollUpstreamWrite();
}

void Bridge::syncUpstreamStreaming()
{
    if (!up_.connected || !up_.handshakeSent) return;
    const bool want = anyLocalStreaming();
    if (want != up_.streamingSent) {
        up_.streamingSent = want;
        sendUpstreamSet({{"streaming", want ? "1" : "0"}});
        recordEvent("upstream", want ? "requested compressed IQ stream" : "paused IQ stream");
    }
}

void Bridge::pollUpstreamWrite()
{
    if (up_.fd == InvalidSocket) return;
    if (up_.connecting) {
        int err = 0;
        socklen_t len = sizeof err;
        if (getsockopt(up_.fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) != 0 || err != 0) {
            closeUpstream("connect failed");
            return;
        }
        up_.connecting = false;
        up_.connected = true;
        Item hello;
        hello.bytes = std::make_shared<const std::vector<uint8_t>>(textMessage(Msg::Hello, {
            {"name", "oss-bridge"},
            {"proto_min", std::to_string(ProtocolVersionMin)},
            {"proto_max", std::to_string(ProtocolVersionMax)},
            {"caps", formatHexCaps(CapTlv | CapPing)},
            {"quality", opt_.quality},
            {"coding", opt_.coding},
        }));
        up_.out.push(std::move(hello));
        up_.handshakeSent = true;
        logLine("info", "connected to upstream %s:%d", opt_.remoteHost.c_str(), opt_.remotePort);
        recordEvent("upstream", "connected to " + opt_.remoteHost + ":" + std::to_string(opt_.remotePort));
        syncUpstreamStreaming();
    }
    while (up_.fd != InvalidSocket) {
        auto [p, n] = up_.out.front();
        if (!p) return;
#ifdef _WIN32
        const int sent = send(up_.fd, reinterpret_cast<const char*>(p), int(n), 0);
#else
        const ssize_t sent = send(up_.fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
#endif
        if (sent > 0) { up_.out.consumed(size_t(sent)); continue; }
        if (sent < 0 && sockWouldBlock()) return;
        if (sent < 0 && sockInterrupted()) continue;
        closeUpstream("send error");
        return;
    }
}

void Bridge::pollUpstreamRead()
{
    if (up_.fd == InvalidSocket) return;
    uint8_t buf[65536];
    for (;;) {
#ifdef _WIN32
        const int got = recv(up_.fd, reinterpret_cast<char*>(buf), sizeof buf, 0);
#else
        const ssize_t got = recv(up_.fd, buf, sizeof buf, MSG_DONTWAIT);
#endif
        if (got > 0) {
            up_.in.insert(up_.in.end(), buf, buf + got);
            up_.rxBytes += uint64_t(got);
            continue;
        }
        if (got < 0 && sockWouldBlock()) break;
        if (got < 0 && sockInterrupted()) continue;
        closeUpstream(got == 0 ? "peer closed" : "recv error");
        return;
    }

    size_t used = 0;
    while (up_.fd != InvalidSocket) {
        MsgHeader h{};
        const Parse p = readMsgHeader(up_.in.data() + used, up_.in.size() - used, h);
        if (p == Parse::NeedMore) break;
        if (p == Parse::Bad) { closeUpstream("protocol error"); return; }
        if (up_.in.size() - used < MsgHeaderSize + h.length) break;
        handleUpstreamMsg(h.type, up_.in.data() + used + MsgHeaderSize, h.length);
        used += MsgHeaderSize + h.length;
    }
    if (used) up_.in.erase(up_.in.begin(), up_.in.begin() + long(used));
}

void Bridge::handleUpstreamMsg(Msg type, const uint8_t* payload, size_t len)
{
    switch (type) {
    case Msg::Info: {
        const Fields f = parseFields(std::string_view(reinterpret_cast<const char*>(payload), len));
        if (auto* v = find(f, "server")) up_.serverName = *v;
        if (auto* v = find(f, "device")) up_.deviceName = *v;
        if (auto* v = find(f, "serial")) up_.serial = *v;
        if (auto* v = find(f, "firmware")) up_.firmware = *v;
        if (auto* v = find(f, "kind")) up_.kind = *v;
        if (auto* v = find(f, "bits")) up_.bits = std::clamp(std::atoi(v->c_str()), 1, 32);
        if (auto* v = find(f, "min_hz")) up_.minHz = std::atof(v->c_str());
        if (auto* v = find(f, "max_hz")) up_.maxHz = std::atof(v->c_str());
        if (auto* v = find(f, "proto")) up_.negotiatedProto = std::atoi(v->c_str());
        if (auto* v = find(f, "rates")) {
            up_.rates.clear();
            std::string_view sv(*v);
            while (!sv.empty()) {
                const size_t c = sv.find(',');
                const std::string item(sv.substr(0, c));
                if (!item.empty()) up_.rates.push_back(uint32_t(std::strtoul(item.c_str(), nullptr, 10)));
                sv = c == std::string_view::npos ? std::string_view{} : sv.substr(c + 1);
            }
        }
        if (auto* v = find(f, "att_db")) {
            up_.attSteps.clear();
            std::string_view sv(*v);
            while (!sv.empty()) {
                const size_t c = sv.find(',');
                const std::string item(sv.substr(0, c));
                if (!item.empty()) up_.attSteps.push_back(float(std::atof(item.c_str())));
                sv = c == std::string_view::npos ? std::string_view{} : sv.substr(c + 1);
            }
        }
        recordEvent("upstream", "Info: " + up_.deviceName + " (" + up_.serverName + ")");
        break;
    }
    case Msg::State: {
        const Fields f = parseFields(std::string_view(reinterpret_cast<const char*>(payload), len));
        if (auto* v = find(f, "centre_hz")) up_.centreHz = std::atof(v->c_str());
        if (auto* v = find(f, "rate")) up_.rate = uint32_t(std::strtoul(v->c_str(), nullptr, 10));
        if (auto* v = find(f, "att_db")) up_.attDb = float(std::atof(v->c_str()));
        if (auto* v = find(f, "agc")) up_.agc = (*v == "1");
        if (auto* v = find(f, "lna")) up_.lna = (*v == "1");
        if (auto* v = find(f, "control")) up_.canControl = (*v == "1");
        if (auto* v = find(f, "quality")) up_.quality = *v;
        if (auto* v = find(f, "coding")) up_.coding = *v;
        for (auto& c : conns_) {
            if (!c->dead && c->proto == WireProtocol::SpyServer && !c->clientSetIqFreq) {
                c->spy.iqFrequency = uint32_t(std::clamp(up_.centreHz, 0.0, double(UINT32_MAX)));
            }
        }
        broadcastSpySync();
        break;
    }
    case Msg::Status: {
        const Fields f = parseFields(std::string_view(reinterpret_cast<const char*>(payload), len));
        if (auto* v = find(f, "radio")) up_.radioRunning = (*v == "1");
        break;
    }
    case Msg::Dropped: {
        DropNotice d{};
        if (readDropNotice(payload, len, d)) up_.linkDropped += d.count;
        break;
    }
    case Msg::Iq: {
        IqHeader h{};
        std::vector<cfloat> samples;
        if (decodeIq(payload, len, h, samples)) {
            up_.radioLost += h.lostBefore;
            up_.rxSamplesWindow += samples.size();
            up_.rxIqBytesWindow += len + MsgHeaderSize;
            distributeIq(samples);
        }
        break;
    }
    default:
        break;
    }
}

void Bridge::distributeIq(const std::vector<cfloat>& samples)
{
    if (samples.empty()) return;
    constexpr size_t MaxFftHistory = 65536;
    if (samples.size() >= MaxFftHistory) {
        fftHistory_.assign(samples.end() - long(MaxFftHistory), samples.end());
    } else {
        if (fftHistory_.size() + samples.size() > MaxFftHistory) {
            const size_t drop = fftHistory_.size() + samples.size() - MaxFftHistory;
            fftHistory_.erase(fftHistory_.begin(), fftHistory_.begin() + long(drop));
        }
        fftHistory_.insert(fftHistory_.end(), samples.begin(), samples.end());
    }
    const double now = monotonicSeconds();
    const double fftInterval = 1.0 / double(std::max<uint32_t>(1u, opt_.fftFps));
    for (auto& c : conns_) {
        if (c->dead || c->proto != WireProtocol::SpyServer || !c->spy.helloReceived || !c->spy.streamingEnabled) continue;
        constexpr size_t MaxLocalQueueBytes = 32u << 20;
        if (c->spy.wantsIq()) {
            if (c->queue.waitingBytes() < MaxLocalQueueBytes) {
                auto frame = spy::encodeIqFrame(c->spy, samples.data(), samples.size(), up_.centreHz, up_.rate);
                if (!frame.empty()) pushLocal(*c, std::move(frame));
            } else {
                c->droppedSamples += samples.size() >> std::min<uint32_t>(c->spy.iqDecimation, 8u);
            }
        }
        if (c->spy.wantsFft() && now - c->spy.lastFftTime >= fftInterval && fftHistory_.size() >= 256) {
            if (c->queue.waitingBytes() < MaxLocalQueueBytes) {
                auto fft = spy::encodeFftFrame(c->spy, fftHistory_.data(), fftHistory_.size(), opt_.fftSize);
                if (!fft.empty()) {
                    pushLocal(*c, std::move(fft));
                    c->spy.lastFftTime = now;
                }
            }
        }
        flushLocal(*c);
    }
}

void Bridge::pushLocal(LocalConn& c, std::vector<uint8_t> data)
{
    Item it;
    it.bytes = std::make_shared<const std::vector<uint8_t>>(std::move(data));
    c.queue.push(std::move(it));
}

void Bridge::flushLocal(LocalConn& c)
{
    while (!c.dead) {
        auto [p, n] = c.queue.front();
        if (!p) { if (c.closeAfterFlush) c.dead = true; return; }
#ifdef _WIN32
        const int sent = send(c.fd, reinterpret_cast<const char*>(p), int(n), 0);
#else
        const ssize_t sent = send(c.fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
#endif
        if (sent > 0) { c.queue.consumed(size_t(sent)); c.sentBytes += uint64_t(sent); continue; }
        if (sent < 0 && sockWouldBlock()) return;
        if (sent < 0 && sockInterrupted()) continue;
        c.dead = true;
    }
}

void Bridge::sendSpyDeviceInfo(LocalConn& c)
{
    spy::DeviceInfoMsg info;
    info.deviceType = up_.kind == "rtlsdr" ? spy::DeviceRtlSdr : up_.kind == "airspy" ? spy::DeviceAirspyOne : spy::DeviceAirspyHf;
    info.serial = uint32_t(std::strtoul(up_.serial.c_str(), nullptr, 16));
    info.maxSampleRate = up_.rate ? up_.rate : 768000u;
    info.maxBandwidth = uint32_t(double(info.maxSampleRate) * 0.86);
    info.decimationStages = 9;
    info.gainStages = !up_.attSteps.empty() ? uint32_t(up_.attSteps.size()) : 9u;
    info.maxGainIndex = info.gainStages > 0 ? info.gainStages - 1 : 0;
    info.minFrequency = uint32_t(std::max(0.0, up_.minHz));
    info.maxFrequency = uint32_t(std::min(double(UINT32_MAX), up_.maxHz));
    info.resolution = uint32_t(up_.bits);
    pushLocal(c, spy::encodeDeviceInfo(info, c.spy.statusSeq++));
}

void Bridge::sendSpyClientSync(LocalConn& c)
{
    if (c.proto != WireProtocol::SpyServer || !c.spy.helloReceived) return;
    spy::ClientSyncMsg sync;
    sync.canControl = up_.canControl ? 1u : 0u;
    sync.gain = spyGainIndex();
    const uint32_t devCentre = uint32_t(std::clamp(up_.centreHz, 0.0, double(UINT32_MAX)));
    const uint32_t minFreq = uint32_t(std::max(0.0, up_.minHz));
    const uint32_t maxFreq = uint32_t(std::min(double(UINT32_MAX), up_.maxHz));
    sync.deviceCentre = devCentre;
    sync.iqCentre = c.spy.iqFrequency ? c.spy.iqFrequency : devCentre;
    sync.fftCentre = devCentre;
    sync.minIqCentre = minFreq;
    sync.maxIqCentre = maxFreq;
    sync.minFftCentre = minFreq;
    sync.maxFftCentre = maxFreq;
    pushLocal(c, spy::encodeClientSync(sync, c.spy.statusSeq++));
}

void Bridge::broadcastSpySync()
{
    for (auto& c : conns_) {
        if (!c->dead && c->proto == WireProtocol::SpyServer && c->spy.helloReceived) {
            sendSpyClientSync(*c);
            flushLocal(*c);
        }
    }
}

void Bridge::readLocal(LocalConn& c)
{
    uint8_t buf[4096];
    for (;;) {
#ifdef _WIN32
        const int got = recv(c.fd, reinterpret_cast<char*>(buf), sizeof buf, 0);
#else
        const ssize_t got = recv(c.fd, buf, sizeof buf, MSG_DONTWAIT);
#endif
        if (got > 0) { c.in.insert(c.in.end(), buf, buf + got); continue; }
        if (got < 0 && sockWouldBlock()) break;
        if (got < 0 && sockInterrupted()) continue;
        c.dead = true;
        return;
    }

    if (c.proto == WireProtocol::Pending) {
        const WireProtocol p = classifyPrefix(c.in.data(), c.in.size());
        if (p == WireProtocol::Pending) return;
        if (p == WireProtocol::SpyServer || p == WireProtocol::Http) {
            c.proto = p;
        } else {
            c.dead = true;
            return;
        }
    }
    if (c.proto == WireProtocol::SpyServer) readLocalSpy(c);
    else if (c.proto == WireProtocol::Http) readLocalHttp(c);
}

void Bridge::readLocalSpy(LocalConn& c)
{
    size_t used = 0;
    while (!c.dead) {
        spy::Command cmd;
        size_t consumed = 0;
        const auto pr = spy::parseCommand(c.in.data() + used, c.in.size() - used, cmd, consumed);
        if (pr == spy::ParseResult::NeedMore) break;
        if (pr == spy::ParseResult::Bad) { c.dead = true; return; }
        used += consumed;

        if (!c.spy.helloReceived) {
            if (cmd.cmd != spy::CmdHello) { c.dead = true; return; }
            uint32_t ver = 0;
            std::string name;
            if (!spy::decodeHello(cmd.body, ver, name)) { c.dead = true; return; }
            c.spy.helloReceived = true;
            c.spy.clientProtocolVersion = ver;
            c.spy.iqFrequency = uint32_t(std::clamp(up_.centreHz, 0.0, double(UINT32_MAX)));
            c.spy.fftFrequency = c.spy.iqFrequency;
            c.name = name.substr(0, 64);
            recordEvent(c.peer, "SpyServer client '" + c.name + "' connected");
            sendSpyDeviceInfo(c);
            sendSpyClientSync(c);
            flushLocal(c);
            continue;
        }

        switch (cmd.cmd) {
        case spy::CmdGetSetting:
            sendSpyClientSync(c);
            break;
        case spy::CmdSetSetting: {
            uint32_t setting = 0, value = 0;
            if (!spy::decodeSetSetting(cmd.body, setting, value)) break;
            switch (setting) {
            case spy::SettingStreamingMode:
                c.spy.streamingMode = value;
                break;
            case spy::SettingStreamingEnabled:
                c.spy.streamingEnabled = (value != 0);
                recordEvent(c.peer, c.spy.streamingEnabled ? "started streaming" : "stopped streaming");
                syncUpstreamStreaming();
                break;
            case spy::SettingGain:
                if (!up_.attSteps.empty()) {
                    const size_t maxIdx = up_.attSteps.size() - 1;
                    const float att = up_.attSteps[maxIdx - std::min<size_t>(value, maxIdx)];
                    sendUpstreamSet({{"att_db", fmtDouble(att, 1)}, {"agc", "0"}});
                    recordEvent(c.peer, "set gain " + std::to_string(value) + " (att " + fmtDouble(att, 0) + " dB)");
                }
                break;
            case spy::SettingIqFormat:
                if (value >= spy::FormatUint8 && value <= spy::FormatFloat32) c.spy.iqFormat = value;
                break;
            case spy::SettingIqFrequency: {
                c.spy.iqFrequency = value;
                c.clientSetIqFreq = true;
                const double halfUsable = double(up_.rate) * 0.45;
                const bool inBand = std::abs(double(value) - up_.centreHz) <= halfUsable;
                const bool subband = (c.spy.iqDecimation > 0) || (c.spy.streamingMode == spy::ModeFftIq);
                if (!subband || !inBand) {
                    sendUpstreamSet({{"centre_hz", std::to_string(value)}});
                } else {
                    sendSpyClientSync(c);
                }
                break;
            }
            case spy::SettingIqDecimation:
                c.spy.iqDecimation = std::min<uint32_t>(value, 9u);
                c.spy.decAccum = {0.0f, 0.0f};
                c.spy.decCount = 0;
                sendSpyClientSync(c);
                break;
            case spy::SettingIqDigitalGain:
                c.spy.iqDigitalGainDb = int32_t(value);
                break;
            case spy::SettingFftFormat:
                c.spy.fftFormat = value;
                break;
            case spy::SettingFftFrequency:
            case spy::SettingDeviceCenterFreq:
                c.spy.fftFrequency = value;
                if (std::abs(double(value) - up_.centreHz) > 0.5) sendUpstreamSet({{"centre_hz", std::to_string(value)}});
                else sendSpyClientSync(c);
                break;
            case spy::SettingFftZoom:
                c.spy.fftDecimation = value;
                sendSpyClientSync(c);
                break;
            case spy::SettingFftDbOffset:
                c.spy.fftDbOffset = int32_t(value);
                break;
            case spy::SettingFftDbRange:
                c.spy.fftDbRange = value;
                break;
            case spy::SettingFftDisplayPixels:
                c.spy.fftDisplayPixels = value;
                break;
            default:
                break;
            }
            break;
        }
        case spy::CmdPing:
            pushLocal(c, spy::encodePong(cmd.body.data(), cmd.body.size(), c.spy.statusSeq++));
            break;
        default:
            break;
        }
    }
    c.in.erase(c.in.begin(), c.in.begin() + long(used));
    if (!c.queue.empty()) flushLocal(c);
}

void Bridge::readLocalHttp(LocalConn& c)
{
    if (c.isSse) { c.in.clear(); return; }
    web::HttpRequest req;
    size_t consumed = 0;
    const auto pr = web::parseHttpRequest(c.in.data(), c.in.size(), req, consumed);
    if (pr == web::HttpParse::NeedMore) return;
    if (pr == web::HttpParse::Bad) {
        pushLocalStr(c, web::httpResponse(400, "Bad Request", "text/plain", "bad request"));
        c.closeAfterFlush = true;
        flushLocal(c);
        return;
    }
    c.in.erase(c.in.begin(), c.in.begin() + long(consumed));
    if (!web::fromOwnPage(req, {})) {
        pushLocalStr(c, web::httpResponse(403, "Forbidden", "application/json", "{\"error\":\"asked by another site\"}"));
        c.closeAfterFlush = true;
        flushLocal(c);
        return;
    }

    if (req.method == "GET" && (req.path == "/" || req.path == "/index.html")) {
        pushLocalStr(c, web::httpResponse(200, "OK", "text/html; charset=utf-8", bridgeDashboardHtml()));
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/api/state") {
        pushLocalStr(c, web::httpResponse(200, "OK", "application/json", buildStateJson()));
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/events") {
        c.isSse = true;
        pushLocalStr(c, web::sseHeaders());
        pushLocalStr(c, web::sseEvent(buildStateJson()));
    } else if (req.method == "POST" && req.path == "/api/config") {
        std::map<std::string, std::string> kv;
        if (!web::parseFlatJsonObject(req.body, kv)) {
            pushLocalStr(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"invalid JSON\"}"));
        } else {
            bool reconnect = false;
            if (auto it = kv.find("remote_host"); it != kv.end() && it->second != opt_.remoteHost) {
                opt_.remoteHost = it->second;
                reconnect = true;
            }
            if (auto it = kv.find("remote_port"); it != kv.end()) {
                const int p = std::atoi(it->second.c_str());
                if (p > 0 && p <= 65535 && p != opt_.remotePort) { opt_.remotePort = p; reconnect = true; }
            }
            if (auto it = kv.find("fft_size"); it != kv.end()) {
                const uint32_t sz = uint32_t(std::strtoul(it->second.c_str(), nullptr, 10));
                if (sz >= 256 && sz <= 65536 && (sz & (sz - 1)) == 0) opt_.fftSize = sz;
            }
            if (auto it = kv.find("fft_fps"); it != kv.end()) {
                const uint32_t fps = uint32_t(std::strtoul(it->second.c_str(), nullptr, 10));
                if (fps >= 1 && fps <= 60) opt_.fftFps = fps;
            }
            Fields upSet;
            if (auto it = kv.find("quality"); it != kv.end() && !it->second.empty()) {
                opt_.quality = it->second;
                upSet.emplace_back("quality", opt_.quality);
            }
            if (auto it = kv.find("coding"); it != kv.end() && !it->second.empty()) {
                opt_.coding = it->second;
                upSet.emplace_back("coding", opt_.coding);
            }
            if (auto it = kv.find("rate"); it != kv.end() && std::atoi(it->second.c_str()) > 0) {
                upSet.emplace_back("rate", it->second);
            }
            if (auto it = kv.find("centre_hz"); it != kv.end() && std::atof(it->second.c_str()) > 0) {
                upSet.emplace_back("centre_hz", it->second);
            }
            if (reconnect) {
                closeUpstream("reconfiguring");
                up_.nextReconnect = 0;
                startUpstream();
            } else if (!upSet.empty() && up_.connected) {
                sendUpstreamSet(upSet);
            }
            recordEvent("gui", "updated bridge settings");
            pushLocalStr(c, web::httpResponse(200, "OK", "application/json", buildStateJson()));
        }
        c.closeAfterFlush = true;
    } else if (req.method == "POST" && req.path == "/api/disconnect") {
        opt_.remoteHost.clear();
        closeUpstream("disconnected by user");
        pushLocalStr(c, web::httpResponse(200, "OK", "application/json", buildStateJson()));
        c.closeAfterFlush = true;
    } else if (req.method == "POST" && req.path == "/api/quit") {
        recordEvent("gui", "bridge shutdown requested");
        pushLocalStr(c, web::httpResponse(200, "OK", "application/json", "{\"status\":\"stopping\"}"));
        c.closeAfterFlush = true;
        flushLocal(c);
        quitRequested = 1;
    } else {
        pushLocalStr(c, web::httpResponse(404, "Not Found", "text/plain", "not found"));
        c.closeAfterFlush = true;
    }
    flushLocal(c);
}

std::string Bridge::buildStateJson() const
{
    std::string j = "{";
    j += "\"listen_bind\":\"" + web::jsonEscape(opt_.listenBind) + "\",";
    j += "\"listen_port\":" + std::to_string(opt_.listenPort) + ",";
    j += "\"remote_host\":\"" + web::jsonEscape(opt_.remoteHost) + "\",";
    j += "\"remote_port\":" + std::to_string(opt_.remotePort) + ",";
    j += "\"upstream_connected\":" + std::string(up_.connected ? "true" : "false") + ",";
    j += "\"radio_running\":" + std::string(up_.radioRunning ? "true" : "false") + ",";
    j += "\"device\":\"" + web::jsonEscape(up_.deviceName) + "\",";
    j += "\"centre_hz\":" + fmtDouble(up_.centreHz, 0) + ",";
    j += "\"rate\":" + std::to_string(up_.rate) + ",";
    j += "\"rates\":[";
    for (size_t i = 0; i < up_.rates.size(); i++) { if (i) j += ','; j += std::to_string(up_.rates[i]); }
    j += "],";
    j += "\"quality\":\"" + web::jsonEscape(up_.quality) + "\",";
    j += "\"coding\":\"" + web::jsonEscape(up_.coding) + "\",";
    j += "\"fft_size\":" + std::to_string(opt_.fftSize) + ",";
    j += "\"fft_fps\":" + std::to_string(opt_.fftFps) + ",";
    j += "\"rx_mbps\":" + fmtDouble(up_.rxMbps, 3) + ",";
    j += "\"tx_mbps\":" + fmtDouble(totalTxMbps_, 3) + ",";
    j += "\"bits_per_sample\":" + fmtDouble(up_.bitsPerSample, 2) + ",";
    j += "\"radio_lost\":" + std::to_string(up_.radioLost) + ",";
    j += "\"link_dropped\":" + std::to_string(up_.linkDropped) + ",";
    j += "\"clients\":[";
    bool first = true;
    for (const auto& c : conns_) {
        if (c->dead || c->proto != WireProtocol::SpyServer) continue;
        if (!first) j += ',';
        first = false;
        const char* fmt = c->spy.iqFormat == spy::FormatUint8 ? "Uint8"
                        : c->spy.iqFormat == spy::FormatInt16 ? "Int16"
                        : c->spy.iqFormat == spy::FormatInt24 ? "Int24" : "Float32";
        const std::string band = c->spy.streamingMode == spy::ModeFftOnly ? "FFT only"
                               : c->spy.iqDecimation == 0 ? (std::string("Full IQ · ") + fmt)
                               : ("Subband /" + std::to_string(1u << c->spy.iqDecimation) + " · " + fmt +
                                  (c->spy.streamingMode == spy::ModeFftIq ? "+FFT" : ""));
        const uint32_t effRate = up_.rate >> std::min<uint32_t>(c->spy.iqDecimation, 8u);
        j += "{\"peer\":\"" + web::jsonEscape(c->peer) + "\",\"name\":\"" + web::jsonEscape(c->name) +
             "\",\"format\":\"" + web::jsonEscape(band) + "\",\"rate\":" + std::to_string(effRate) +
             ",\"tx_mbps\":" + fmtDouble(c->lastTxMbps, 3) + ",\"dropped_samples\":" + std::to_string(c->droppedSamples) + "}";
    }
    j += "],\"events\":[";
    for (size_t i = 0; i < events_.size(); i++) {
        if (i) j += ',';
        j += "{\"ts\":\"" + web::jsonEscape(events_[i].ts) + "\",\"ip\":\"" + web::jsonEscape(events_[i].ip) +
             "\",\"msg\":\"" + web::jsonEscape(events_[i].msg) + "\"}";
    }
    j += "]}";
    return j;
}

void Bridge::dropDead()
{
    bool spyRemoved = false;
    for (auto it = conns_.begin(); it != conns_.end();) {
        if (!(*it)->dead) { ++it; continue; }
        if ((*it)->proto == WireProtocol::SpyServer) {
            recordEvent((*it)->peer, "disconnected (" + (*it)->name + ")");
            spyRemoved = true;
        }
        closeSocket((*it)->fd);
        it = conns_.erase(it);
    }
    if (spyRemoved) syncUpstreamStreaming();
}

int Bridge::run()
{
    if (!listenOn()) return 1;
    if (!opt_.remoteHost.empty()) startUpstream();

    double lastStat = monotonicSeconds();
    double lastSse = lastStat;
    std::vector<PollFd> fds;

    while (!quitRequested) {
        const double now = monotonicSeconds();
        if (!opt_.remoteHost.empty() && up_.fd == InvalidSocket && now >= up_.nextReconnect) startUpstream();

        fds.clear();
        fds.push_back({listenFd_, POLLIN, 0});
        const bool haveUp = up_.fd != InvalidSocket;
        if (haveUp) {
            short ev = POLLIN;
            if (up_.connecting || !up_.out.empty()) ev |= POLLOUT;
            fds.push_back({up_.fd, ev, 0});
        }
        const size_t base = fds.size();
        for (auto& c : conns_) {
            short ev = POLLIN;
            if (!c->queue.empty()) ev |= POLLOUT;
            fds.push_back({c->fd, ev, 0});
        }

        const int ready = ossPoll(fds.data(), static_cast<unsigned long>(fds.size()), 50);
        if (ready > 0) {
            const size_t had = conns_.size();
            for (size_t i = 0; i < had; i++) {
                const short rev = fds[base + i].revents;
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) { if (!(rev & POLLIN)) conns_[i]->dead = true; }
                if (rev & POLLIN) readLocal(*conns_[i]);
                if (rev & POLLOUT) flushLocal(*conns_[i]);
            }
            if (haveUp) {
                const short rev = fds[1].revents;
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) { if (!(rev & POLLIN)) closeUpstream("socket error"); }
                if (up_.fd != InvalidSocket && (rev & POLLOUT)) pollUpstreamWrite();
                if (up_.fd != InvalidSocket && (rev & POLLIN)) pollUpstreamRead();
            }
            if (fds[0].revents & POLLIN) acceptLocal();
        }

        const double t = monotonicSeconds();
        for (auto& c : conns_) {
            if (!c->dead && c->proto == WireProtocol::Pending && t - c->acceptedAt >= HandshakeTimeoutSec) c->dead = true;
        }
        dropDead();

        if (t - lastStat >= 1.0) {
            const double dt = t - lastStat;
            up_.rxMbps = 8e-6 * double(up_.rxBytes - up_.rxBytesAtStat) / dt;
            up_.rxBytesAtStat = up_.rxBytes;
            up_.bitsPerSample = up_.rxSamplesWindow ? 8.0 * double(up_.rxIqBytesWindow) / double(up_.rxSamplesWindow) : 0.0;
            up_.rxSamplesWindow = up_.rxIqBytesWindow = 0;
            double txTotal = 0;
            for (auto& c : conns_) {
                if (c->proto == WireProtocol::SpyServer) {
                    c->lastTxMbps = 8e-6 * double(c->sentBytes - c->sentBytesAtStat) / dt;
                    c->sentBytesAtStat = c->sentBytes;
                    txTotal += c->lastTxMbps;
                }
            }
            totalTxMbps_ = txTotal;
            lastStat = t;
        }
        if (t - lastSse >= 0.5) {
            lastSse = t;
            bool anySse = false;
            for (auto& c : conns_) if (!c->dead && c->isSse) { anySse = true; break; }
            if (anySse) {
                const std::string ev = web::sseEvent(buildStateJson());
                for (auto& c : conns_) if (!c->dead && c->isSse && c->queue.waitingBytes() < (1u << 20)) pushLocalStr(*c, ev);
            }
        }
        for (auto& c : conns_) if (!c->queue.empty()) flushLocal(*c);
        dropDead();
    }

    closeUpstream("shutdown");
    for (auto& c : conns_) closeSocket(c->fd);
    closeSocket(listenFd_);
    return 0;
}

void usage()
{
    std::printf(
        "oss-bridge %s: translates a compressed OpenSpyServer stream into a local SpyServer endpoint + Web GUI.\n\n"
        "  --remote HOST[:PORT]   upstream OpenSpyServer address (can also be set in the Web GUI)\n"
        "  --listen-port N        local port for SDR# and the Web GUI (default %d)\n"
        "  --listen-bind ADDR     local bind address (default 127.0.0.1)\n"
        "  --quality Q            initial OSS quality (default floor:6)\n"
        "  --coding C             auto | samples | transform (default auto)\n"
        "  --fft-size N           local SpyServer FFT size 256..65536 (default 8192)\n"
        "  --fft-fps N            local SpyServer FFT FPS 1..60 (default 20)\n"
        "  --version  --help\n",
        BridgeVersion, DefaultPort);
}

} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    std::signal(SIGINT, onSignal);
#else
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
#endif

    Options o;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--version") { std::printf("oss-bridge %s (protocol %d..%d)\n", BridgeVersion, ProtocolVersionMin, ProtocolVersionMax); return 0; }
        else if (a == "--remote") {
            std::string r = value();
            if (const size_t colon = r.rfind(':'); colon != std::string::npos) {
                o.remotePort = std::atoi(r.c_str() + colon + 1);
                r.resize(colon);
            }
            o.remoteHost = r;
        }
        else if (a == "--listen-port") o.listenPort = std::atoi(value().c_str());
        else if (a == "--listen-bind") o.listenBind = value();
        else if (a == "--quality") o.quality = value();
        else if (a == "--coding") o.coding = value();
        else if (a == "--fft-size") o.fftSize = uint32_t(std::strtoul(value().c_str(), nullptr, 10));
        else if (a == "--fft-fps") o.fftFps = uint32_t(std::strtoul(value().c_str(), nullptr, 10));
        else { std::fprintf(stderr, "unknown option %s (see --help)\n", a.c_str()); return 2; }
    }

    const int rc = Bridge(o).run();
#ifdef _WIN32
    WSACleanup();
#endif
    return rc;
}
