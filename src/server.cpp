// SPDX-License-Identifier: AGPL-3.0-only
// OpenSpyServer: streams the full IQ band of an Airspy HF+ to network clients, compressed,
// while multiplexing SpyServer clients and a real-time HTTP/SSE web dashboard on the same port.
//
// Three threads. The radio's own thread hands samples to the Blocker, which cuts them into blocks. The coding thread
// (Pipeline) estimates the noise floor, chooses the step and codes each block once, for all clients. The network
// thread (Server::run) owns the sockets, the clients' queues and the radio's settings.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <mutex>
#include <sys/stat.h>
#include <thread>

#include <oss/packing.h>
#include <oss/protocol.h>
#include "announcer.h"
#include "budget.h"
#include "traffichistory.h"
#include "blocker.h"
#include "clientqueue.h"
#include "device.h"
#include "directory.h"
#include "floor.h"
#include "geodb.h"
#include "health.h"
#include "listening.h"
#include "logfile.h"
#include "mcp.h"
#include "websocket.h"
#include "mux.h"
#include "platform.h"
#include "quality.h"
#include "spyserver.h"
#include "visitors.h"
#include "webui.h"

namespace {

using namespace oss;

constexpr const char* Version = OSS_VERSION;         // from CMakeLists.txt
constexpr size_t MaxSetBytes = 65536;          // no Set/Hello message is anywhere near this
constexpr size_t MaxRawBlocksWaiting = 100;    // about a second, waiting to be coded
constexpr double HandshakeTimeoutSec = 5.0;    // bounded timeout for unclassified connections
constexpr int MaxHttpConns = 32;               // from the home network
constexpr int MaxOutsideHttpConns = 8;
constexpr double HttpTimeoutSec = 10.0;        // for a request and its answer
constexpr double StalledPageSec = 30.0;        // an open page that takes nothing
constexpr double McpTimeoutSec = 900.0;        // an MCP tool that listens to the radio
constexpr size_t MaxMcpJobs = 2;               // MCP tools that listen to the radio at once
constexpr int MaxWaitingConns = 64;            // connections that are no listener's: from outside, and as many from home
constexpr int MaxListenersPerAddress = 2;      // from one outside address
constexpr int MaxWaitingPerAddress = 8;        //     and from one outside address
constexpr size_t MaxReplyBytes = 2u << 20;     // answers waiting for a client that does not read them
constexpr double FloodWaitSec = 10;             // before an outside address that flooded the server may connect again
constexpr double CommandsPerSec = 200, CommandBurst = 400;     // far more than a program sends while its user drags the tuning
constexpr uint64_t ServerCaps = CapTlv | CapPing | CapCodecV2;

volatile std::sig_atomic_t quitRequested = 0;
void onSignal(int) { quitRequested = 1; }

int64_t realtimeNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

LogFile logFile;                                     // open once the options are read

#ifdef __GNUC__
void logLine(const char* level, const char* format, ...) __attribute__((format(printf, 2, 3)));
#endif
void logLine(const char* level, const char* format, ...)
{
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    for (char* p = text; *p; p++) if (uint8_t(*p) < 0x20 || *p == 0x7f) *p = '?';      // a client's text cannot begin a line of its own
    char line[1100];
    std::snprintf(line, sizeof line, "%-7s %s", level, text);
    static const bool hasTimes = platform::stderrHasTimes();
    const std::string timed = logTime(realtimeNs()) + " " + line;
    logFile.write(timed);
    std::fprintf(stderr, "%s\n", hasTimes ? line : timed.c_str());
    std::fflush(stderr);
}

double monotonicSeconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string hzText(double hz)
{
    char b[48];
    if (hz == std::floor(hz)) std::snprintf(b, sizeof b, "%.0f", hz); else std::snprintf(b, sizeof b, "%.3f", hz);
    return b;
}
std::string numberText(double v)
{
    char b[48];
    std::snprintf(b, sizeof b, "%g", v);
    return b;
}

/// An IPv4 or IPv6 address as one string, written the usual short way (an IPv4 address written as IPv6 comes back as IPv4); empty when it is neither.
std::string canonicalAddress(const std::string& text)
{
    in_addr four{};
    if (inet_pton(AF_INET, text.c_str(), &four) == 1) {
        char out[INET_ADDRSTRLEN];
        return inet_ntop(AF_INET, &four, out, sizeof out) ? out : std::string();
    }
    in6_addr six{};
    if (text.size() > 45 || inet_pton(AF_INET6, text.c_str(), &six) != 1) return {};
    if (IN6_IS_ADDR_V4MAPPED(&six)) {
        char out[INET_ADDRSTRLEN];
        return inet_ntop(AF_INET, six.s6_addr + 12, out, sizeof out) ? out : std::string();
    }
    char out[INET6_ADDRSTRLEN];
    return inet_ntop(AF_INET6, &six, out, sizeof out) ? out : std::string();
}

/// A name as a client gave it, without control characters.
std::string plainText(std::string s)
{
    for (char& c : s) if (uint8_t(c) < 0x20 || c == 0x7f) c = '?';
    return s;
}

bool contains(const std::vector<std::string>& list, const std::string& item) { return std::find(list.begin(), list.end(), item) != list.end(); }
std::string joined(const std::vector<std::string>& list)
{
    std::string text;
    for (const auto& item : list) text += (text.empty() ? "" : ",") + item;
    return text;
}
/// The wrappers there are to offer: none, and those this build has.
std::vector<std::string> builtWraps()
{
    std::vector<std::string> names = {"none"};
    for (const auto& w : systemPacking().wrappers) names.push_back(w.name);
    return names;
}
/// The wrappers offered unless the operator says otherwise. Not xz: a block takes it several milliseconds on a desktop,
/// which can be longer than the block lasts, and a server that falls behind drops blocks for every client.
std::vector<std::string> defaultWraps()
{
    std::vector<std::string> names = builtWraps();
    std::erase(names, "xz");
    return names;
}

const char* codingName(Coding c) { return c == Coding::Samples ? "samples" : c == Coding::Transform ? "transform" : "auto"; }

struct Options {
    std::string bind = "0.0.0.0";
    int port = DefaultPort;
    std::string device = "airspyhf";
    std::string serial;
    double bufferSeconds = 5;
    int maxClients = 4;
    int settleMs = 100;
    Quality quality;
    double centreHz = 7'200'000;
    uint32_t rate = 768000;
    std::string station, antenna, latitude, longitude;
    std::string webToken;
    bool webReadOnly = false;
    std::string webBind = "0.0.0.0";
    int webPort = -1; // -1 = multiplex HTTP on main port; 0 = disable HTTP; >0 = separate HTTP-only port
    std::string configPath;
    std::string locationsPath;          // the city database for the map of visitors
    std::string directoryHost = "directory.api.airspy.com";
    int directoryPort = 8080;
    double directorySeconds = 15;       // as often as SpyServer does
    std::vector<std::string> outside;   // addresses in the home network that pass strangers on
    std::vector<std::string> webHosts;  // further names the web page is reached by
    std::vector<std::string> trustedProxies;  // whose X-Forwarded-For names the browser client behind it
    std::vector<std::string> wsOrigins;       // the web sites whose pages may open /ws; none: any
    double idleSeconds = 120;           // a client from outside that listens to nothing for so long is closed; 0: never
    std::vector<std::string> offerCoders = {"rice", "arith", "arith2"}, offerWraps = defaultWraps();   // the packings a client may choose
    std::vector<std::string> offerLossy = {"none", "pns"};   // lossy representations a client may opt into via iq_lossy
    std::string defaultCoder = "rice";      // given to a client that lists it and chooses no coder itself
    int zstdLevel = 3, xzPreset = 1;
};

/// How the radio is set. Every change of it starts a new epoch.
struct Tuning {
    double centreHz = 7'200'000;
    uint32_t rate = 768000;
    float attDb = 0;
    bool agc = true, lna = false;
    bool operator==(const Tuning&) const = default;
};

/// Per-client packing request: coder, wrapper, optional lossy representation, and optional per-client quality override.
struct ClientPack {
    uint8_t coder = CoderRice;
    uint8_t wrap = WrapNone;
    uint8_t lossy = 0;               // 0 = none, CodecPns (64) = pns
    bool hasQuality = false;         // true when client overrode radio-wide quality via iq_quality
    int8_t qualityKind = 0;          // 0 = Floor, 1 = Bits
    int32_t qualityValueCenti = 600; // value * 100 for exact ordering
    int16_t pnsThreshTenths = 50;    // 5.0 dB default
    bool operator==(const ClientPack&) const = default;
    bool operator<(const ClientPack& o) const
    {
        return std::tie(coder, wrap, lossy, hasQuality, qualityKind, qualityValueCenti, pnsThreshTenths)
             < std::tie(o.coder, o.wrap, o.lossy, o.hasQuality, o.qualityKind, o.qualityValueCenti, o.pnsThreshTenths);
    }
    Quality toQuality() const { return {qualityKind == 0 ? Quality::Floor : Quality::Bits, double(qualityValueCenti) / 100.0}; }
    bool isDefault() const { return coder == CoderRice && wrap == WrapNone && lossy == 0 && !hasQuality; }
};

struct Encoded {
    Bytes bytes;                                    // Rice, no wrapper, radio-wide quality
    std::map<ClientPack, Bytes> packed;             // the other packings in use, by ClientPack
    std::shared_ptr<const std::vector<cfloat>> samples;
    uint64_t index = 0;
    uint32_t count = 0, epoch = 0, lostBefore = 0, clipped = 0;
    double encodeMs = 0;
};

// ------------------------------------------------------------------------------------------------ the coding thread
class Pipeline {
public:
    Pipeline(int wakeWriteFd, Quality quality) : quality_(quality), wakeWriteFd_(wakeWriteFd), thread_([this] { run(); }) {}
    ~Pipeline()
    {
        { std::lock_guard l(mu_); stop_ = true; }
        cv_.notify_all();
        thread_.join();
    }
    /// The radio's thread. A block that finds a second's worth already waiting is left out, and counted.
    void push(RawBlock&& b)
    {
        {
            std::lock_guard l(mu_);
            if (raw_.size() >= MaxRawBlocksWaiting) { skipped_ += b.samples.size() + b.lostBefore; return; }
            if (skipped_) {
                b.lostBefore = uint32_t(std::min<uint64_t>(uint64_t(b.lostBefore) + skipped_, UINT32_MAX));
                b.flags |= IqGap | IqDeviceOverrun;
                skipped_ = 0;
            }
            raw_.push_back(std::move(b));
        }
        cv_.notify_one();
    }
    /// The radio is stopped: forget what is waiting, and the floor (the next stream may be another band).
    void restart(float finestStep) { std::lock_guard l(mu_); raw_.clear(); skipped_ = 0; reset_ = true; finestStep_ = finestStep; }
    void setQuality(Quality q) { std::lock_guard l(mu_); quality_ = q; }
    void setCoding(Coding c) { std::lock_guard l(mu_); coding_ = c; }
    void setNeedOssEncode(bool need) { needOssEncode_.store(need, std::memory_order_relaxed); }
    /// The packings, besides Rice without a wrapper at the radio-wide quality, that blocks are wanted in from now on.
    void setPackings(std::vector<ClientPack> keys) { std::lock_guard l(mu_); packings_ = std::move(keys); }
    Coding coding() { std::lock_guard l(mu_); return coding_; }
    Quality quality() { std::lock_guard l(mu_); return quality_; }
    std::vector<Encoded> take() { std::lock_guard l(outMu_); return std::exchange(out_, {}); }

private:
    void run()
    {
        FloorEstimator floor;
        StepChooser chooser;
        std::map<std::pair<int8_t, int32_t>, StepChooser> clientChoosers;
        for (;;) {
            RawBlock b;
            Coding coding;
            std::vector<ClientPack> packings;
            {
                std::unique_lock l(mu_);
                cv_.wait(l, [this] { return stop_ || !raw_.empty(); });
                if (stop_) return;
                b = std::move(raw_.front());
                raw_.pop_front();
                if (std::exchange(reset_, false)) { floor.reset(); chooser = StepChooser(quality_, finestStep_); clientChoosers.clear(); }
                chooser.setQuality(quality_);
                // a fixed number of bits promises the samples themselves to that many bits: never the transform
                coding = quality_.kind == Quality::Bits ? Coding::Samples : coding_;
                packings = packings_;
            }
            const double t0 = monotonicSeconds();
            IqHeader h;
            h.sampleIndex = b.index; h.timeNs = b.timeNs; h.epoch = b.epoch;
            h.count = uint32_t(b.samples.size());
            h.lostBefore = b.lostBefore; h.flags = b.flags;
            for (const cfloat& v : b.samples) if (std::abs(v.real()) >= 0.999f || std::abs(v.imag()) >= 0.999f) h.clipped++;
            Encoded e;
            if (needOssEncode_.load(std::memory_order_relaxed)) {
                floor.add(b.samples.data(), b.samples.size());
                const double floorPwr = floor.floorPower();
                h.step = chooser.next(floorPwr);
                h.floorDb = floorPwr > 0 ? float(10 * std::log10(floorPwr)) : -200.0f;

                // Compute the DFT once per block when any active mode uses transforms
                bool needTransform = coding != Coding::Samples;
                for (const ClientPack& k : packings)
                    if (k.lossy == CodecPns || (k.hasQuality && k.qualityKind == 0)) needTransform = true;
                TransformedBlock tb;
                if (needTransform) tb = transformIq(b.samples.data(), b.samples.size());

                const QuantisedBlock q = quantiseIqFromTransform(h, b.samples.data(), tb, coding);
                e.bytes = std::make_shared<const std::vector<uint8_t>>(packIq(q));
                // Cache (hasQuality, qualityKind, qualityValueCenti, coder) -> unwrapped coded bytes
                struct PlainKey {
                    bool hasQ; int8_t qk; int32_t qv; uint8_t lossy; int16_t thresh; uint8_t coder;
                    bool operator<(const PlainKey& o) const { return std::tie(hasQ, qk, qv, lossy, thresh, coder) < std::tie(o.hasQ, o.qk, o.qv, o.lossy, o.thresh, o.coder); }
                };
                std::map<PlainKey, Bytes> coded{{{false, 0, 0, 0, 0, CoderRice}, e.bytes}};
                std::map<std::pair<int8_t, int32_t>, QuantisedBlock> qCache;
                for (const ClientPack& key : packings) {
                    const PlainKey pk{key.hasQuality, key.qualityKind, key.qualityValueCenti, key.lossy, key.lossy == CodecPns ? key.pnsThreshTenths : int16_t(0), key.coder};
                    Bytes& plain = coded[pk];
                    if (!plain) {
                        IqHeader ch = h;
                        Coding cc = coding;
                        if (key.hasQuality) {
                            const auto qid = std::make_pair(key.qualityKind, key.qualityValueCenti);
                            auto it = clientChoosers.find(qid);
                            if (it == clientChoosers.end()) it = clientChoosers.emplace(qid, StepChooser(key.toQuality(), finestStep_)).first;
                            ch.step = it->second.next(floorPwr);
                            cc = key.qualityKind == 1 ? Coding::Samples : coding;
                        }
                        if (key.lossy == CodecPns) {
                            plain = std::make_shared<const std::vector<uint8_t>>(packPnsIq(ch, tb, float(key.pnsThreshTenths) / 10.0f, key.coder));
                        } else if (!key.hasQuality) {
                            plain = std::make_shared<const std::vector<uint8_t>>(packIq(q, key.coder));
                        } else {
                            const auto qid = std::make_pair(key.qualityKind, key.qualityValueCenti);
                            auto qit = qCache.find(qid);
                            if (qit == qCache.end()) qit = qCache.emplace(qid, quantiseIqFromTransform(ch, b.samples.data(), tb, cc)).first;
                            plain = std::make_shared<const std::vector<uint8_t>>(packIq(qit->second, key.coder));
                        }
                    }
                    e.packed[key] = key.wrap == WrapNone ? plain : std::make_shared<const std::vector<uint8_t>>(wrapIq(*plain, key.wrap, &systemPacking()));
                }
                e.encodeMs = (monotonicSeconds() - t0) * 1000.0;
            }
            e.samples = std::make_shared<const std::vector<cfloat>>(std::move(b.samples));
            e.index = h.sampleIndex; e.count = h.count; e.epoch = h.epoch; e.lostBefore = h.lostBefore; e.clipped = h.clipped;
            { std::lock_guard l(outMu_); out_.push_back(std::move(e)); }
            net::wake(wakeWriteFd_);
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<RawBlock> raw_;
    uint64_t skipped_ = 0;
    bool stop_ = false, reset_ = false;
    float finestStep_ = StepChooser::Finest;
    Quality quality_;
    Coding coding_ = Coding::Auto;
    std::vector<ClientPack> packings_;
    std::mutex outMu_;
    std::vector<Encoded> out_;
    std::atomic<bool> needOssEncode_{true};
    int wakeWriteFd_;
    std::thread thread_;       // last: it uses everything above
};

// ----------------------------------------------------------------------------------------------- the network thread
struct Conn {
    int fd = -1;
    uint64_t id = 0;
    std::string peer, name = "client";
    WireProtocol proto = WireProtocol::Pending;
    double acceptedAt = 0;
    double lastSent = 0;             // when the network last took something
    double lastListened = 0;         // when it last took a stream
    double commands = CommandBurst, commandsAt = 0;      // how many more it may send now
    std::vector<uint8_t> in;
    ClientQueue queue{0};
    bool streaming = false, dead = false, closeAfterFlush = false;

    // OpenSpyServer session state
    bool ossHandshakeDone = false;
    int ossProto = 1;
    uint64_t ossCaps = 0;
    bool haveEpoch = false;
    uint32_t epochSent = 0;          // the epoch of the last State it was sent
    std::vector<std::string> iqCoders, iqWraps, iqLossy;  // the packings & lossy reps it says it can decode
    uint8_t coder = CoderRice, wrap = WrapNone, lossy = 0; // the ones it chose
    std::optional<Quality> iqQuality;                      // optional per-client quality override
    int16_t pnsThreshTenths = 50;                          // PNS threshold in 0.1 dB (default 5.0 dB)
    bool coderChosen = false;                              // it sent iq_coder itself: the server's default no longer applies
    ClientPack clientPack() const
    {
        ClientPack p;
        p.coder = coder; p.wrap = wrap; p.lossy = lossy;
        p.pnsThreshTenths = pnsThreshTenths;
        if (iqQuality) {
            p.hasQuality = true;
            p.qualityKind = iqQuality->kind == Quality::Floor ? 0 : 1;
            p.qualityValueCenti = int32_t(std::lround(iqQuality->value * 100.0));
        }
        return p;
    }

    // SpyServer session state
    spy::SessionState spy;
    spy::ClientSyncMsg syncSent;                 // the last ClientSync it was sent
    std::map<uint32_t, uint32_t> answered;       // the settings answered with one, and the value each was asked for
    uint64_t spyDroppedSamples = 0;

    // HTTP / SSE state
    bool isSse = false;
    bool mcpWaiting = false;         // its MCP request runs in a thread of its own
    std::FILE* sendFile = nullptr;   // a recording it downloads, sent piece by piece
    uint64_t sendFileLeft = 0;
    bool seesAddresses = true;       // its page shows who listens and the log
    bool httpOnlyPort = false;
    bool httpOnSdrPort = false;      // a web request to the SDR port when the page has a port of its own: only /ws
    // A browser client: the OpenShannon messages in WebSocket frames
    bool ws = false;
    std::vector<uint8_t> wsHead;     // the frame header of the message going out, while it goes
    size_t wsHeadAt = 0;
    std::vector<uint8_t> wsData;     // what its frames carried, not read yet
    bool wsInMessage = false;        // a message in pieces has begun
    bool wsRenegotiate = false;      // it had Info at once; its first Hello may still ask for another version
    Dwell dwell;                     // how long it has listened where it is
    double overSince = 0;            // when it began to ask for a wide stream with its daily budget used up; 0 if it does not
    std::string address() const { return peer.substr(0, peer.rfind(':')); }
    bool home = true;                // from the home network (directory::isHomeAddress)

    // Telemetry
    uint64_t sentBytes = 0, sentBytesAtStatus = 0;
    double lastTxMbps = 0;
    TrafficHistory traffic;

    bool isSdrClient() const { return proto == WireProtocol::Oss || proto == WireProtocol::SpyServer; }
    Conn() = default;
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;
    ~Conn() { if (sendFile) std::fclose(sendFile); }
};

/// An MCP request that talks to the radio, in a thread of its own.
struct McpJob {
    uint64_t conn = 0;
    std::thread thread;
    std::atomic<bool> done{false};
    std::string answer;
};

class Server {
public:
    explicit Server(Options o) : opt_(std::move(o))
    {
        tuning_.centreHz = opt_.centreHz;
        tuning_.rate = opt_.rate;
    }
    int run();

private:
    bool listenOn();
    void acceptClient(int sockFd, bool httpOnly);
    void readFrom(Conn& c);
    void readOss(Conn& c);
    void readSpyServer(Conn& c);
    void readHttp(Conn& c);
    void flush(Conn& c);
    void push(Conn& c, std::vector<uint8_t> message);
    bool mayCommand(Conn& c);
    void closeIdle(double now);
    void pushString(Conn& c, const std::string& s) { push(c, std::vector<uint8_t>(s.begin(), s.end())); }
    /// Bytes that go out as they are, not in a WebSocket frame of their own: the handshake's answer and control frames.
    void pushRaw(Conn& c, std::vector<uint8_t> bytes)
    {
        Item it;
        it.raw = true;
        it.bytes = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
        c.queue.push(std::move(it));
    }
    void notice(Conn& c, const char* level, const std::string& text) { push(c, textMessage(Msg::Notice, {{"level", level}, {"text", text}})); }
    void sendInfo(Conn& c);
    void sendState(Conn& c, uint32_t epoch);
    void sendStateNow(Conn& c);
    void sendStatus(Conn& c, double seconds);
    void sendSpyDeviceInfo(Conn& c);
    spy::ClientSyncMsg spyClientSync(const Conn& c);
    void sendSpyClientSync(Conn& c);
    void answerSetting(Conn& c, uint32_t setting, uint32_t value);
    void cutOff(Conn& c);
    void broadcastSpyClientSync();
    void broadcastControlChange();
    void handleSet(Conn& c, const Fields& f);
    void handlePacking(Conn& c, const Fields& f);
    bool applySettingsMap(const std::map<std::string, std::string>& kv, std::string& error);
    void loadConfig();
    bool saveConfig();
    bool applyDirectoryMap(const std::map<std::string, std::string>& kv, std::string& error);
    std::string directoryJson() const;
    bool setBanned(const std::string& ip, bool banned, std::string& error);
    std::string bansJson() const;
    bool applyBudgetMap(const std::map<std::string, std::string>& kv, std::string& error);
    std::string usageJson() const;
    void loadUsage();
    void saveUsage();
    void keepDay();
    std::string visitorsJson(int64_t since = 0);      // since: only the hours that ended at or after it (0: the whole 24 hours)
    void loadVisitors();
    void saveVisitors();
    void countListening(uint32_t seconds);
    bool takesSamples(const Conn& c) const { return running_ && c.streaming && (c.proto == WireProtocol::Oss || c.spy.wantsIq()); }
    static uint32_t stageOf(const Conn& c) { return c.proto == WireProtocol::SpyServer ? std::min<uint32_t>(c.spy.iqDecimation, 9u) : 0; }
    /// Whether the radio receives where it is tuned. A client that may not tune the radio can ask for anywhere.
    bool inBand(const Conn& c) const { return std::abs(tunedHz(c) - tuning_.centreHz) <= 0.5 * tuning_.rate; }
    /// The middle of the samples it gets; the full band counts at its own middle.
    double tunedHz(const Conn& c) const { return stageOf(c) > 0 && c.spy.iqFrequency ? double(c.spy.iqFrequency) : tuning_.centreHz; }
    void saveListening();
    std::string listeningJson(int days);
    void openLocations();
    void locateOne();
    /// What came of a connection from outside the home network.
    void visit(const Conn& c, Visitors::Kind kind, const std::string& name = {}) { if (!c.home) visitors_.became(c.address(), kind, name); }
    bool overBudget(Conn& c, uint32_t rate, double now);
    void updateListing(bool now);
    bool webAllowed(Conn& c, const web::HttpRequest& req, bool changes);
    void handleMcp(Conn& c, const web::HttpRequest& req);
    void upgradeWebSocket(Conn& c, const web::HttpRequest& req);
    void readWebSocket(Conn& c);
    void wsClose(Conn& c, uint16_t code);
    bool admitSdr(Conn& c, WireProtocol detected);
    std::string wsJson() const;
    void serveRecording(Conn& c, const web::HttpRequest& req, const std::string& name);
    void finishMcpJobs();
    bool refillFile(Conn& c);
    std::string mcpJson() const;
    bool mayControl(const Conn& c) const
    {
        return c.isSdrClient() && !c.dead && (c.id == granted_ || allowedBySettings(c));
    }
    bool allowedBySettings(const Conn& c) const { return c.ws ? wsTune_ && listing_.outsideTune : c.home || listing_.outsideTune; }
    void chooseController();
    int outsideCount(const std::string& address = {}) const;
    Tuning wantedTuning(const Conn& c) const { return held_ && held_->id == c.id ? held_->tuning : tuning_; }
    Quality wantedQuality(const Conn& c) const { return held_ && held_->id == c.id ? held_->quality : pipeline_->quality(); }
    void askTuning(const Conn& c, const Tuning& t, const Quality& q);
    void applyHeld(double now);
    int outsideLimit() const { return std::min(listing_.outsideMax, opt_.maxClients - 1); }   // one place is kept for home
    void apply(const Tuning& t, const Quality& q);
    uint32_t newEpoch();
    void fitTuning();
    bool startRadio();
    void stopRadio();
    void manageRadio();
    void distribute(const Encoded& e);
    void dropDead();
    void recordEvent(const std::string& ip, const std::string& msg);
    bool canControl(const Conn& c) const { return allowControl_ && controller_ == c.id; }
    int sdrClientCount() const;
    int httpClientCount(bool home) const;
    web::StateSnapshot buildSnapshot(bool addresses = true) const;
    uint64_t maxQueueSamples() const { return uint64_t(opt_.bufferSeconds * double(tuning_.rate)); }
    size_t maxSpyQueueBytes(const Conn& c) const;
    bool anyStreaming() const { for (auto& c : conns_) if (c->isSdrClient() && c->streaming && !c->dead) return true; return false; }
    bool anyOssStreaming() const { for (auto& c : conns_) if (c->proto == WireProtocol::Oss && c->streaming && !c->dead) return true; return false; }
    uint32_t spyGainIndex() const;

    Options opt_;
    int listenFd_ = -1, webListenFd_ = -1;
    double acceptAgainAt_ = 0, refusalLoggedAt_ = -1e9;
    std::string router_;
    double routerReadAt_ = -1e9;
    int wakePipe_[2] = {-1, -1};
    std::unique_ptr<Device> dev_;
    std::unique_ptr<Pipeline> pipeline_;
    std::unique_ptr<Blocker> blocker_;
    DeviceInfo info_;
    bool infoKnown_ = false;
    Tuning tuning_;
    bool allowControl_ = true;
    bool hideSerial_ = true;         // the radio's serial number is kept from clients and from pages outside the home network
    uint32_t fftSize_ = 1024;
    uint32_t fftFps_ = 20;
    std::vector<cfloat> fftHistory_; // rolling tail up to 65536 samples for large SpyServer FFTs
    std::vector<float> webPsdDb_;    // cached 512-bin high-res PSD for Web UI
    double lastWebPsd_ = 0;
    void updateWebPsd(bool force = false);
    struct Epoch { Tuning tuning; uint32_t stream = 0; };
    std::map<uint32_t, Epoch> epochs_;
    uint32_t currentEpoch_ = 0, stream_ = 0;
    bool running_ = false;
    double nextRadioTry_ = 0;
    std::string lastRadioError_;
    int radioFailures_ = 0;          // starts that failed in a row
    std::vector<std::unique_ptr<Conn>> conns_;
    uint64_t nextId_ = 1, controller_ = 0;
    uint64_t granted_ = 0;               // the client the owner gave control to, whatever the settings say; 0 for none
    uint64_t given_ = 0;                 // the client the owner last handed control to, for the page to offer taking it back
    bool wsEnabled_ = false;         // browser (WebSocket) clients, switched on the status page
    bool wsTune_ = false;            // and whether they may tune (only when listeners from outside may)
    bool mcpEnabled_ = false;        // the MCP endpoint, switched on the status page
    std::string mcpFilesDir_;
    std::vector<std::unique_ptr<McpJob>> mcpJobs_;
    // Telemetry & activity log
    uint64_t radioLost_ = 0, rfClipped_ = 0;
    uint64_t codedBytesWindow_ = 0, samplesWindow_ = 0;
    double bitsPerSample_ = 0, streamBps_ = 0, totalTxMbps_ = 0, encodeMs_ = 0;
    std::deque<web::LogEntry> events_;
    directory::Settings listing_;
    struct Held { uint64_t id; Tuning tuning; Quality quality; };
    std::optional<Held> held_;          // what the client in control asked for last, when it asks too often
    double outsideTuneAt_ = 0;          // when a client from outside may change the radio again
    std::vector<std::string> banned_;   // addresses whose connections are closed at once
    DayBudget budget_;
    std::map<std::string, double> floodedUntil_;  // outside addresses that flooded the server, and when they may come back
    std::string usageSaved_;            // what the usage file holds
    double lastUsageSave_ = 0;
    Visitors visitors_;
    std::string visitorsSaved_;         // what the visitors' file holds
    Listening listening_;
    std::string listeningSaved_;        // what its file holds
    double lastListeningSave_ = 0, listeningCountedAt_ = 0;
    GeoDb locations_;
    std::string locationsStamp_;        // which file that is: its number, size and time
    std::map<std::string, std::optional<Place>> places_;    // of the visitors, as far as they were looked up
    std::unique_ptr<directory::Announcer> announcer_;
};

void Server::recordEvent(const std::string& ip, const std::string& msg)
{
    std::string cleanIp = ip;
    if (const size_t colon = cleanIp.rfind(':'); colon != std::string::npos) cleanIp.resize(colon);
    events_.push_back({int64_t(std::time(nullptr)), cleanIp, msg});
    // When it is full the busiest address loses its oldest line, so that no one can push the others out.
    while (events_.size() > 100) {
        std::map<std::string, int> lines;
        for (const auto& e : events_) lines[e.ip]++;
        const auto most = std::max_element(lines.begin(), lines.end(), [](auto& a, auto& b) { return a.second < b.second; })->first;
        events_.erase(std::find_if(events_.begin(), events_.end(), [&](auto& e) { return e.ip == most; }));
    }
}

/// Queues a message. A client that lets its answers pile up is closed.
void Server::push(Conn& c, std::vector<uint8_t> message)
{
    const size_t waiting = c.proto == WireProtocol::Oss ? c.queue.waitingOtherBytes() : c.queue.waitingBytes();
    if (waiting + message.size() > MaxReplyBytes + (c.proto == WireProtocol::SpyServer ? maxSpyQueueBytes(c) : 0)) {
        if (!c.dead) logLine("warning", "client %s does not read what it is sent: closing", c.peer.c_str());
        c.dead = true;
        return;
    }
    Item it;
    it.bytes = std::make_shared<const std::vector<uint8_t>>(std::move(message));
    c.queue.push(std::move(it));
}

/// Counts one command. false, and the client is closed, when it sends them faster than any program would.
bool Server::mayCommand(Conn& c)
{
    const double now = monotonicSeconds();
    if (c.commandsAt > 0) c.commands = std::min(CommandBurst, c.commands + (now - c.commandsAt) * CommandsPerSec);
    c.commandsAt = now;
    if ((c.commands -= 1) >= 0) return true;
    logLine("warning", "client %s sends too many commands: closing", c.peer.c_str());
    cutOff(c);
    return false;
}

/// Closes a client that floods the server. One from outside has to wait before it may connect again.
void Server::cutOff(Conn& c)
{
    c.dead = true;
    if (c.home) return;
    const double now = monotonicSeconds();
    std::erase_if(floodedUntil_, [&](const auto& f) { return f.second <= now; });
    floodedUntil_[c.address()] = now + FloodWaitSec;
}

/// Closes what only holds a place: openings and web requests that do not finish, pages that take nothing, and clients
/// from outside that do not listen.
void Server::closeIdle(double now)
{
    for (auto& c : conns_) {
        if (c->dead) continue;
        const char* why = nullptr;
        if (c->proto == WireProtocol::Pending) {
            if (now - c->acceptedAt >= HandshakeTimeoutSec) why = "handshake timed out";
        } else if (c->proto == WireProtocol::Http) {
            if (!c->isSse && !c->mcpWaiting && !c->sendFile && now - c->acceptedAt >= HttpTimeoutSec) why = "web request timed out";
            if (c->mcpWaiting && now - c->acceptedAt >= McpTimeoutSec) why = "MCP request took too long";
            if (c->sendFile && !c->queue.empty() && now - c->lastSent >= StalledPageSec) why = "download takes nothing";
            if (c->isSse && !c->queue.empty() && now - c->lastSent >= StalledPageSec) why = "web page takes nothing";
        } else {
            const bool listens = c->streaming && (c->proto == WireProtocol::Oss || c->spy.wantsIq() || c->spy.wantsFft());
            if (listens) c->lastListened = c->queue.empty() ? now : std::max(c->lastListened, c->lastSent);
            if (!c->home && opt_.idleSeconds > 0 && now - c->lastListened >= opt_.idleSeconds) why = "listens to nothing";
        }
        if (!why) continue;
        logLine("warning", "client %s %s: closing", c->peer.c_str(), why);
        c->dead = true;
    }
}

size_t Server::maxSpyQueueBytes(const Conn& c) const
{
    const size_t bps = c.spy.iqFormat == spy::FormatUint8 ? 2
                     : c.spy.iqFormat == spy::FormatInt16 ? 4
                     : c.spy.iqFormat == spy::FormatInt24 ? 6
                     : c.spy.iqFormat == spy::FormatFloat32 ? 8 : 4;
    const uint32_t dec = std::min<uint32_t>(c.spy.iqDecimation, 8u);
    const double effRate = double(tuning_.rate) / double(1u << dec);
    const double want = opt_.bufferSeconds * effRate * double(bps);
    return size_t(std::clamp(want, double(2u << 20), double(64u << 20)));
}

int Server::sdrClientCount() const
{
    int n = 0;
    for (auto& c : conns_) if (!c->dead && c->isSdrClient()) n++;
    return n;
}

int Server::httpClientCount(bool home) const
{
    int n = 0;
    for (auto& c : conns_) if (!c->dead && c->proto == WireProtocol::Http && c->home == home) n++;
    return n;
}

uint32_t Server::spyGainIndex() const
{
    if (!infoKnown_ || info_.attSteps.empty()) return 0;
    size_t bestIdx = 0;
    double bestDiff = 1e9;
    for (size_t i = 0; i < info_.attSteps.size(); i++) {
        const double d = std::abs(double(info_.attSteps[i]) - double(tuning_.attDb));
        if (d < bestDiff) { bestDiff = d; bestIdx = i; }
    }
    return uint32_t(info_.attSteps.size() - 1 - bestIdx);
}

bool Server::listenOn()
{
    listenFd_ = net::open(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) { logLine("error", "cannot make a socket: %s", net::errorText(errno).c_str()); return false; }
    net::keepPort(listenFd_);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(opt_.port));
    if (inet_pton(AF_INET, opt_.bind.c_str(), &a.sin_addr) != 1) { logLine("error", "'%s' is not an IPv4 address to listen on", opt_.bind.c_str()); return false; }
    if (!net::serve(listenFd_, reinterpret_cast<sockaddr*>(&a), sizeof a)) {
        logLine("error", "cannot listen on %s:%d: %s", opt_.bind.c_str(), opt_.port, net::errorText(errno).c_str());
        return false;
    }
    net::setNonBlocking(listenFd_);
    socklen_t len = sizeof a;
    getsockname(listenFd_, reinterpret_cast<sockaddr*>(&a), &len);
    opt_.port = ntohs(a.sin_port);
    std::printf("listening on %d\n", opt_.port);
    std::fflush(stdout);
    if (opt_.webPort > 0) {
        webListenFd_ = net::open(AF_INET, SOCK_STREAM, 0);
        if (webListenFd_ < 0) { logLine("error", "cannot make web socket: %s", net::errorText(errno).c_str()); return false; }
        net::keepPort(webListenFd_);
        sockaddr_in wa{};
        wa.sin_family = AF_INET;
        wa.sin_port = htons(uint16_t(opt_.webPort));
        if (inet_pton(AF_INET, opt_.webBind.c_str(), &wa.sin_addr) != 1) {
            logLine("error", "'%s' is not an IPv4 address for --web-bind", opt_.webBind.c_str());
            return false;
        }
        if (!net::serve(webListenFd_, reinterpret_cast<sockaddr*>(&wa), sizeof wa)) {
            logLine("error", "cannot listen for web UI on %s:%d: %s", opt_.webBind.c_str(), opt_.webPort, net::errorText(errno).c_str());
            return false;
        }
        net::setNonBlocking(webListenFd_);
        logLine("info", "OpenSpyServer %s listening on %s:%d (SDR: OSS / SpyServer) and %s:%d (Web UI)",
                Version, opt_.bind.c_str(), opt_.port, opt_.webBind.c_str(), opt_.webPort);
    } else if (opt_.webPort == 0) {
        logLine("info", "OpenSpyServer %s listening on %s:%d (SDR only: OSS / SpyServer; Web UI disabled)",
                Version, opt_.bind.c_str(), opt_.port);
    } else {
        logLine("info", "OpenSpyServer %s listening on %s:%d (multiplexed: OSS / SpyServer / HTTP)",
                Version, opt_.bind.c_str(), opt_.port);
    }
    return true;
}

void Server::acceptClient(int sockFd, bool httpOnly)
{
    sockaddr_in a{};
    socklen_t len = sizeof a;
    const int fd = net::accept(sockFd, reinterpret_cast<sockaddr*>(&a), &len);
    if (fd < 0) {
        if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) acceptAgainAt_ = monotonicSeconds() + 0.2;
        return;
    }
    net::setNonBlocking(fd);
    net::setOption(fd, IPPROTO_TCP, TCP_NODELAY, 1);
    const int sndBuf = 4 << 20;
    net::setOption(fd, SOL_SOCKET, SO_SNDBUF, sndBuf);
    char ip[64] = "?";
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
    if (std::find(banned_.begin(), banned_.end(), ip) != banned_.end()) {
        logLine("info", "refused %s: banned", ip);
        visitors_.connected(ip, std::time(nullptr));
        visitors_.became(ip, Visitors::Kind::Refused);
        net::close(fd);
        return;
    }
    const double now = monotonicSeconds();
    if (now - routerReadAt_ >= 10) {
        routerReadAt_ = now;
        router_ = platform::defaultGateway();
    }
    std::vector<std::string> outside = opt_.outside;
    if (!router_.empty()) outside.push_back(router_);
    const bool home = directory::isHomeAddress(ip, outside);
    if (!home) visitors_.connected(ip, std::time(nullptr));
    if (const auto it = floodedUntil_.find(ip); it != floodedUntil_.end() && now < it->second) {
        if (now - refusalLoggedAt_ >= 10) { refusalLoggedAt_ = now; logLine("warning", "refused %s: it flooded the server a moment ago", ip); }
        net::close(fd);
        return;
    }
    int waiting = 0, same = 0;
    Conn* oldest = nullptr;
    for (auto& other : conns_) {
        if (other->dead || other->isSdrClient() || other->home != home) continue;
        waiting++;
        if (other->address() == ip) same++;
        if (!oldest && other->proto == WireProtocol::Pending) oldest = other.get();
    }
    if ((!home && same >= MaxWaitingPerAddress) || (waiting >= MaxWaitingConns && !oldest)) {
        if (now - refusalLoggedAt_ >= 10) { refusalLoggedAt_ = now; logLine("warning", "refused %s: too many connections", ip); }
        visitors_.became(ip, Visitors::Kind::Refused);      // a home address is not in the list
        net::close(fd);
        return;
    }
    if (waiting >= MaxWaitingConns) oldest->dead = true;     // whoever has said nothing longest makes room
    auto c = std::make_unique<Conn>();
    c->fd = fd;
    c->id = nextId_++;
    c->peer = std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
    c->acceptedAt = c->lastSent = c->lastListened = now;
    c->traffic.start(now);
    c->httpOnlyPort = httpOnly;
    c->home = home;
    c->queue.setMaxSamples(maxQueueSamples());
    // Client-speaks-first: wait for the initial 4..12 bytes before classifying protocol.
    conns_.push_back(std::move(c));
}

void Server::sendInfo(Conn& c)
{
    Fields f = {{"protocol", std::to_string(c.ossProto)},
                {"proto", std::to_string(c.ossProto)},
                {"proto_min", std::to_string(ProtocolVersionMin)},
                {"proto_max", std::to_string(ProtocolVersionMax)},
                {"caps", formatHexCaps(c.ossCaps)},
                {"server", std::string("OpenSpyServer ") + Version},
                {"iq_coders", joined(opt_.offerCoders)}, {"iq_wraps", joined(opt_.offerWraps)},
                {"iq_lossy", joined(opt_.offerLossy)}};
    if (infoKnown_) {
        std::string rates, att;
        for (uint32_t r : info_.rates) rates += (rates.empty() ? "" : ",") + std::to_string(r);
        for (float a : info_.attSteps) att += (att.empty() ? "" : ",") + numberText(a);
        f.insert(f.end(), {{"device", info_.name}, {"serial", hideSerial_ ? std::string() : info_.serial}, {"firmware", info_.firmware}, {"library", info_.library},
                           {"rates", rates}, {"min_hz", hzText(info_.minHz)}, {"max_hz", hzText(info_.maxHz)}, {"att_db", att},
                           {"agc", info_.agc ? "1" : "0"}, {"lna", info_.lna ? "1" : "0"},
                           {"kind", info_.kind}, {"bits", std::to_string(info_.bits)}});
    } else {
        f.emplace_back("device", "");
    }
    f.emplace_back("buffer_seconds", numberText(opt_.bufferSeconds));
    if (!opt_.station.empty()) f.emplace_back("station", opt_.station);
    if (!opt_.antenna.empty()) f.emplace_back("antenna", opt_.antenna);
    if (!opt_.latitude.empty()) f.emplace_back("latitude", opt_.latitude);
    if (!opt_.longitude.empty()) f.emplace_back("longitude", opt_.longitude);
    push(c, textMessage(Msg::Info, f));
}

void Server::sendState(Conn& c, uint32_t epoch)
{
    auto it = epochs_.find(epoch);
    const Tuning& t = it != epochs_.end() ? it->second.tuning : tuning_;
    const uint32_t stream = it != epochs_.end() ? it->second.stream : stream_;
    Fields state = {{"epoch", std::to_string(epoch)}, {"stream", std::to_string(stream)},
                    {"centre_hz", hzText(t.centreHz)}, {"rate", std::to_string(t.rate)},
                    {"att_db", numberText(t.attDb)}, {"agc", t.agc ? "1" : "0"}, {"lna", t.lna ? "1" : "0"},
                    {"quality", toString(pipeline_->quality())}, {"coding", codingName(pipeline_->coding())},
                    {"control", canControl(c) ? "1" : "0"},
                    {"iq_coder", coderName(c.coder)}, {"iq_wrap", wrapName(c.wrap)},
                    {"iq_rep", lossyName(c.lossy)},
                    {"block_samples", std::to_string(blockSamplesFor(t.rate))}};
    if (c.iqQuality) state.emplace_back("iq_quality", toString(*c.iqQuality));
    push(c, textMessage(Msg::State, state));
    c.haveEpoch = true;
    c.epochSent = epoch;
}

void Server::sendStateNow(Conn& c)
{
    if (c.proto != WireProtocol::Oss || !c.ossHandshakeDone) return;
    sendState(c, c.streaming && running_ && c.haveEpoch ? c.epochSent : currentEpoch_);
}

void Server::sendStatus(Conn& c, double seconds)
{
    const double rate = double(tuning_.rate);
    const double sentBps = 8.0 * double(c.sentBytes - c.sentBytesAtStatus) / seconds;
    c.lastTxMbps = sentBps * 1e-6;
    c.sentBytesAtStatus = c.sentBytes;
    c.traffic.tick(monotonicSeconds(), c.sentBytes);
    if (c.proto != WireProtocol::Oss || !c.ossHandshakeDone) return;
    Fields f = {{"time_ns", std::to_string(realtimeNs())},
                {"radio", running_ ? "1" : "0"},
                {"clients", std::to_string(sdrClientCount())},
                {"queue_ms", numberText(std::round(1000.0 * double(c.queue.waitingSamples()) / rate))},
                {"queue_bytes", std::to_string(c.queue.waitingBytes())},
                {"queue_dropped", std::to_string(c.queue.droppedSamples())},
                {"queue_drop_events", std::to_string(c.queue.dropEvents())},
                {"radio_lost", std::to_string(radioLost_)},
                {"bits_per_sample", numberText(std::round(bitsPerSample_ * 100) / 100)},
                {"stream_bps", numberText(std::round(streamBps_))},
                {"sent_bps", numberText(std::round(sentBps))}};
    addHealth(f);
    push(c, textMessage(Msg::Status, f));
}

void Server::sendSpyDeviceInfo(Conn& c)
{
    spy::DeviceInfoMsg info;
    info.deviceType = info_.spyType;
    info.serial = infoKnown_ && !hideSerial_ ? uint32_t(std::strtoul(info_.serial.c_str(), nullptr, 16)) : 0;
    info.maxSampleRate = tuning_.rate;
    info.maxBandwidth = uint32_t(double(tuning_.rate) * 0.86);
    info.decimationStages = 9;
    info.gainStages = infoKnown_ && !info_.attSteps.empty() ? uint32_t(info_.attSteps.size()) : 9u;
    info.maxGainIndex = info.gainStages > 0 ? info.gainStages - 1 : 0;
    info.minFrequency = infoKnown_ ? uint32_t(std::max(0.0, info_.minHz)) : 500u;
    info.maxFrequency = infoKnown_ ? uint32_t(std::min(double(UINT32_MAX), info_.maxHz)) : 260000000u;
    info.resolution = uint32_t(info_.bits);
    // With the daily budget used up only the free, narrow streams are on offer.
    info.minIqDecimation = !c.home && budget_.spent(c.address()) ? budget_.freeStage(tuning_.rate) : 0;
    info.forcedIqFormat = 0;
    push(c, spy::encodeDeviceInfo(info, c.spy.statusSeq++));
}

spy::ClientSyncMsg Server::spyClientSync(const Conn& c)
{
    spy::ClientSyncMsg sync;
    sync.canControl = canControl(c) ? 1u : 0u;
    sync.gain = spyGainIndex();
    const uint32_t devCentre = uint32_t(std::clamp(tuning_.centreHz, 0.0, double(UINT32_MAX)));
    const uint32_t halfSpan = tuning_.rate / 2;
    const uint32_t minFreq = infoKnown_ ? uint32_t(std::max(0.0, info_.minHz)) : 500u;
    const uint32_t maxFreq = infoKnown_ ? uint32_t(std::min(double(UINT32_MAX), info_.maxHz)) : 260000000u;
    sync.deviceCentre = devCentre;
    sync.iqCentre = c.spy.iqFrequency ? c.spy.iqFrequency : devCentre;
    sync.fftCentre = devCentre;
    const uint32_t maxBw = uint32_t(double(tuning_.rate) * 0.86);
    const uint32_t iqHalfBw = maxBw / (2u << std::min<uint32_t>(c.spy.iqDecimation, 9u));
    const uint32_t fftHalfBw = maxBw / 2u;
    if (sync.canControl) {
        sync.minIqCentre = minFreq + iqHalfBw;
        sync.maxIqCentre = maxFreq > iqHalfBw ? maxFreq - iqHalfBw : maxFreq;
        sync.minFftCentre = minFreq + fftHalfBw;
        sync.maxFftCentre = maxFreq > fftHalfBw ? maxFreq - fftHalfBw : maxFreq;
    } else {
        sync.minIqCentre = devCentre > halfSpan ? devCentre - halfSpan : minFreq;
        sync.maxIqCentre = devCentre < maxFreq - halfSpan ? devCentre + halfSpan : maxFreq;
        sync.minFftCentre = sync.minIqCentre;
        sync.maxFftCentre = sync.maxIqCentre;
    }
    return sync;
}

void Server::sendSpyClientSync(Conn& c)
{
    if (c.proto != WireProtocol::SpyServer || !c.spy.helloReceived) return;
    c.syncSent = spyClientSync(c);
    push(c, spy::encodeClientSync(c.syncSent, c.spy.statusSeq++));
}

/// Answers a setting, unless the client asked for the same before and nothing has changed since. A client that sends
/// its frequency again whenever it hears from the server would otherwise never stop.
void Server::answerSetting(Conn& c, uint32_t setting, uint32_t value)
{
    const auto it = c.answered.find(setting);
    if (it != c.answered.end() && it->second == value && c.syncSent == spyClientSync(c)) return;
    c.answered[setting] = value;
    sendSpyClientSync(c);
}

void Server::broadcastSpyClientSync()
{
    for (auto& c : conns_) {
        if (!c->dead && c->proto == WireProtocol::SpyServer && c->spy.helloReceived) {
            sendSpyClientSync(*c);
        }
    }
}

void Server::broadcastControlChange()
{
    for (auto& c : conns_) {
        if (c->dead) continue;
        if (c->proto == WireProtocol::Oss && c->ossHandshakeDone) sendStateNow(*c);
        else if (c->proto == WireProtocol::SpyServer && c->spy.helloReceived) sendSpyClientSync(*c);
    }
}

void Server::flush(Conn& c)
{
    while (!c.dead) {
        auto [p, n] = c.queue.front();
        if (!p) {
            if (refillFile(c)) continue;
            if (c.closeAfterFlush) c.dead = true;
            return;
        }
        if (c.ws && !c.queue.frontRaw() && !c.queue.frontStarted()) {
            c.wsHead = ws::frameHeader(ws::Binary, n);      // one OpenShannon message a frame
            c.wsHeadAt = 0;
            c.queue.startFront();                           // from now on it is not left out
        }
        if (!c.wsHead.empty()) {
            const long sent = net::send(c.fd, c.wsHead.data() + c.wsHeadAt, c.wsHead.size() - c.wsHeadAt);
            if (sent > 0) {
                c.wsHeadAt += size_t(sent);
                c.sentBytes += uint64_t(sent);
                c.lastSent = monotonicSeconds();
                if (c.wsHeadAt == c.wsHead.size()) c.wsHead.clear();
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            if (sent < 0 && errno == EINTR) continue;
            c.dead = true;
            return;
        }
        const long sent = net::send(c.fd, p, n);
        if (sent > 0) {
            c.queue.consumed(size_t(sent));
            c.sentBytes += uint64_t(sent);
            c.lastSent = monotonicSeconds();
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (sent < 0 && errno == EINTR) continue;
        c.dead = true;
    }
}

void Server::readFrom(Conn& c)
{
    uint8_t buf[4096];
    for (;;) {
        const long got = net::recv(c.fd, buf, sizeof buf);
        if (got > 0) {
            if (c.in.size() + size_t(got) > MaxSetBytes + web::MaxHttpHeaderBytes) {
                logLine("warning", "client %s exceeded input buffer: closing", c.peer.c_str());
                cutOff(c);
                return;
            }
            c.in.insert(c.in.end(), buf, buf + got);
            continue;
        }
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (got < 0 && errno == EINTR) continue;
        c.dead = true;
        return;
    }

    if (c.ws) { readWebSocket(c); return; }

    // A SpyServer ping with no Hello before it: how Airspy's directory checks that a server can be reached. It is
    // answered, and takes no listener's place.
    static constexpr uint8_t PingHeader[spy::CommandHeaderSize] = {spy::CmdPing, 0, 0, 0, 8, 0, 0, 0};
    while (c.proto == WireProtocol::Pending && !c.httpOnlyPort && !c.in.empty() &&
           std::memcmp(c.in.data(), PingHeader, std::min(c.in.size(), sizeof PingHeader)) == 0) {
        constexpr size_t Whole = sizeof PingHeader + 8;
        if (c.in.size() < Whole) return;                     // the rest is on its way
        if (!mayCommand(c)) return;
        push(c, spy::encodePong(c.in.data() + sizeof PingHeader, 8, 0));
        c.in.erase(c.in.begin(), c.in.begin() + long(Whole));
        flush(c);
    }

    if (c.proto == WireProtocol::Pending) {
        const WireProtocol detected = classifyPrefix(c.in.data(), c.in.size());
        if (detected == WireProtocol::Pending) return;
        visit(c, Visitors::Kind::Unknown);                  // until it proves to be more
        if (detected == WireProtocol::Invalid) {
            logLine("warning", "client %s sent unrecognized protocol prefix: closing", c.peer.c_str());
            c.dead = true;
            return;
        }
        if (c.httpOnlyPort && detected != WireProtocol::Http) {
            logLine("warning", "client %s sent non-HTTP traffic to web port: closing", c.peer.c_str());
            c.dead = true;
            return;
        }
        if (!c.httpOnlyPort && detected == WireProtocol::Http && opt_.webPort >= 0) c.httpOnSdrPort = true;      // only /ws
        if (detected == WireProtocol::Oss || detected == WireProtocol::SpyServer) {
            if (!admitSdr(c, detected)) return;
        } else if (detected == WireProtocol::Http) {
            if (httpClientCount(c.home) >= (c.home ? MaxHttpConns : MaxOutsideHttpConns)) {
                visit(c, Visitors::Kind::Refused);
                pushString(c, web::httpResponse(503, "Service Unavailable", "text/plain", "too many web connections"));
                c.closeAfterFlush = true;
                flush(c);
                return;
            }
            c.proto = WireProtocol::Http;
            visit(c, Visitors::Kind::Web);
        }
    }

    if (c.proto == WireProtocol::Oss) readOss(c);
    else if (c.proto == WireProtocol::SpyServer) readSpyServer(c);
    else if (c.proto == WireProtocol::Http) readHttp(c);
}

/// Takes an SDR client in, or refuses it when there is no place for it (an OpenShannon one is told why).
bool Server::admitSdr(Conn& c, WireProtocol detected)
{
    if (sdrClientCount() >= opt_.maxClients) {
        if (detected == WireProtocol::Oss) {
            notice(c, "error", "this server already has its " + std::to_string(opt_.maxClients) + " clients");
            c.closeAfterFlush = true;
            flush(c);
        } else {
            c.dead = true;
        }
        visit(c, Visitors::Kind::Refused);
        logLine("warning", "refused %s: already %d clients", c.peer.c_str(), opt_.maxClients);
        return false;
    }
    const bool sameFull = !c.home && outsideCount(c.address()) >= MaxListenersPerAddress;
    if (sameFull || (!c.home && outsideCount() >= outsideLimit())) {
        if (detected == WireProtocol::Oss) {
            notice(c, "error", sameFull ? "your address already has as many listeners as it may" : "this server has no more places for listeners from outside");
            c.closeAfterFlush = true;
            flush(c);
        } else {
            c.dead = true;
        }
        visit(c, Visitors::Kind::Refused);
        logLine("warning", "refused %s: already %d clients from %s", c.peer.c_str(), sameFull ? MaxListenersPerAddress : outsideCount(),
                sameFull ? "its address" : "outside");
        return false;
    }
    if (detected == WireProtocol::Oss && !c.home && budget_.spent(c.address()) && budget_.wide(tuning_.rate)) {
        notice(c, "error", "the daily budget of full-band samples for your address is used up");
        c.closeAfterFlush = true;
        flush(c);
        visit(c, Visitors::Kind::Refused);
        logLine("info", "refused %s: daily budget used up", c.peer.c_str());
        return false;
    }
    c.proto = detected;
    visit(c, Visitors::Kind::Client);
    budget_.seen(c.address(), c.name, !c.home, std::time(nullptr));
    if (controller_ == 0 && mayControl(c)) controller_ = c.id;
    logLine("info", "client %s classified as %s%s", c.peer.c_str(),
            detected == WireProtocol::Oss ? (c.ws ? "OpenShannon over WebSocket" : "OpenShannon") : "SpyServer",
            canControl(c) ? " (controls the radio)" : " (listens only)");
    recordEvent(c.peer, std::string("connected as ") + (detected == WireProtocol::Oss ? (c.ws ? "OpenShannon over WebSocket" : "OpenShannon") : "SpyServer") +
                            (canControl(c) ? " (controller)" : " (listener)"));
    return true;
}

/// A browser asks to become an OpenShannon client over WebSocket (RFC 6455). It is always treated as a client from
/// outside, wherever it is: any web page can open a WebSocket to any address, so where it comes from proves nothing.
void Server::upgradeWebSocket(Conn& c, const web::HttpRequest& req)
{
    auto header = [&](const char* k) { const auto it = req.headers.find(k); return it == req.headers.end() ? std::string() : it->second; };
    auto lower = [](std::string s) { for (auto& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch))); return s; };
    auto trim = [](std::string s) {
        const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    auto refuse = [&](int code, const char* text, const std::string& body, const char* extra = nullptr) {
        pushString(c, web::httpResponse(code, text, "text/plain", body, extra));
        c.closeAfterFlush = true;
        flush(c);
    };
    if (!wsEnabled_) return refuse(404, "Not Found", "browser (WebSocket) clients are off; they are switched on in the status page");
    if (!opt_.wsOrigins.empty()) {
        std::string origin = lower(trim(header("origin")));
        while (!origin.empty() && origin.back() == '/') origin.pop_back();
        bool known = false;
        for (std::string o : opt_.wsOrigins) {
            o = lower(o);
            while (!o.empty() && o.back() == '/') o.pop_back();
            known = known || o == origin;
        }
        if (!known) {
            logLine("info", "refused a browser client from %s: its page is from %s", c.peer.c_str(), origin.empty() ? "nowhere said" : origin.c_str());
            return refuse(403, "Forbidden", "pages of this site may not connect here");
        }
    }
    const std::string key = trim(header("sec-websocket-key"));
    if (req.method != "GET" || lower(header("upgrade")) != "websocket" || lower(header("connection")).find("upgrade") == std::string::npos || key.empty())
        return refuse(400, "Bad Request", "a WebSocket upgrade is expected here");
    if (trim(header("sec-websocket-version")) != "13") return refuse(426, "Upgrade Required", "WebSocket version 13 only", "Sec-WebSocket-Version: 13\r\n");

    // Behind a proxy that is trusted, the browser is the last address it put in X-Forwarded-For.
    const std::string via = c.address();
    std::string ip = via;
    if (std::find(opt_.trustedProxies.begin(), opt_.trustedProxies.end(), via) != opt_.trustedProxies.end()) {
        const std::string list = header("x-forwarded-for");
        const std::string last = trim(list.substr(list.rfind(',') == std::string::npos ? 0 : list.rfind(',') + 1));
        if (const std::string named = canonicalAddress(last); !named.empty()) ip = named;
    }
    if (ip != via) {
        visitors_.connected(ip, std::time(nullptr));
        if (std::find(banned_.begin(), banned_.end(), ip) != banned_.end()) {
            logLine("info", "refused %s (through %s): banned", ip.c_str(), via.c_str());
            visitors_.became(ip, Visitors::Kind::Refused);
            return refuse(403, "Forbidden", "banned");
        }
        if (const auto it = floodedUntil_.find(ip); it != floodedUntil_.end() && monotonicSeconds() < it->second) return refuse(429, "Too Many Requests", "wait a moment");
        c.peer = ip + c.peer.substr(c.peer.rfind(':'));
    }
    c.home = false;

    std::string protocol;      // openspyserver.v1 when it offers it; none when it offers nothing (or only others)
    for (std::string offered = header("sec-websocket-protocol"); !offered.empty();) {
        const size_t comma = offered.find(',');
        if (trim(offered.substr(0, comma)) == "openspyserver.v1") protocol = "openspyserver.v1";
        offered = comma == std::string::npos ? "" : offered.substr(comma + 1);
    }
    const std::string answer = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                               ws::acceptKey(key) + "\r\n" + (protocol.empty() ? "" : "Sec-WebSocket-Protocol: " + protocol + "\r\n") + "\r\n";
    pushRaw(c, std::vector<uint8_t>(answer.begin(), answer.end()));
    c.ws = true;
    c.isSse = false;
    if (!admitSdr(c, WireProtocol::Oss)) { flush(c); return; }
    // The upgrade said what it is, so it has Info at once, as version 1 until its first Hello asks for more.
    c.ossProto = 1;
    c.ossCaps = 0;
    c.ossHandshakeDone = true;
    c.wsRenegotiate = true;
    sendInfo(c);
    sendStateNow(c);
    if (!c.in.empty()) readWebSocket(c);
    flush(c);
}

/// Unpacks a browser client's frames: binary ones carry its OpenShannon messages; pings are answered.
void Server::readWebSocket(Conn& c)
{
    size_t used = 0;
    while (!c.dead && !c.closeAfterFlush) {
        ws::Frame f;
        size_t n = 0;
        uint16_t code = 0;
        const ws::Parse p = ws::parseFrame(c.in.data() + used, c.in.size() - used, MaxSetBytes + MsgHeaderSize, f, n, code);
        if (p == ws::Parse::NeedMore) break;
        if (p == ws::Parse::Bad) {
            logLine("warning", "browser client %s sent a bad WebSocket frame: closing", c.peer.c_str());
            wsClose(c, code);
            break;
        }
        used += n;
        if (f.opcode == ws::Ping) {
            if (!mayCommand(c)) return;
            pushRaw(c, ws::frame(ws::Pong, f.payload.data(), f.payload.size()));
        } else if (f.opcode == ws::Close) {
            pushRaw(c, ws::closeFrame(ws::Normal));
            c.closeAfterFlush = true;
        } else if (f.opcode == ws::Text || (f.opcode == ws::Continuation) != c.wsInMessage) {
            if (f.opcode == ws::Text) logLine("warning", "browser client %s sent a text frame: closing", c.peer.c_str());
            wsClose(c, f.opcode == ws::Text ? ws::Unsupported : ws::ProtocolError);
        } else if (f.opcode == ws::Binary || f.opcode == ws::Continuation) {
            c.wsData.insert(c.wsData.end(), f.payload.begin(), f.payload.end());
            c.wsInMessage = !f.fin;
            if (c.wsData.size() > MaxSetBytes + MsgHeaderSize) wsClose(c, ws::TooBig);
        }
    }
    c.in.erase(c.in.begin(), c.in.begin() + long(used));
    if (!c.wsData.empty() && !c.dead && !c.closeAfterFlush && c.proto == WireProtocol::Oss) readOss(c);
    flush(c);
}

void Server::wsClose(Conn& c, uint16_t code)
{
    pushRaw(c, ws::closeFrame(code));
    c.closeAfterFlush = true;
}

std::string Server::wsJson() const
{
    int clients = 0;
    for (const auto& c : conns_) if (c->ws && !c->dead && c->proto == WireProtocol::Oss) clients++;
    return std::string("{\"websocket_enabled\":") + (wsEnabled_ ? "true" : "false") + ",\"clients\":" + std::to_string(clients) +
           ",\"port\":" + std::to_string(opt_.port) + ",\"web_port\":" + std::to_string(opt_.webPort > 0 ? opt_.webPort : opt_.port) +
           ",\"outside_tune\":" + (listing_.outsideTune ? "true" : "false") +
           ",\"websocket_tune\":" + (wsTune_ ? "true" : "false") + "}";
}

void Server::readOss(Conn& c)
{
    std::vector<uint8_t>& in = c.ws ? c.wsData : c.in;      // a browser client's messages came in its frames
    size_t used = 0;
    while (!c.dead && !c.closeAfterFlush) {
        MsgHeader h{};
        const Parse p = readMsgHeader(in.data() + used, in.size() - used, h);
        if (p == Parse::NeedMore) break;
        if (p == Parse::Bad || h.length > MaxSetBytes) {
            logLine("warning", "client %s sent malformed OSS frame: closing", c.peer.c_str());
            c.dead = true;
            return;
        }
        if (in.size() - used < MsgHeaderSize + h.length) break;

        if (!mayCommand(c)) return;
        const uint8_t* bodyPtr = in.data() + used + MsgHeaderSize;
        size_t bodyLen = h.length;
        if (h.flags & MsgFlagHasTlv) {
            std::vector<Tlv> tlvs;
            size_t tlvBytes = 0;
            if (!decodeTlvBlock(bodyPtr, bodyLen, tlvs, tlvBytes)) {
                logLine("warning", "client %s sent malformed TLV block: closing", c.peer.c_str());
                c.dead = true;
                return;
            }
            for (const auto& t : tlvs) {
                if (t.tag & TlvTagCritical) {
                    notice(c, "error", "unsupported critical TLV tag");
                    c.closeAfterFlush = true;
                    flush(c);
                    return;
                }
            }
            bodyPtr += tlvBytes;
            bodyLen -= tlvBytes;
        }

        if (!c.ossHandshakeDone) {
            if (h.type != Msg::Hello && h.type != Msg::Set) {
                logLine("warning", "client %s opening OSS frame was neither Hello nor Set: closing", c.peer.c_str());
                c.dead = true;
                return;
            }
            const Fields f = parseFields(std::string_view(reinterpret_cast<const char*>(bodyPtr), bodyLen));
            const Negotiation neg = negotiateProtocol(f, ProtocolVersionMin, ProtocolVersionMax, ServerCaps);
            if (!neg.ok) {
                notice(c, "error", neg.error);
                c.closeAfterFlush = true;
                flush(c);
                return;
            }
            c.ossProto = neg.proto;
            c.ossCaps = neg.caps;
            c.ossHandshakeDone = true;
            sendInfo(c);
            sendStateNow(c);
            handleSet(c, f);
            flush(c);
        } else {
            if (c.wsRenegotiate && (h.type == Msg::Set || h.type == Msg::Hello)) {
                // A browser client had Info at once; its first message may ask for another version or more.
                c.wsRenegotiate = false;
                const Negotiation neg = negotiateProtocol(parseFields(std::string_view(reinterpret_cast<const char*>(bodyPtr), bodyLen)),
                                                          ProtocolVersionMin, ProtocolVersionMax, ServerCaps);
                if (!neg.ok) {
                    notice(c, "error", neg.error);
                    c.closeAfterFlush = true;
                    flush(c);
                    return;
                }
                if (neg.proto != c.ossProto || neg.caps != c.ossCaps) {
                    c.ossProto = neg.proto;
                    c.ossCaps = neg.caps;
                    sendInfo(c);
                    sendStateNow(c);
                }
            }
            if (h.type == Msg::Set || h.type == Msg::Hello) {
                handleSet(c, parseFields(std::string_view(reinterpret_cast<const char*>(bodyPtr), bodyLen)));
            } else if (h.type == Msg::Ping) {
                push(c, message(Msg::Pong, bodyPtr, bodyLen));
            }
        }
        used += MsgHeaderSize + h.length;
    }
    in.erase(in.begin(), in.begin() + long(used));
}

void Server::readSpyServer(Conn& c)
{
    size_t used = 0;
    while (!c.dead) {
        spy::Command cmd;
        size_t consumed = 0;
        const auto pr = spy::parseCommand(c.in.data() + used, c.in.size() - used, cmd, consumed);
        if (pr == spy::ParseResult::NeedMore) break;
        if (pr == spy::ParseResult::Bad) {
            logLine("warning", "SpyServer client %s sent invalid command: closing", c.peer.c_str());
            c.dead = true;
            return;
        }
        used += consumed;
        if (!mayCommand(c)) return;

        if (!c.spy.helloReceived) {
            if (cmd.cmd != spy::CmdHello) { c.dead = true; return; }
            uint32_t ver = 0;
            std::string clientName;
            if (!spy::decodeHello(cmd.body, ver, clientName)) {
                logLine("warning", "SpyServer client %s failed Hello validation: closing", c.peer.c_str());
                c.dead = true;
                return;
            }
            c.spy.helloReceived = true;
            c.spy.clientProtocolVersion = ver;
            c.spy.iqFrequency = uint32_t(std::clamp(tuning_.centreHz, 0.0, double(UINT32_MAX)));
            c.spy.fftFrequency = c.spy.iqFrequency;
            c.name = plainText(clientName.substr(0, 64));
            logLine("info", "SpyServer client %s is '%s' (v%u.%u.%u)", c.peer.c_str(), c.name.c_str(),
                    (ver >> 24) & 0xff, (ver >> 16) & 0xff, ver & 0xffff);
            recordEvent(c.peer, "identified as '" + c.name + "'");
            budget_.seen(c.address(), c.name, !c.home, std::time(nullptr));
            visit(c, Visitors::Kind::Client, c.name);
            sendSpyDeviceInfo(c);
            sendSpyClientSync(c);
            flush(c);
            continue;
        }

        switch (cmd.cmd) {
        case spy::CmdGetSetting: {
            uint32_t setting = 0;
            if (spy::decodeGetSetting(cmd.body, setting)) sendSpyClientSync(c);
            break;
        }
        case spy::CmdSetSetting: {
            uint32_t setting = 0, value = 0;
            if (!spy::decodeSetSetting(cmd.body, setting, value)) break;
            switch (setting) {
            case spy::SettingStreamingMode:
                c.spy.streamingMode = value;
                logLine("info", "SpyServer %s streamingMode=%u", c.peer.c_str(), value);
                break;
            case spy::SettingStreamingEnabled: {
                const bool want = value != 0;
                c.spy.streamingEnabled = want;
                if (want != c.streaming) {
                    c.streaming = want;
                    logLine("info", "SpyServer client %s (%s) %s", c.peer.c_str(), c.name.c_str(),
                            want ? "started streaming" : "stopped streaming");
                    recordEvent(c.peer, want ? "started streaming" : "stopped streaming");
                }
                break;
            }
            case spy::SettingGain:
                if (canControl(c) && infoKnown_ && !info_.attSteps.empty()) {
                    const size_t maxIdx = info_.attSteps.size() - 1;
                    const size_t idx = std::min<size_t>(value, maxIdx);
                    Tuning t = wantedTuning(c);
                    t.attDb = info_.attSteps[maxIdx - idx];
                    t.agc = false;
                    logLine("info", "SpyServer %s gain=%u (att %g dB)", c.peer.c_str(), value, double(t.attDb));
                    recordEvent(c.peer, "set gain " + std::to_string(value) + " (att " + numberText(t.attDb) + " dB)");
                    askTuning(c, t, wantedQuality(c));
                } else {
                    answerSetting(c, setting, value);
                }
                break;
            case spy::SettingIqFormat:
                logLine("info", "SpyServer %s iqFormat=%u", c.peer.c_str(), value);
                if (value >= spy::FormatUint8 && value <= spy::FormatFloat32) {
                    c.spy.iqFormat = value;
                    const char* fmt = value == spy::FormatUint8 ? "Uint8"
                                    : value == spy::FormatInt16 ? "Int16"
                                    : value == spy::FormatInt24 ? "Int24" : "Float32";
                    recordEvent(c.peer, std::string("set IQ format to ") + fmt);
                }
                break;
            case spy::SettingIqFrequency: {
                const bool moved = c.spy.iqFrequency != value;
                c.spy.iqFrequency = value;
                const double halfUsable = double(tuning_.rate) * 0.45;
                const bool inCurrentBand = std::abs(double(value) - wantedTuning(c).centreHz) <= halfUsable;
                const bool subbandMode = (c.spy.iqDecimation > 0) || (c.spy.streamingMode == spy::ModeFftIq);
                if (canControl(c) && (!subbandMode || !inCurrentBand)) {
                    const double lo = infoKnown_ ? info_.minHz : 0.0;
                    const double hi = infoKnown_ ? info_.maxHz : 1e12;
                    if (double(value) >= lo && double(value) <= hi && value > 0) {
                        Tuning t = wantedTuning(c);
                        t.centreHz = double(value);
                        askTuning(c, t, wantedQuality(c));
                    } else {
                        answerSetting(c, setting, value);
                    }
                } else {
                    if (moved) recordEvent(c.peer, "subband tuned to " + std::to_string(value) + " Hz");
                    answerSetting(c, setting, value);
                }
                break;
            }
            case spy::SettingIqDecimation:
                c.spy.iqDecimation = std::min<uint32_t>(value, 9u);
                c.spy.decAccum = {0.0f, 0.0f};
                c.spy.decCount = 0;
                logLine("info", "SpyServer %s iqDecimation=%u", c.peer.c_str(), c.spy.iqDecimation);
                recordEvent(c.peer, c.spy.iqDecimation == 0
                                        ? "switched to Full IQ"
                                        : ("switched to Subband /" + std::to_string(1u << c.spy.iqDecimation)));
                answerSetting(c, setting, value);
                break;
            case spy::SettingIqDigitalGain:
                c.spy.iqDigitalGainDb = int32_t(value);
                logLine("info", "SpyServer %s iqDigitalGain=%d dB", c.peer.c_str(), c.spy.iqDigitalGainDb);
                break;
            case spy::SettingFftFormat:
                c.spy.fftFormat = value;
                logLine("info", "SpyServer %s fftFormat=%u", c.peer.c_str(), value);
                break;
            case spy::SettingFftFrequency:
            case spy::SettingDeviceCenterFreq:
                c.spy.fftFrequency = value;
                if (canControl(c)) {
                    const double lo = infoKnown_ ? info_.minHz : 0.0;
                    const double hi = infoKnown_ ? info_.maxHz : 1e12;
                    if (double(value) >= lo && double(value) <= hi && value > 0 &&
                        std::abs(double(value) - wantedTuning(c).centreHz) > 0.5) {
                        Tuning t = wantedTuning(c);
                        t.centreHz = double(value);
                        askTuning(c, t, wantedQuality(c));
                    } else {
                        answerSetting(c, setting, value);
                    }
                } else {
                    answerSetting(c, setting, value);
                }
                break;
            case spy::SettingFftZoom:
                c.spy.fftDecimation = value;
                answerSetting(c, setting, value);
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
            push(c, spy::encodePong(cmd.body.data(), cmd.body.size(), c.spy.statusSeq++));
            break;
        default:
            break;
        }
    }
    c.in.erase(c.in.begin(), c.in.begin() + long(used));
    if (!c.queue.empty()) flush(c);
}

void Server::readHttp(Conn& c)
{
    if (c.isSse) { c.in.clear(); return; }
    web::HttpRequest req;
    size_t consumed = 0;
    const auto pr = web::parseHttpRequest(c.in.data(), c.in.size(), req, consumed);
    if (pr == web::HttpParse::NeedMore) return;
    if (pr == web::HttpParse::Bad) {
        pushString(c, web::httpResponse(400, "Bad Request", "text/plain", "bad request"));
        c.closeAfterFlush = true;
        flush(c);
        return;
    }
    c.in.erase(c.in.begin(), c.in.begin() + long(consumed));
    // A browser client: the web page that opened it may be any site's, so it is let in from anywhere, as an outsider.
    const auto upgrade = req.headers.find("upgrade");
    if (req.path == "/ws" || req.path.rfind("/ws?", 0) == 0 || (req.path == "/" && upgrade != req.headers.end())) {
        upgradeWebSocket(c, req);
        return;
    }
    if (c.httpOnSdrPort) {
        logLine("warning", "client %s sent HTTP to SDR-only port: closing", c.peer.c_str());
        c.dead = true;
        return;
    }
    if (!web::fromOwnPage(req, opt_.webHosts)) {
        pushString(c, web::httpResponse(403, "Forbidden", "application/json",
                                        "{\"error\":\"asked by another site, or under a name this server does not know (see --web-host)\"}"));
        c.closeAfterFlush = true;
        flush(c);
        return;
    }
    c.seesAddresses = c.home || (!opt_.webToken.empty() && web::extractAuthToken(req) == opt_.webToken);

    if (req.method == "GET" && (req.path == "/" || req.path == "/index.html")) {
        pushString(c, web::httpResponse(200, "OK", "text/html; charset=utf-8", web::dashboardHtml()));
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/api/state") {
        updateWebPsd();
        pushString(c, web::httpResponse(200, "OK", "application/json", web::serializeStateJson(buildSnapshot(c.seesAddresses))));
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/events") {
        c.isSse = true;
        pushString(c, web::sseHeaders());
        pushString(c, web::sseEvent(web::serializeStateJson(buildSnapshot(c.seesAddresses))));
    } else if (req.method == "POST" && req.path == "/api/settings") {
        if (webAllowed(c, req, true)) {
            std::map<std::string, std::string> kv;
            std::string err;
            if (!web::parseFlatJsonObject(req.body, kv)) {
                pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"invalid JSON\"}"));
            } else if (!applySettingsMap(kv, err)) {
                pushString(c, web::httpResponse(400, "Bad Request", "application/json",
                                                "{\"error\":\"" + web::jsonEscape(err) + "\"}"));
            } else {
                const bool saved = opt_.configPath.empty() || saveConfig();
                recordEvent(c.peer, saved ? "updated and saved settings via Web UI" : "updated settings via Web UI (save failed)");
                pushString(c, web::httpResponse(200, "OK", "application/json", web::serializeStateJson(buildSnapshot())));
            }
            c.closeAfterFlush = true;
        }
    } else if (req.path == "/mcp" || req.path.rfind("/mcp?", 0) == 0) {
        handleMcp(c, req);
    } else if (req.method == "GET" && req.path.rfind("/mcp/files/", 0) == 0) {
        serveRecording(c, req, req.path.substr(11));
    } else if (req.method == "GET" && req.path == "/api/websocket") {
        if (webAllowed(c, req, false)) pushString(c, web::httpResponse(200, "OK", "application/json", wsJson()));
        c.closeAfterFlush = true;
    } else if (req.method == "POST" && req.path == "/api/websocket") {
        const auto type = req.headers.find("content-type");
        std::map<std::string, std::string> kv;
        if (!webAllowed(c, req, true)) {
        } else if (type == req.headers.end() || type->second.rfind("application/json", 0) != 0 || !web::parseFlatJsonObject(req.body, kv) ||
                   (kv["websocket_enabled"] != "true" && kv["websocket_enabled"] != "false") ||
                   (kv.count("websocket_tune") && kv["websocket_tune"] != "true" && kv["websocket_tune"] != "false")) {
            pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"send {\\\"websocket_enabled\\\": true or false}\"}"));
        } else {
            wsEnabled_ = kv["websocket_enabled"] == "true";
            if (kv.count("websocket_tune")) {
                wsTune_ = kv["websocket_tune"] == "true";
                for (auto& other : conns_)
                    if (other->ws && other->id == controller_ && !mayControl(*other)) controller_ = 0;
            }
            if (!wsEnabled_) for (auto& other : conns_) if (other->ws) other->dead = true;
            const bool saved = saveConfig();
            recordEvent(c.peer, std::string("browser (WebSocket) clients ") + (wsEnabled_ ? "on" : "off") + (saved ? "" : " (save failed)"));
            pushString(c, web::httpResponse(200, "OK", "application/json", wsJson()));
        }
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/api/mcp") {
        if (webAllowed(c, req, false)) pushString(c, web::httpResponse(200, "OK", "application/json", mcpJson()));
        c.closeAfterFlush = true;
    } else if (req.method == "POST" && req.path == "/api/mcp") {
        const auto type = req.headers.find("content-type");
        std::map<std::string, std::string> kv;
        if (!webAllowed(c, req, true)) {
        } else if (type == req.headers.end() || type->second.rfind("application/json", 0) != 0 || !web::parseFlatJsonObject(req.body, kv) ||
                   (kv["mcp_enabled"] != "true" && kv["mcp_enabled"] != "false")) {
            pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"send {\\\"mcp_enabled\\\": true or false}\"}"));
        } else {
            mcpEnabled_ = kv["mcp_enabled"] == "true";
            const bool saved = saveConfig();
            recordEvent(c.peer, std::string("MCP endpoint ") + (mcpEnabled_ ? "on" : "off") + (saved ? "" : " (save failed)"));
            pushString(c, web::httpResponse(200, "OK", "application/json", mcpJson()));
        }
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/api/directory") {
        if (webAllowed(c, req, false)) pushString(c, web::httpResponse(200, "OK", "application/json", directoryJson()));
        c.closeAfterFlush = true;
    } else if (req.method == "POST" && req.path == "/api/directory") {
        const auto type = req.headers.find("content-type");      // a page of another site cannot send JSON here unasked
        std::map<std::string, std::string> kv;
        std::string err;
        if (!webAllowed(c, req, true)) {
        } else if (type == req.headers.end() || type->second.rfind("application/json", 0) != 0 || !web::parseFlatJsonObject(req.body, kv)) {
            pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"invalid JSON\"}"));
        } else if (!applyDirectoryMap(kv, err)) {
            pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"" + web::jsonEscape(err) + "\"}"));
        } else {
            const bool saved = saveConfig();
            recordEvent(c.peer, std::string("directory listing ") + (listing_.enabled ? "on" : "off") + (saved ? "" : " (save failed)"));
            pushString(c, web::httpResponse(200, "OK", "application/json", directoryJson()));
        }
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/api/bans") {
        if (webAllowed(c, req, false)) pushString(c, web::httpResponse(200, "OK", "application/json", bansJson()));
        c.closeAfterFlush = true;
    } else if (req.method == "POST" && req.path == "/api/bans") {
        const auto type = req.headers.find("content-type");
        std::map<std::string, std::string> kv;
        std::string err;
        if (!webAllowed(c, req, true)) {
        } else if (type == req.headers.end() || type->second.rfind("application/json", 0) != 0 || !web::parseFlatJsonObject(req.body, kv)) {
            pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"invalid JSON\"}"));
        } else if (kv["banned"] != "true" && kv["banned"] != "false") {
            pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"banned must be true or false\"}"));
        } else if (!setBanned(kv["ip"], kv["banned"] == "true", err)) {
            pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"" + web::jsonEscape(err) + "\"}"));
        } else {
            const bool saved = saveConfig();
            recordEvent(c.peer, (kv["banned"] == "true" ? "banned " : "removed the ban on ") + kv["ip"] + (saved ? "" : " (save failed)"));
            pushString(c, web::httpResponse(200, "OK", "application/json", bansJson()));
        }
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/api/visitors") {
        if (webAllowed(c, req, false)) {
            tm midnight = platform::localTime(std::time(nullptr));      // the page lists today, as the daily budgets count it
            midnight.tm_hour = midnight.tm_min = midnight.tm_sec = 0;
            midnight.tm_isdst = -1;
            pushString(c, web::httpResponse(200, "OK", "application/json", visitorsJson(int64_t(std::mktime(&midnight)))));
        }
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && (req.path == "/api/listening/7" || req.path == "/api/listening/30" || req.path == "/api/listening/90")) {
        if (webAllowed(c, req, false)) pushString(c, web::httpResponse(200, "OK", "application/json", listeningJson(std::atoi(req.path.c_str() + 15))));
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/world.txt") {
        pushString(c, web::httpResponse(200, "OK", "text/plain", web::worldPath()));
        c.closeAfterFlush = true;
    } else if (req.method == "GET" && req.path == "/api/usage") {
        if (webAllowed(c, req, false)) pushString(c, web::httpResponse(200, "OK", "application/json", usageJson()));
        c.closeAfterFlush = true;
    } else if (req.method == "POST" && req.path == "/api/usage") {
        const auto type = req.headers.find("content-type");
        std::map<std::string, std::string> kv;
        std::string err;
        if (!webAllowed(c, req, true)) {
        } else if (type == req.headers.end() || type->second.rfind("application/json", 0) != 0 || !web::parseFlatJsonObject(req.body, kv)) {
            pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"invalid JSON\"}"));
        } else if (!applyBudgetMap(kv, err)) {
            pushString(c, web::httpResponse(400, "Bad Request", "application/json", "{\"error\":\"" + web::jsonEscape(err) + "\"}"));
        } else {
            if (const auto it = kv.find("reset"); it != kv.end()) {
                budget_.giveBack(it->second);
                recordEvent(c.peer, "gave back the daily budget of " + it->second);
            }
            if (kv.count("budget_samples") || kv.count("budget_free_rate")) {
                const bool saved = saveConfig();
                recordEvent(c.peer, saved ? "changed the daily budget" : "changed the daily budget (save failed)");
            }
            pushString(c, web::httpResponse(200, "OK", "application/json", usageJson()));
        }
        c.closeAfterFlush = true;
    } else if (req.method == "POST" && req.path == "/api/control") {
        if (webAllowed(c, req, true)) {
            std::map<std::string, std::string> kv;
            Conn* target = nullptr;
            bool release = false;                                       // {"id":0}: the settings choose again
            if (web::parseFlatJsonObject(req.body, kv) && kv.count("id")) {
                const uint64_t targetId = std::strtoull(kv["id"].c_str(), nullptr, 10);
                release = kv["id"] == "0";
                for (auto& other : conns_)
                    if (!other->dead && other->isSdrClient() && other->id == targetId) target = other.get();
            }
            if (release) {
                granted_ = given_ = controller_ = 0;
                held_.reset();
                chooseController();
                broadcastControlChange();
                logLine("info", "control taken back via Web UI");
                recordEvent(c.peer, "took control back");
                pushString(c, web::httpResponse(200, "OK", "application/json", web::serializeStateJson(buildSnapshot())));
            } else if (!target) {
                pushString(c, web::httpResponse(404, "Not Found", "application/json", "{\"error\":\"client not found\"}"));
            } else if (!allowControl_) {
                pushString(c, web::httpResponse(409, "Conflict", "application/json", "{\"error\":\"client control is locked\"}"));
            } else {
                granted_ = allowedBySettings(*target) ? 0 : target->id;    // the settings decide again once it has gone
                controller_ = given_ = target->id;
                held_.reset();
                broadcastControlChange();
                logLine("info", "client %s (%s) given control via Web UI", target->peer.c_str(), target->name.c_str());
                recordEvent(c.peer, "gave control to " + target->peer + " (" + target->name + ")");
                pushString(c, web::httpResponse(200, "OK", "application/json", web::serializeStateJson(buildSnapshot())));
            }
            c.closeAfterFlush = true;
        }
    } else if (req.method == "POST" && req.path == "/api/disconnect") {
        if (webAllowed(c, req, true)) {
            std::map<std::string, std::string> kv;
            uint64_t targetId = 0;
            bool found = false;
            if (web::parseFlatJsonObject(req.body, kv) && kv.count("id")) {
                targetId = std::strtoull(kv["id"].c_str(), nullptr, 10);
                for (auto& other : conns_) {
                    if (!other->dead && other->isSdrClient() && other->id == targetId) {
                        if (other->proto == WireProtocol::Oss && other->ossHandshakeDone) {
                            notice(*other, "warning", "disconnected by server administrator");
                            flush(*other);
                        }
                        other->dead = true;
                        found = true;
                        logLine("info", "client %s (%s) disconnected via Web UI", other->peer.c_str(), other->name.c_str());
                        recordEvent(c.peer, "disconnected " + other->peer + " (" + other->name + ")");
                        break;
                    }
                }
            }
            if (!found) {
                pushString(c, web::httpResponse(404, "Not Found", "application/json", "{\"error\":\"client not found\"}"));
            } else {
                pushString(c, web::httpResponse(200, "OK", "application/json", web::serializeStateJson(buildSnapshot())));
            }
            c.closeAfterFlush = true;
        }
    } else if (req.method == "OPTIONS") {
        pushString(c, web::httpResponse(204, "No Content", "text/plain", "",
                                        "Allow: GET, POST, OPTIONS\r\n"));
        c.closeAfterFlush = true;
    } else {
        pushString(c, web::httpResponse(404, "Not Found", "text/plain", "not found"));
        c.closeAfterFlush = true;
    }
    flush(c);
}

web::StateSnapshot Server::buildSnapshot(bool addresses) const
{
    web::StateSnapshot s;
    s.serverVersion = std::string("OpenSpyServer ") + Version;
    s.deviceName = infoKnown_ ? info_.name : "";
    s.serial = infoKnown_ && (!hideSerial_ || addresses) ? info_.serial : "";      // the home network sees it
    s.hideSerial = hideSerial_;
    s.firmware = infoKnown_ ? info_.firmware : "";
    s.station = opt_.station;
    s.antenna = opt_.antenna;
    s.radioRunning = running_;
    s.centreHz = tuning_.centreHz;
    s.rate = tuning_.rate;
    if (infoKnown_) {
        s.rates = info_.rates;
        s.minHz = info_.minHz;
        s.maxHz = info_.maxHz;
        s.attSteps = info_.attSteps;
        s.hasAgc = info_.agc;
        s.hasLna = info_.lna;
    }
    s.attDb = tuning_.attDb;
    s.agc = tuning_.agc;
    s.lna = tuning_.lna;
    s.quality = toString(pipeline_->quality());
    s.coding = codingName(pipeline_->coding());
    s.bufferSeconds = opt_.bufferSeconds;
    s.fftSize = fftSize_;
    s.fftFps = fftFps_;
    s.allowControl = allowControl_;
    s.readOnly = opt_.webReadOnly;
    s.budgetSamples = budget_.daily;
    s.budgetFreeRate = budget_.freeRate;
    s.authRequired = !opt_.webToken.empty();
    s.radioLost = radioLost_;
    s.rfClipped = rfClipped_;
    s.totalTxMbps = totalTxMbps_;
    s.streamMbps = streamBps_ * 1e-6;
    s.bitsPerSample = bitsPerSample_;
    s.encodeMs = encodeMs_;
    s.psdDb = running_ ? webPsdDb_ : std::vector<float>{};
    const double maxQ = double(std::max<uint64_t>(1, maxQueueSamples()));
    for (const auto& c : conns_) {
        if (c->dead || !c->isSdrClient()) continue;
        web::ClientSnapshot cs;
        cs.id = c->id;
        cs.peer = addresses ? c->peer : "hidden";
        cs.protocol = c->proto == WireProtocol::SpyServer ? "SpyServer" : ("OpenShannon v" + std::to_string(c->ossProto) + (c->ws ? " (WebSocket)" : ""));
        cs.name = c->name;
        cs.tunedHz = takesSamples(*c) ? tunedHz(*c) : 0;
        cs.inBand = inBand(*c);
        cs.connectedSec = uint32_t(std::max(0.0, monotonicSeconds() - c->acceptedAt));
        if (const auto at = places_.find(c->address()); addresses && !c->home && at != places_.end() && at->second) {
            const Place& p = *at->second;
            for (const std::string& part : {p.city, p.region == p.city ? std::string() : p.region, p.country})
                if (!part.empty()) cs.place += (cs.place.empty() ? "" : ", ") + part;
        }
        if (c->proto == WireProtocol::SpyServer) {
            const char* fmt = c->spy.iqFormat == spy::FormatUint8 ? "Uint8"
                            : c->spy.iqFormat == spy::FormatInt16 ? "Int16"
                            : c->spy.iqFormat == spy::FormatInt24 ? "Int24"
                            : c->spy.iqFormat == spy::FormatFloat32 ? "Float32" : "Int16";
            if (c->spy.streamingMode == spy::ModeFftOnly) {
                cs.format = "FFT only";
            } else {
                const std::string band = c->spy.iqDecimation == 0
                                             ? "Full IQ"
                                             : ("Subband /" + std::to_string(1u << c->spy.iqDecimation));
                const char* suffix = c->spy.streamingMode == spy::ModeFftIq ? "+FFT" : "";
                cs.format = band + " · " + fmt + suffix;
            }
        } else {
            const Quality effQ = c->iqQuality ? *c->iqQuality : pipeline_->quality();
            cs.format = std::string("Full IQ · ") + toString(effQ) + " (" + (c->lossy == CodecPns ? "pns" : codingName(pipeline_->coding())) + ")";
            cs.packing = coderName(c->coder);
            if (c->lossy == CodecPns) cs.packing = std::string("pns/") + cs.packing;
            if (c->wrap != WrapNone) cs.packing += std::string("+") + wrapName(c->wrap);
        }
        cs.canControl = canControl(*c);
        cs.controlGiven = c->id == given_ && controller_ == c->id;
        cs.home = c->home;
        cs.fftOnly = c->proto == WireProtocol::SpyServer && c->spy.streamingMode == spy::ModeFftOnly;
        { const auto use = budget_.of(c->address()); cs.samplesToday = use.samples; cs.budgetUsed = use.counted; }
        cs.streaming = c->streaming;
        cs.decimation = c->proto == WireProtocol::SpyServer ? c->spy.iqDecimation : 0;
        cs.rate = cs.decimation ? (tuning_.rate >> cs.decimation) : tuning_.rate;
        cs.txMbps = c->lastTxMbps;
        if (c->proto == WireProtocol::SpyServer) {
            cs.droppedSamples = c->spyDroppedSamples;
            const double maxB = double(std::max<size_t>(1, maxSpyQueueBytes(*c)));
            cs.queueFillPct = std::min(100.0, 100.0 * double(c->queue.waitingBytes()) / maxB);
        } else {
            cs.droppedSamples = c->queue.droppedSamples();
            cs.queueFillPct = std::min(100.0, 100.0 * double(c->queue.waitingSamples()) / maxQ);
        }
        cs.historyStepSec = TrafficHistory::StepSec;
        cs.txHistoryMbps.assign(c->traffic.mbps().begin(), c->traffic.mbps().end());
        s.clients.push_back(std::move(cs));
    }
    if (addresses) s.events.assign(events_.begin(), events_.end());
    return s;
}

bool Server::applySettingsMap(const std::map<std::string, std::string>& kv, std::string& error)
{
    auto parseNum = [](const std::string& s, double& out) {
        char* end = nullptr;
        out = std::strtod(s.c_str(), &end);
        return !s.empty() && end == s.c_str() + s.size() && std::isfinite(out);
    };
    auto parseBool = [](const std::string& s, bool& out) {
        if (s == "true" || s == "1") { out = true; return true; }
        if (s == "false" || s == "0") { out = false; return true; }
        return false;
    };

    Tuning t = tuning_;
    Quality q = pipeline_->quality();
    Coding newCoding = pipeline_->coding();
    bool newAllowControl = allowControl_;
    bool newHideSerial = hideSerial_;
    double v = 0;

    if (auto it = kv.find("centre_hz"); it != kv.end()) {
        const double lo = infoKnown_ ? info_.minHz : 0.0, hi = infoKnown_ ? info_.maxHz : 1e12;
        if (!parseNum(it->second, v) || v < lo || v > hi || v <= 0) { error = "centre_hz out of range"; return false; }
        t.centreHz = v;
    }
    if (auto it = kv.find("rate"); it != kv.end()) {
        bool ok = parseNum(it->second, v) && v > 0 && v == std::floor(v) && v < 4e9;
        if (ok && infoKnown_) { ok = false; for (uint32_t r : info_.rates) if (double(r) == v) ok = true; }
        if (!ok) { error = "unsupported sample rate"; return false; }
        t.rate = uint32_t(v);
    }
    for (const char* k : {"att_db", "gain"}) {
        if (auto it = kv.find(k); it != kv.end()) {
            if (!parseNum(it->second, v) || v < 0 || v > 120) { error = "invalid att_db/gain"; return false; }
            float best = float(v);
            if (infoKnown_ && !info_.attSteps.empty()) {
                best = info_.attSteps.front();
                for (float a : info_.attSteps) if (std::abs(double(a) - v) < std::abs(double(best) - v)) best = a;
            }
            t.attDb = best;
        }
    }
    if (auto it = kv.find("agc"); it != kv.end()) {
        if (!parseBool(it->second, t.agc)) { error = "invalid agc"; return false; }
    }
    for (const char* k : {"lna", "bias_t"}) {
        if (auto it = kv.find(k); it != kv.end()) {
            if (!parseBool(it->second, t.lna)) { error = "invalid lna/bias_t"; return false; }
        }
    }
    if (auto it = kv.find("quality"); it != kv.end()) {
        auto parsed = parseQuality(it->second);
        if (!parsed) { error = "invalid quality"; return false; }
        q = *parsed;
    }
    if (auto it = kv.find("coding"); it != kv.end()) {
        if (it->second == "auto") newCoding = Coding::Auto;
        else if (it->second == "samples") newCoding = Coding::Samples;
        else if (it->second == "transform") newCoding = Coding::Transform;
        else { error = "invalid coding"; return false; }
    }
    if (auto it = kv.find("allow_control"); it != kv.end()) {
        if (!parseBool(it->second, newAllowControl)) { error = "invalid allow_control"; return false; }
    }
    if (auto it = kv.find("hide_serial"); it != kv.end()) {
        if (!parseBool(it->second, newHideSerial)) { error = "invalid hide_serial"; return false; }
    }
    if (auto it = kv.find("buffer_seconds"); it != kv.end()) {
        if (!parseNum(it->second, v) || v < 0.1 || v > 60.0) { error = "buffer_seconds must be 0.1..60"; return false; }
        opt_.bufferSeconds = v;
        for (auto& c : conns_) c->queue.setMaxSamples(maxQueueSamples());
    }
    if (auto it = kv.find("fft_size"); it != kv.end()) {
        if (!parseNum(it->second, v) || v < 256 || v > 65536 || v != std::floor(v)) { error = "fft_size must be 256..65536"; return false; }
        const uint32_t sz = uint32_t(v);
        if ((sz & (sz - 1)) != 0) { error = "fft_size must be a power of 2"; return false; }
        fftSize_ = sz;
    }
    if (auto it = kv.find("fft_fps"); it != kv.end()) {
        if (!parseNum(it->second, v) || v < 1 || v > 60 || v != std::floor(v)) { error = "fft_fps must be 1..60"; return false; }
        fftFps_ = uint32_t(v);
    }

    const bool codingChanged = newCoding != pipeline_->coding();
    if (codingChanged) pipeline_->setCoding(newCoding);
    const bool controlChanged = newAllowControl != allowControl_;
    allowControl_ = newAllowControl;
    hideSerial_ = newHideSerial;

    held_.reset();
    apply(t, q);
    if (codingChanged && t == tuning_ && q == pipeline_->quality()) {
        for (auto& c : conns_) sendStateNow(*c);
    }
    if (controlChanged) broadcastControlChange();
    return true;
}

void Server::loadConfig()
{
    if (opt_.configPath.empty()) return;
    std::FILE* f = std::fopen(opt_.configPath.c_str(), "rb");
    if (!f) return;
    std::string text;
    char buf[4096];
    for (;;) {
        const size_t n = std::fread(buf, 1, sizeof buf, f);
        if (n) text.append(buf, n);
        if (n < sizeof buf) break;
    }
    std::fclose(f);
    std::map<std::string, std::string> kv;
    for (const auto& [k, v] : parseFields(text)) kv[k] = v;
    std::string err;
    if (std::string why; !applyDirectoryMap(kv, why)) logLine("warning", "could not apply the saved directory listing: %s", why.c_str());
    if (std::string why; !applyBudgetMap(kv, why)) logLine("warning", "could not apply the saved daily budget: %s", why.c_str());
    mcpEnabled_ = kv["mcp_enabled"] == "1";
    wsEnabled_ = kv["websocket_enabled"] == "1";
    wsTune_ = kv["websocket_tune"] == "1";
    for (size_t at = 0; at < kv["banned"].size();) {
        const std::string& list = kv["banned"];
        const size_t end = std::min(list.find(',', at), list.size());
        if (std::string why; !setBanned(list.substr(at, end - at), true, why)) logLine("warning", "could not apply a saved ban: %s", why.c_str());
        at = end + 1;
    }
    if (applySettingsMap(kv, err)) {
        logLine("info", "loaded saved settings from %s", opt_.configPath.c_str());
    } else {
        logLine("warning", "could not apply saved settings from %s: %s", opt_.configPath.c_str(), err.c_str());
    }
}

bool Server::saveConfig()
{
    if (opt_.configPath.empty()) return true;
    std::string banned;
    for (const auto& ip : banned_) banned += (banned.empty() ? "" : ",") + ip;
    const Fields f = {
        {"banned", banned},
        {"budget_samples", std::to_string(budget_.daily)},
        {"budget_free_rate", std::to_string(budget_.freeRate)},
        {"centre_hz", hzText(tuning_.centreHz)},
        {"rate", std::to_string(tuning_.rate)},
        {"att_db", numberText(tuning_.attDb)},
        {"agc", tuning_.agc ? "1" : "0"},
        {"lna", tuning_.lna ? "1" : "0"},
        {"quality", toString(pipeline_->quality())},
        {"coding", codingName(pipeline_->coding())},
        {"buffer_seconds", numberText(opt_.bufferSeconds)},
        {"fft_size", std::to_string(fftSize_)},
        {"fft_fps", std::to_string(fftFps_)},
        {"allow_control", allowControl_ ? "1" : "0"},
        {"hide_serial", hideSerial_ ? "1" : "0"},
        {"directory_enabled", listing_.enabled ? "1" : "0"},
        {"directory_antenna", listing_.antenna},
        {"directory_location", listing_.location},
        {"directory_description", listing_.description},
        {"directory_owner_name", listing_.ownerName},
        {"directory_owner_email", listing_.ownerEmail},
        {"directory_outside_max", std::to_string(listing_.outsideMax)},
        {"directory_outside_tune", listing_.outsideTune ? "1" : "0"},
        {"directory_outside_tunes_per_sec", numberText(listing_.outsideTunesPerSec)},
        {"mcp_enabled", mcpEnabled_ ? "1" : "0"},
        {"websocket_enabled", wsEnabled_ ? "1" : "0"},
        {"websocket_tune", wsTune_ ? "1" : "0"},
    };
    const std::string text = encodeFields(f);
    const std::string tmpPath = opt_.configPath + ".tmp";
    std::FILE* fp = std::fopen(tmpPath.c_str(), "wb");
    if (!fp) {
        logLine("warning", "cannot save settings to %s: %s", tmpPath.c_str(), std::strerror(errno));
        return false;
    }
    const bool ok = std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fflush(fp) == 0;
    std::fclose(fp);
    if (!ok || !platform::replaceFile(tmpPath, opt_.configPath)) {
        logLine("warning", "cannot commit saved settings to %s: %s", opt_.configPath.c_str(), std::strerror(errno));
        std::remove(tmpPath.c_str());
        return false;
    }
    logLine("info", "saved settings to %s", opt_.configPath.c_str());
    return true;
}

/// Takes the directory_* keys that are there; nothing is changed when one of them is wrong.
bool Server::applyDirectoryMap(const std::map<std::string, std::string>& kv, std::string& error)
{
    directory::Settings s = listing_;
    auto flag = [&](const char* key, bool& out) {
        const auto it = kv.find(key);
        if (it == kv.end()) return true;
        if (it->second == "1" || it->second == "true") out = true;
        else if (it->second == "0" || it->second == "false") out = false;
        else { error = std::string("invalid ") + key; return false; }
        return true;
    };
    auto text = [&](const char* key, std::string& out) { if (const auto it = kv.find(key); it != kv.end()) out = directory::cleanText(it->second); };
    if (!flag("directory_enabled", s.enabled) || !flag("directory_outside_tune", s.outsideTune)) return false;
    text("directory_antenna", s.antenna);
    text("directory_location", s.location);
    text("directory_description", s.description);
    text("directory_owner_name", s.ownerName);
    text("directory_owner_email", s.ownerEmail);
    if (!directory::validLocation(s.location)) { error = "the location must be latitude, longitude in degrees, or empty"; return false; }
    if (const auto it = kv.find("directory_outside_max"); it != kv.end()) {
        char* end = nullptr;
        const long n = std::strtol(it->second.c_str(), &end, 10);
        if (it->second.empty() || *end || n < 0 || n > 100) { error = "invalid directory_outside_max"; return false; }
        s.outsideMax = int(n);
    }
    if (const auto it = kv.find("directory_outside_tunes_per_sec"); it != kv.end()) {
        char* end = nullptr;
        const double n = std::strtod(it->second.c_str(), &end);
        if (it->second.empty() || *end || !(n == 0 || (n >= 0.1 && n <= 100))) { error = "retunes per second must be 0.1 to 100, or 0 for no limit"; return false; }
        s.outsideTunesPerSec = n;
    }
    if (s.enabled && info_.listedType.empty()) { error = "Airspy's directory has no entry for this kind of radio"; return false; }
    if (s == listing_) return true;
    listing_ = s;
    bool lost = false;
    for (auto& c : conns_) if (c->id == controller_ && !mayControl(*c)) lost = true;
    if (lost) controller_ = 0;
    chooseController();
    if (lost) broadcastControlChange();
    updateListing(true);
    return true;
}

void Server::updateListing(bool now)
{
    if (!announcer_) return;
    if (!listing_.enabled) { announcer_->set({}, false); return; }
    directory::Server v;
    v.operatingSystem = platform::systemName();
    v.deviceSerial = info_.listedSerial;
    v.deviceType = info_.listedType;
    v.resolution = info_.listedBits;
    v.maxClients = std::max(0, outsideLimit());
    v.clients = outsideCount();
    v.port = opt_.port;
    v.fullControl = allowControl_ && listing_.outsideTune;
    v.centreHz = uint32_t(std::clamp(tuning_.centreHz, 0.0, double(UINT32_MAX)));
    v.minHz = infoKnown_ ? uint32_t(std::max(0.0, info_.minHz)) : 500u;
    v.maxHz = infoKnown_ ? uint32_t(std::min(double(UINT32_MAX), info_.maxHz)) : 260000000u;
    v.rate = tuning_.rate;
    v.bandwidth = uint32_t(double(tuning_.rate) * 0.86);
    v.fftFps = int(fftFps_);
    announcer_->set(directory::request(listing_, v, opt_.directoryHost, opt_.directoryPort), now);
}

std::string Server::directoryJson() const
{
    const auto st = announcer_ ? announcer_->status() : directory::Announcer::Status{};
    auto str = [](const char* key, const std::string& v) { return "\"" + std::string(key) + "\":\"" + web::jsonEscape(v) + "\","; };
    return "{" + str("directory_antenna", listing_.antenna) + str("directory_location", listing_.location) +
           str("directory_description", listing_.description) + str("directory_owner_name", listing_.ownerName) +
           str("directory_owner_email", listing_.ownerEmail) + str("status", st.text) +
           "\"directory_enabled\":" + (listing_.enabled ? "true" : "false") +
           ",\"directory_outside_tune\":" + (listing_.outsideTune ? "true" : "false") +
           ",\"directory_outside_tunes_per_sec\":" + numberText(listing_.outsideTunesPerSec) +
           ",\"directory_outside_max\":" + std::to_string(listing_.outsideMax) + ",\"max_clients\":" + std::to_string(opt_.maxClients) +
           ",\"ok\":" + (st.ok ? "true" : "false") + ",\"time\":" + std::to_string(st.unixTime) + ",\"sent\":" + std::to_string(st.sent) + "}";
}

bool Server::applyBudgetMap(const std::map<std::string, std::string>& kv, std::string& error)
{
    auto whole = [&](const char* key, uint64_t most, uint64_t& out) {
        const auto it = kv.find(key);
        if (it == kv.end()) return true;
        const std::string& s = it->second;
        if (s.empty() || s.size() > 16 || s.find_first_not_of("0123456789") != std::string::npos || std::stoull(s) > most) {
            error = std::string("invalid ") + key;
            return false;
        }
        out = std::stoull(s);
        return true;
    };
    uint64_t daily = budget_.daily, freeRate = budget_.freeRate;
    if (!whole("budget_samples", 1'000'000'000'000'000, daily) || !whole("budget_free_rate", 100'000'000, freeRate)) return false;
    budget_.daily = daily;
    budget_.freeRate = uint32_t(freeRate);
    return true;
}

/// The budget, and what each address from outside the home network has used of it today.
std::string Server::usageJson() const
{
    std::string rows;
    for (const auto& [ip, u] : budget_.today()) {
        if (!u.outside) continue;
        rows += std::string(rows.empty() ? "" : ",") + "{\"ip\":\"" + web::jsonEscape(ip) + "\",\"name\":\"" + web::jsonEscape(u.name) +
                "\",\"samples\":" + std::to_string(u.samples) + ",\"counted\":" + std::to_string(u.counted) +
                ",\"last\":" + std::to_string(u.lastSeen) + "}";
    }
    return "{\"budget_samples\":" + std::to_string(budget_.daily) + ",\"budget_free_rate\":" + std::to_string(budget_.freeRate) +
           ",\"rate\":" + std::to_string(tuning_.rate) + ",\"today\":[" + rows + "]}";
}

/// A new day by the machine's own time zone starts every budget anew.
void Server::keepDay()
{
    const time_t now = std::time(nullptr);
    const tm parts = platform::localTime(now);
    char day[16];
    std::strftime(day, sizeof day, "%Y-%m-%d", &parts);
    if (!budget_.setDay(day)) return;
    for (const auto& c : conns_) if (!c->dead && c->isSdrClient()) budget_.seen(c->address(), c->name, !c->home, now);
}

/// All of a file, or "" if there is none.
std::string readWhole(const std::string& path)
{
    std::string text;
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        char buf[4096];
        for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
        std::fclose(f);
    }
    return text;
}

/// Replaces a file in one step, if `text` is not what it holds already.
void saveWhole(const std::string& path, std::string text, std::string& saved)
{
    if (text == saved) return;
    const std::string tmp = path + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) { logLine("warning", "cannot save %s: %s", tmp.c_str(), std::strerror(errno)); return; }
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    if ((std::fclose(f) != 0) || !ok || !platform::replaceFile(tmp, path)) { logLine("warning", "cannot save %s", path.c_str()); return; }
    saved = std::move(text);
}

void Server::loadUsage()
{
    if (!opt_.configPath.empty()) {
        usageSaved_ = readWhole(opt_.configPath + ".usage");
        budget_.load(usageSaved_);
    }
    keepDay();
}

void Server::saveUsage()
{
    if (!opt_.configPath.empty()) saveWhole(opt_.configPath + ".usage", budget_.save(), usageSaved_);
}

void Server::loadVisitors()
{
    if (opt_.configPath.empty()) return;
    visitorsSaved_ = readWhole(opt_.configPath + ".visitors");
    visitors_.load(visitorsSaved_);
    visitors_.prune(std::time(nullptr));
    listeningSaved_ = readWhole(opt_.configPath + ".listening");
    listening_.load(listeningSaved_);
}

void Server::saveListening()
{
    if (!opt_.configPath.empty()) saveWhole(opt_.configPath + ".listening", listening_.save(), listeningSaved_);
}

/// The day, counted from 1970, and the hour by the machine's own time zone.
std::pair<int64_t, int> localDayAndHour()
{
    const time_t now = std::time(nullptr);
    tm parts = platform::localTime(now);
    const int hour = parts.tm_hour;
    parts.tm_isdst = 0;
    return {int64_t(platform::fromUtc(parts)) / 86400, hour};
}

/// The hour in UTC in which such an hour of such a day began.
int utcHourOf(int64_t day, int hour)
{
    const time_t date = time_t(day * 86400);
    tm parts = platform::utcTime(date);
    parts.tm_hour = hour;
    parts.tm_isdst = -1;
    return platform::utcTime(mktime(&parts)).tm_hour;
}

/// Adds the seconds since the last time to what each client listens to. Only samples count, not the waterfall.
void Server::countListening(uint32_t seconds)
{
    const auto [day, hour] = localDayAndHour();
    listening_.prune(day);
    for (auto& c : conns_) {
        if (c->dead || !c->isSdrClient()) continue;
        if (!takesSamples(*c) || c->lastTxMbps <= 0 || c->overSince != 0 || !inBand(*c)) { c->dwell.stop(); continue; }
        const uint32_t khz = uint32_t(std::lround(std::clamp(tunedHz(*c), 0.0, double(UINT32_MAX)) / 1000)), rate = tuning_.rate >> stageOf(*c);
        if (const uint32_t n = c->dwell.tick(khz, rate, seconds)) listening_.add(day, {hour, khz, rate, !c->home}, n);
    }
}

/// What was listened to in the last `days` days: rows of hour, kHz, rate, 1 if from outside, seconds, hour in UTC.
std::string Server::listeningJson(int days)
{
    const int64_t today = localDayAndHour().first;
    std::string rows;
    for (const auto& r : listening_.sums(today, days, utcHourOf))
        rows += std::string(rows.empty() ? "[" : ",[") + std::to_string(r.what.hour) + "," + std::to_string(r.what.khz) + "," + std::to_string(r.what.rate) +
                (r.what.outside ? ",1," : ",0,") + std::to_string(r.seconds) + "," + std::to_string(r.utcHour) + "]";
    return "{\"days\":" + std::to_string(days) + ",\"recorded_days\":" + std::to_string(listening_.firstDay() < 0 ? 0 : today - listening_.firstDay() + 1) + ",\"rows\":[" + rows + "]}";
}

void Server::saveVisitors()
{
    if (!opt_.configPath.empty()) saveWhole(opt_.configPath + ".visitors", visitors_.save(), visitorsSaved_);
}

/// Opens the city database, and opens it again when another file has taken its place.
void Server::openLocations()
{
    if (opt_.locationsPath.empty()) return;
    struct stat st{};
    std::string stamp;
    if (stat(opt_.locationsPath.c_str(), &st) == 0)
        stamp = std::to_string(st.st_ino) + " " + std::to_string(st.st_size) + " " + std::to_string(st.st_mtime);
    if (stamp == locationsStamp_ || stamp.empty()) return;
    locationsStamp_ = stamp;
    places_.clear();
    if (locations_.open(opt_.locationsPath)) logLine("info", "locations of visitors from %s", opt_.locationsPath.c_str());
    else logLine("warning", "%s is not a city database: the map of visitors has no locations", opt_.locationsPath.c_str());
}

/// Looks up one visitor not looked up yet. One at a time, because each may wait for the disk while clients listen.
void Server::locateOne()
{
    if (!locations_.isOpen()) return;
    for (const auto& [ip, v] : visitors_.all()) {
        if (places_.count(ip)) continue;
        if (places_.size() >= 2 * Visitors::MaxAddresses) places_.clear();      // most of these are gone
        places_[ip] = locations_.find(ip);
        return;
    }
}

/// Who connected from outside the home network in the last 24 hours, and from where.
std::string Server::visitorsJson(int64_t since)
{
    const int64_t now = std::time(nullptr);
    visitors_.prune(now);
    auto text = [](const char* key, const std::string& v) { return ",\"" + std::string(key) + "\":\"" + web::jsonEscape(v) + "\""; };
    std::string rows;
    for (const auto& [ip, whole] : visitors_.all()) {
        const Visitors::Visitor v = Visitors::since(whole, since);
        if (v.hours.empty()) continue;
        rows += std::string(rows.empty() ? "" : ",") + "{\"ip\":\"" + web::jsonEscape(ip) + "\"" + text("name", v.name) + text("kind", toString(v.kind)) +
                ",\"count\":" + std::to_string(v.count()) + ",\"first\":" + std::to_string(v.first()) + ",\"last\":" + std::to_string(v.last()) +
                ",\"home\":" + (directory::isHomeAddress(ip, opt_.outside) ? "true" : "false");   // home addresses cannot be banned
        if (const auto at = places_.find(ip); at != places_.end() && at->second) {
            char where[64];
            std::snprintf(where, sizeof where, ",\"lat\":%.4f,\"lon\":%.4f", at->second->latitude, at->second->longitude);
            rows += where + text("city", at->second->city) + text("region", at->second->region) + text("country", at->second->country);
        }
        rows += "}";
    }
    return "{\"locations\":" + std::string(locations_.isOpen() ? "true" : "false") + ",\"since\":" + std::to_string(since) + ",\"visitors\":[" + rows + "]}";
}

/// Bans an address or removes the ban. Whoever is connected from a banned address is cut off.
bool Server::setBanned(const std::string& ip, bool banned, std::string& error)
{
    if (ip.empty() || canonicalAddress(ip) != ip) { error = "not an address (IPv4, or IPv6 written the short way)"; return false; }
    const auto at = std::find(banned_.begin(), banned_.end(), ip);
    if (!banned) {
        if (at != banned_.end()) banned_.erase(at);
        return true;
    }
    if (directory::isHomeAddress(ip, opt_.outside)) { error = "an address of the home network cannot be banned"; return false; }
    if (at != banned_.end()) return true;
    if (banned_.size() >= 1000) { error = "the ban list is full"; return false; }
    banned_.push_back(ip);
    for (auto& c : conns_) if (c->peer.rfind(ip + ":", 0) == 0) c->dead = true;
    return true;
}

std::string Server::bansJson() const
{
    std::string j;
    for (const auto& ip : banned_) j += (j.empty() ? "\"" : ",\"") + ip + "\"";
    return "{\"banned\":[" + j + "]}";
}

/// Whether this web request may go on; if not, it has been answered. From outside the home network nothing can be
/// changed without the token, and the listing's details are not shown.
bool Server::webAllowed(Conn& c, const web::HttpRequest& req, bool changes)
{
    if (changes && opt_.webReadOnly) {
        pushString(c, web::httpResponse(403, "Forbidden", "application/json", "{\"error\":\"read-only mode\"}"));
    } else if (!opt_.webToken.empty() && (changes || !c.home) && web::extractAuthToken(req) != opt_.webToken) {
        pushString(c, web::httpResponse(401, "Unauthorized", "application/json", "{\"error\":\"unauthorized\"}", "WWW-Authenticate: Bearer\r\n"));
    } else if (opt_.webToken.empty() && !c.home) {
        pushString(c, web::httpResponse(403, "Forbidden", "application/json", "{\"error\":\"only from the home network\"}"));
    } else {
        return true;
    }
    c.closeAfterFlush = true;
    return false;
}

std::string Server::mcpJson() const
{
    return std::string("{\"mcp_enabled\":") + (mcpEnabled_ ? "true" : "false") + ",\"running\":" + std::to_string(mcpJobs_.size()) +
           ",\"read_only\":" + (opt_.webReadOnly ? "true" : "false") + ",\"token\":" + (opt_.webToken.empty() ? "false" : "true") +
           ",\"web_port\":" + std::to_string(opt_.webPort > 0 ? opt_.webPort : opt_.port) + "}";
}

/// The MCP endpoint: one JSON-RPC message a POST, answered with one JSON reply (the Streamable HTTP transport, without
/// the optional event stream). Tools that listen to the radio run in a thread of their own, and the answer goes out when
/// they end; the rest is answered at once.
void Server::handleMcp(Conn& c, const web::HttpRequest& req)
{
    auto answer = [&](int code, const char* text, const std::string& body, const char* extra = nullptr) {
        pushString(c, web::httpResponse(code, text, "application/json", body, extra));
        c.closeAfterFlush = true;
    };
    if (!mcpEnabled_) { answer(404, "Not Found", "{\"error\":\"the MCP endpoint is off; it is switched on in the status page\"}"); return; }
    if (!webAllowed(c, req, false)) return;
    if (req.method != "POST") { answer(405, "Method Not Allowed", "{\"error\":\"POST one JSON-RPC message here\"}", "Allow: POST\r\n"); return; }
    mcp::Call call;
    std::string error;
    if (!mcp::parse(req.body, call, error)) { answer(400, "Bad Request", mcp::errorAnswer(nullptr, -32700, error)); return; }
    if (call.notification) { answer(202, "Accepted", ""); return; }
    if (mcp::isTool(call, "clients")) {
        answer(200, "OK", mcp::toolAnswer(call.id, mcp::clients(web::serializeStateJson(buildSnapshot(c.seesAddresses)), usageJson())));
        return;
    }
    if (mcp::isTool(call, "usage")) {
        const int days = mcp::usageDays(call);
        answer(200, "OK", mcp::toolAnswer(call.id, mcp::usage(visitorsJson(), listeningJson(days), days)));
        return;
    }
    if (!mcp::needsRadio(call)) { answer(200, "OK", mcp::answer(call)); return; }
    if (mcpJobs_.size() >= MaxMcpJobs) {
        answer(200, "OK", mcp::toolAnswer(call.id, {"busy: " + std::to_string(MaxMcpJobs) + " radio tools are running already; try again when one ends", {}, true}));
        return;
    }
    mcp::RadioAccess a;
    a.host = opt_.bind == "0.0.0.0" ? "127.0.0.1" : opt_.bind;
    a.port = uint16_t(opt_.port);
    const bool token = !opt_.webToken.empty() && web::extractAuthToken(req) == opt_.webToken;
    a.mayTune = !opt_.webReadOnly && (opt_.webToken.empty() ? c.home : token);
    a.filesDir = mcpFilesDir_;
    const auto host = req.headers.find("host");
    a.filesUrl = "http://" + (host != req.headers.end() && !host->second.empty() ? host->second : a.host + ":" + std::to_string(opt_.webPort > 0 ? opt_.webPort : opt_.port)) + "/mcp/files";
    a.needsToken = !opt_.webToken.empty() && !c.home;
    auto job = std::make_unique<McpJob>();
    job->conn = c.id;
    McpJob* j = job.get();
    const int wake = wakePipe_[1];
    job->thread = std::thread([j, call, a, wake] {
        j->answer = mcp::toolAnswer(call.id, mcp::runRadioTool(call, a));
        j->done.store(true);
        net::wake(wake);
    });
    mcpJobs_.push_back(std::move(job));
    c.mcpWaiting = true;
    logLine("info", "MCP from %s: %s", c.peer.c_str(), call.tool.c_str());
}

void Server::finishMcpJobs()
{
    for (auto it = mcpJobs_.begin(); it != mcpJobs_.end();) {
        McpJob& j = **it;
        if (!j.done.load()) { ++it; continue; }
        j.thread.join();
        for (auto& c : conns_) {
            if (c->id != j.conn || c->dead) continue;
            c->mcpWaiting = false;
            pushString(*c, web::httpResponse(200, "OK", "application/json", j.answer));
            c->closeAfterFlush = true;
            flush(*c);
            break;
        }
        it = mcpJobs_.erase(it);
    }
}

/// A recording made by capture_iq, sent piece by piece as the asker takes it.
void Server::serveRecording(Conn& c, const web::HttpRequest& req, const std::string& name)
{
    c.closeAfterFlush = true;
    if (!mcpEnabled_) { pushString(c, web::httpResponse(404, "Not Found", "text/plain", "the MCP endpoint is off")); return; }
    if (!webAllowed(c, req, false)) return;
    std::FILE* f = mcp::safeFileName(name) ? std::fopen((mcpFilesDir_ + "/" + name).c_str(), "rb") : nullptr;
    if (!f) { pushString(c, web::httpResponse(404, "Not Found", "text/plain", "no such recording (the server keeps the last few)")); return; }
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    const bool meta = name.size() > 11 && name.compare(name.size() - 11, 11, ".sigmf-meta") == 0;
    pushString(c, "HTTP/1.1 200 OK\r\nContent-Type: " + std::string(meta ? "application/json" : "application/octet-stream") +
                  "\r\nContent-Length: " + std::to_string(size < 0 ? 0 : size) + "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n");
    c.sendFile = f;
    c.sendFileLeft = uint64_t(size < 0 ? 0 : size);
}

bool Server::refillFile(Conn& c)
{
    if (!c.sendFile) return false;
    std::vector<uint8_t> piece(size_t(std::min<uint64_t>(c.sendFileLeft, 256u << 10)));
    const size_t got = piece.empty() ? 0 : std::fread(piece.data(), 1, piece.size(), c.sendFile);
    if (got == 0) { std::fclose(c.sendFile); c.sendFile = nullptr; c.sendFileLeft = 0; return false; }
    piece.resize(got);
    c.sendFileLeft -= got;
    push(c, std::move(piece));
    return true;
}

uint32_t Server::newEpoch()
{
    currentEpoch_++;
    epochs_[currentEpoch_] = {tuning_, stream_};
    while (epochs_.size() > 64) epochs_.erase(epochs_.begin());
    return currentEpoch_;
}

/// What a Hello or Set says about how this client's Iq blocks are packed.
void Server::handlePacking(Conn& c, const Fields& f)
{
    const ClientPack was = c.clientPack();
    // Only names that mean something are kept, each once, so a long list takes no memory.
    auto listed = [&](const char* key, std::vector<std::string>& list, auto idOf) {
        const std::string* v = find(f, key);
        if (!v) return;
        list.clear();
        for (auto& name : parseList(*v)) if (idOf(name) && !contains(list, name)) list.push_back(std::move(name));
    };
    listed("iq_coders", c.iqCoders, coderId);
    listed("iq_wraps", c.iqWraps, wrapId);
    listed("iq_lossy", c.iqLossy, lossyId);
    if (c.coder != CoderRice && !contains(c.iqCoders, coderName(c.coder))) c.coder = CoderRice;
    if (c.wrap != WrapNone && !contains(c.iqWraps, wrapName(c.wrap))) c.wrap = WrapNone;
    if (c.lossy != 0 && !contains(c.iqLossy, lossyName(c.lossy))) c.lossy = 0;

    auto choose = [&](const char* key, uint8_t& choice, auto idOf, uint8_t always, const std::vector<std::string>& offered, const std::vector<std::string>& list) {
        const std::string* v = find(f, key);
        if (!v) return;
        const auto names = parseList(*v);      // spaces around the name are ignored, as in the lists
        const std::string name = names.size() == 1 ? names.front() : std::string();
        const auto id = idOf(name);
        if (id && (*id == always || (contains(offered, name) && contains(list, name)))) choice = *id;
        else notice(c, "warning", std::string(key) + " " + plainText(v->substr(0, 64)) + " is not offered by this server or not listed by this client");
    };
    if (find(f, "iq_coder")) c.coderChosen = true;
    choose("iq_coder", c.coder, coderId, CoderRice, opt_.offerCoders, c.iqCoders);
    choose("iq_wrap", c.wrap, wrapId, WrapNone, opt_.offerWraps, c.iqWraps);
    choose("iq_rep", c.lossy, lossyId, uint8_t(0), opt_.offerLossy, c.iqLossy);
    if (const std::string* v = find(f, "iq_pns_db")) {
        char* end = nullptr;
        const double d = std::strtod(v->c_str(), &end);
        if (!v->empty() && end == v->c_str() + v->size() && std::isfinite(d) && d >= 1.0 && d <= 20.0)
            c.pnsThreshTenths = int16_t(std::lround(d * 10.0));
        else notice(c, "warning", "iq_pns_db " + plainText(v->substr(0, 64)) + " must be 1 to 20 dB");
    }
    if (const std::string* v = find(f, "iq_quality")) {
        if (*v == "default" || *v == "none" || v->empty()) c.iqQuality.reset();
        else if (auto parsed = parseQuality(*v)) c.iqQuality = *parsed;
        else notice(c, "warning", "iq_quality " + plainText(v->substr(0, 64)) + " is not understood: floor:N (-9 to 40), bits:N (4 to 24), or default");
    }
    // A client that lists the server's default coder and has not chosen one gets it; one that lists it no more goes back to rice.
    if (!c.coderChosen && contains(opt_.offerCoders, opt_.defaultCoder))
        c.coder = contains(c.iqCoders, opt_.defaultCoder) ? *coderId(opt_.defaultCoder) : CoderRice;
    if (!(c.clientPack() == was)) sendStateNow(c);
}

void Server::handleSet(Conn& c, const Fields& f)
{
    if (auto* v = find(f, "name")) { c.name = plainText(v->substr(0, 64)); budget_.seen(c.address(), c.name, !c.home, std::time(nullptr)); visit(c, Visitors::Kind::Client, c.name); logLine("info", "client %s is '%s'", c.peer.c_str(), c.name.c_str()); }

    handlePacking(c, f);      // before the question of control: it changes only what this client is sent

    Tuning t = wantedTuning(c);
    Quality q = wantedQuality(c);
    bool asked = false;
    for (const char* key : {"centre_hz", "rate", "att_db", "agc", "lna", "quality", "coding"}) if (find(f, key)) asked = true;
    if (asked && !canControl(c)) {
        notice(c, "warning", "another client controls the radio: the settings you sent were not applied");
    } else if (asked) {
        auto number = [](const std::string& s, double& out) {
            char* end = nullptr;
            out = std::strtod(s.c_str(), &end);
            return !s.empty() && end == s.c_str() + s.size() && std::isfinite(out);
        };
        double v = 0;
        if (auto* s = find(f, "centre_hz")) {
            const double lo = infoKnown_ ? info_.minHz : 0, hi = infoKnown_ ? info_.maxHz : 1e12;
            if (number(*s, v) && v >= lo && v <= hi && v > 0) t.centreHz = v;
            else notice(c, "warning", "centre_hz " + *s + " is outside what the radio tunes, " + hzText(lo) + " to " + hzText(hi) + " Hz");
        }
        if (auto* s = find(f, "rate")) {
            bool ok = number(*s, v) && v > 0 && v == std::floor(v) && v < 4e9;
            if (ok && infoKnown_) { ok = false; for (uint32_t r : info_.rates) if (double(r) == v) ok = true; }
            if (ok) t.rate = uint32_t(v);
            else {
                std::string rates;
                for (uint32_t r : info_.rates) rates += (rates.empty() ? "" : ", ") + std::to_string(r);
                notice(c, "warning", "rate " + *s + " is not one of the radio's: " + rates);
            }
        }
        if (auto* s = find(f, "att_db")) {
            if (number(*s, v) && v >= 0 && v <= 120) {
                float best = float(v);
                if (infoKnown_ && !info_.attSteps.empty()) {
                    best = info_.attSteps.front();
                    for (float a : info_.attSteps) if (std::abs(double(a) - v) < std::abs(double(best) - v)) best = a;
                }
                t.attDb = best;
            } else notice(c, "warning", "att_db " + *s + " is not an attenuation");
        }
        for (auto [key, flag] : {std::pair<const char*, bool*>{"agc", &t.agc}, {"lna", &t.lna}})
            if (auto* s = find(f, key)) {
                if (*s == "0" || *s == "1") *flag = *s == "1";
                else notice(c, "warning", std::string(key) + " is 0 or 1, not " + *s);
            }
        if (auto* s = find(f, "quality")) {
            if (auto parsed = parseQuality(*s)) q = *parsed;
            else notice(c, "warning", "quality " + *s + " is not understood: floor:N (N dB below the noise floor's sigma, -6 to 40) or bits:N (4 to 24)");
        }
        if (auto* s = find(f, "coding")) {
            const Coding was = pipeline_->coding();
            if (*s == "auto") pipeline_->setCoding(Coding::Auto);
            else if (*s == "samples") pipeline_->setCoding(Coding::Samples);
            else if (*s == "transform") pipeline_->setCoding(Coding::Transform);
            else notice(c, "warning", "coding is auto, samples or transform, not " + *s);
            if (pipeline_->coding() != was && t == tuning_ && q == pipeline_->quality()) for (auto& other : conns_) sendStateNow(*other);
        }
        askTuning(c, t, q);
    }
    if (auto* v = find(f, "streaming")) {
        const bool want = *v == "1";
        if (want != c.streaming) {
            c.streaming = want;
            logLine("info", "client %s (%s) %s", c.peer.c_str(), c.name.c_str(), want ? "is listening" : "stopped listening");
            recordEvent(c.peer, want ? "started OpenShannon stream" : "stopped OpenShannon stream");
        }
    }
}

/// Changes the radio as a client asks. One from outside may do so only so many times a second: what it asked for last
/// is kept, and applied when its time comes, so that dragging the tuning still ends where it was let go.
void Server::askTuning(const Conn& c, const Tuning& t, const Quality& q)
{
    held_.reset();
    const double now = monotonicSeconds();
    const bool limited = !c.home && listing_.outsideTunesPerSec > 0 && !(t == tuning_ && q == pipeline_->quality());
    if (limited && now < outsideTuneAt_) { held_ = Held{c.id, t, q}; return; }
    if (limited) outsideTuneAt_ = now + 1.0 / listing_.outsideTunesPerSec;
    apply(t, q);
}

void Server::applyHeld(double now)
{
    if (!held_ || now < outsideTuneAt_) return;
    const Held h = *held_;
    held_.reset();
    if (!allowControl_ || controller_ != h.id) return;                   // it has left, or lost control
    if (listing_.outsideTunesPerSec > 0) outsideTuneAt_ = now + 1.0 / listing_.outsideTunesPerSec;
    apply(h.tuning, h.quality);
}

void Server::apply(const Tuning& t, const Quality& q)
{
    const bool qualityChanged = !(q == pipeline_->quality());
    if (qualityChanged) { pipeline_->setQuality(q); logLine("info", "quality %s", toString(q).c_str()); }
    if (t == tuning_) {
        if (qualityChanged) for (auto& c : conns_) sendStateNow(*c);
        return;
    }
    const Tuning old = tuning_;
    tuning_ = t;
    for (auto& c : conns_) c->queue.setMaxSamples(maxQueueSamples());
    logLine("info", "radio set to %s Hz, %u S/s, attenuator %g dB, AGC %s, preamplifier %s", hzText(t.centreHz).c_str(), t.rate, double(t.attDb),
            t.agc ? "on" : "off", t.lna ? "on" : "off");
    recordEvent("radio", "tuned to " + hzText(t.centreHz) + " Hz, " + std::to_string(t.rate) + " S/s, att " + numberText(t.attDb) + " dB");
    if (running_ && t.rate != old.rate) {
        stopRadio();
        startRadio();                            // a new stream, and with it a new epoch
    } else {
        newEpoch();
        if (running_) {
            if (t.centreHz != old.centreHz) { dev_->setCentre(t.centreHz); lastWebPsd_ = 0; }
            if (t.agc != old.agc) dev_->setAgc(t.agc);
            if (t.attDb != old.attDb) dev_->setAtt(t.attDb);
            if (t.lna != old.lna) dev_->setLna(t.lna);
            blocker_->newEpoch(currentEpoch_, uint64_t(double(t.rate) * opt_.settleMs / 1000.0));
        }
    }
    // OSS clients being streamed to learn of the new epoch just before its first block; the others, now.
    for (auto& c : conns_) {
        if (c->proto == WireProtocol::Oss && c->ossHandshakeDone && !(c->streaming && running_)) {
            sendState(*c, currentEpoch_);
        }
    }
    broadcastSpyClientSync();
}

/// Settings the radio does not have give way to the nearest it has. They may have been made before it was known.
void Server::fitTuning()
{
    if (!infoKnown_) return;
    if (!info_.rates.empty() && std::find(info_.rates.begin(), info_.rates.end(), tuning_.rate) == info_.rates.end()) {
        const uint32_t was = tuning_.rate;
        tuning_.rate = info_.rates.front();
        for (uint32_t r : info_.rates) if (std::abs(double(r) - double(was)) < std::abs(double(tuning_.rate) - double(was))) tuning_.rate = r;
        logLine("warning", "the radio has no rate of %u S/s: using %u", was, tuning_.rate);
        for (auto& c : conns_) c->queue.setMaxSamples(maxQueueSamples());
    }
    if (info_.maxHz > info_.minHz && (tuning_.centreHz < info_.minHz || tuning_.centreHz > info_.maxHz)) {
        const double was = tuning_.centreHz;
        tuning_.centreHz = std::clamp(100e6, info_.minHz, info_.maxHz);
        logLine("info", "the radio does not tune to %s Hz: starting at %s", hzText(was).c_str(), hzText(tuning_.centreHz).c_str());
    }
}

bool Server::startRadio()
{
    std::string error;
    auto failed = [&](const std::string& why) {
        radioFailures_++;
        if (radioFailures_ >= 2 && why != lastRadioError_) {
            lastRadioError_ = why;
            logLine("error", "the radio could not be started: %s", why.c_str());
            for (auto& c : conns_) {
                if (c->proto == WireProtocol::Oss && c->ossHandshakeDone && c->streaming)
                    notice(*c, "error", "the radio could not be started: " + why + " (trying again every 2 s)");
            }
        }
        nextRadioTry_ = monotonicSeconds() + (radioFailures_ >= 2 ? 2.0 : 0.5);
        return false;
    };
    if (!dev_->open(error)) return failed(error);
    const bool firstInfo = !infoKnown_;
    info_ = dev_->info();
    infoKnown_ = true;
    if (firstInfo) {
        for (auto& c : conns_) {
            if (c->proto == WireProtocol::Oss && c->ossHandshakeDone) sendInfo(*c);
            else if (c->proto == WireProtocol::SpyServer && c->spy.helloReceived) sendSpyDeviceInfo(*c);
        }
    }
    fitTuning();
    stream_++;
    newEpoch();
    pipeline_->restart(info_.finestStep);
    blocker_ = std::make_unique<Blocker>(tuning_.rate, blockSamplesFor(tuning_.rate), currentEpoch_, [this](RawBlock&& b) { pipeline_->push(std::move(b)); });
    dev_->setCentre(tuning_.centreHz);
    dev_->setAgc(tuning_.agc);
    dev_->setAtt(tuning_.attDb);
    dev_->setLna(tuning_.lna);
    Blocker* blocker = blocker_.get();
    if (!dev_->start(tuning_.rate, [blocker](const cfloat* x, size_t n, uint64_t dropped) { blocker->add(x, n, dropped, realtimeNs()); }, error)) {
        dev_->close();
        blocker_.reset();
        return failed(error);
    }
    running_ = true;
    radioFailures_ = 0;
    lastRadioError_.clear();
    logLine("info", "radio started: %s, %s Hz, %u S/s", info_.name.c_str(), hzText(tuning_.centreHz).c_str(), tuning_.rate);
    return true;
}

void Server::updateWebPsd(bool force)
{
    if (!running_ || fftHistory_.size() < 1024) { webPsdDb_.clear(); return; }
    const double now = monotonicSeconds();
    if (!force && !webPsdDb_.empty() && (now - lastWebPsd_) < 5.0) return;
    lastWebPsd_ = now;
    size_t N = 1024;
    while ((N << 1) <= fftHistory_.size() && (N << 1) <= 32768u) N <<= 1;
    constexpr size_t Bins = 512;
    thread_local std::map<size_t, std::unique_ptr<Fft>> psdFfts;
    auto& fft = psdFfts[N];
    if (!fft) fft = std::make_unique<Fft>(N);
    const cfloat* src = fftHistory_.data() + (fftHistory_.size() - N);
    std::vector<std::complex<double>> buf(N);
    for (size_t i = 0; i < N; i++) {
        const double w = 0.5 * (1.0 - std::cos(2.0 * M_PI * double(i) / double(N - 1)));
        buf[i] = std::complex<double>(src[i].real(), src[i].imag()) * w;
    }
    fft->forward(buf.data());
    const double norm = 4.0 / double(N * N);
    webPsdDb_.resize(Bins);
    const size_t step = N / Bins;
    for (size_t b = 0; b < Bins; b++) {
        const size_t i0 = b * step;
        double peak = 1e-20;
        for (size_t k = 0; k < step; k++) {
            const size_t idx = (i0 + k + N / 2) % N;
            peak = std::max(peak, std::norm(buf[idx]) * norm);
        }
        webPsdDb_[b] = float(10.0 * std::log10(peak));
    }
}

void Server::stopRadio()
{
    if (!running_) return;
    dev_->stop();
    blocker_.reset();
    fftHistory_.clear();
    webPsdDb_.clear();
    lastWebPsd_ = 0;
    running_ = false;
}

void Server::manageRadio()
{
    pipeline_->setNeedOssEncode(anyOssStreaming());
    std::vector<ClientPack> packings;
    for (const auto& c : conns_) {
        const ClientPack key = c->clientPack();
        if (c->proto == WireProtocol::Oss && c->streaming && !c->dead && !key.isDefault()
            && std::find(packings.begin(), packings.end(), key) == packings.end()) packings.push_back(key);
    }
    pipeline_->setPackings(std::move(packings));
    const bool wanted = anyStreaming();
    if (running_ && !dev_->alive()) {
        stopRadio();
        dev_->close();
        logLine("warning", "the radio stopped by itself (was it unplugged?): trying to open it again");
        recordEvent("radio", "stopped by itself");
        nextRadioTry_ = monotonicSeconds() + 0.5;
    }
    if (wanted && !running_ && monotonicSeconds() >= nextRadioTry_) startRadio();
    if (!wanted && running_) {
        stopRadio();
        dev_->close();
        logLine("info", "radio released: nobody is listening");
        recordEvent("radio", "released (no active listeners)");
    }
    if (!wanted) { lastRadioError_.clear(); nextRadioTry_ = 0; radioFailures_ = 0; }
}

void Server::distribute(const Encoded& e)
{
    radioLost_ += e.lostBefore;
    rfClipped_ += e.clipped;
    if (e.encodeMs > 0) encodeMs_ = e.encodeMs;
    if (e.bytes) {
        codedBytesWindow_ += e.bytes->size();
        samplesWindow_ += e.count;
    }
    if (e.samples && !e.samples->empty()) {
        constexpr size_t MaxFftHistory = 65536;
        const auto& s = *e.samples;
        if (s.size() >= MaxFftHistory) {
            fftHistory_.assign(s.end() - long(MaxFftHistory), s.end());
        } else {
            if (fftHistory_.size() + s.size() > MaxFftHistory) {
                const size_t drop = fftHistory_.size() + s.size() - MaxFftHistory;
                fftHistory_.erase(fftHistory_.begin(), fftHistory_.begin() + long(drop));
            }
            fftHistory_.insert(fftHistory_.end(), s.begin(), s.end());
        }
    }
    const double now = monotonicSeconds();
    for (auto& c : conns_) {
        if (!c->streaming || c->dead) continue;
        if (c->proto == WireProtocol::Oss && c->ossHandshakeDone && e.bytes) {
            if (!c->home && budget_.spent(c->address()) && budget_.wide(tuning_.rate)) {
                notice(*c, "error", "the daily budget of full-band samples for your address is used up");
                c->streaming = false;
                c->closeAfterFlush = true;
                recordEvent(c->peer, "daily budget used up");
                flush(*c);
                continue;
            }
            budget_.add(c->address(), e.count, !c->home && budget_.wide(tuning_.rate), std::time(nullptr));
            if (!c->haveEpoch || c->epochSent != e.epoch) sendState(*c, e.epoch);
            Item it;
            const auto packed = e.packed.find(c->clientPack());      // not there: chosen since the block was coded
            it.bytes = packed != e.packed.end() ? packed->second : e.bytes; it.iq = true; it.index = e.index; it.count = e.count; it.epoch = e.epoch;
            c->queue.push(std::move(it));
            flush(*c);
        } else if (c->proto == WireProtocol::SpyServer && c->spy.helloReceived && e.samples) {
            const size_t maxBytes = maxSpyQueueBytes(*c);
            const uint32_t iqRate = tuning_.rate >> std::min<uint32_t>(c->spy.iqDecimation, 9u);
            if (!c->spy.wantsIq()) c->overSince = 0;
            if (c->spy.wantsIq() && !overBudget(*c, iqRate, now)) {
                if (c->queue.waitingBytes() < maxBytes) {
                    auto frame = spy::encodeIqFrame(c->spy, e.samples->data(), e.samples->size(), tuning_.centreHz, tuning_.rate);
                    if (!frame.empty()) {
                        const size_t each = c->spy.iqFormat == spy::FormatUint8 ? 2 : c->spy.iqFormat == spy::FormatInt24 ? 6 : c->spy.iqFormat == spy::FormatFloat32 ? 8 : 4;
                        budget_.add(c->address(), (frame.size() - 20) / each, !c->home && budget_.wide(iqRate), std::time(nullptr));
                        push(*c, std::move(frame));
                    }
                } else {
                    const uint32_t dec = std::min<uint32_t>(c->spy.iqDecimation, 8u);
                    c->spyDroppedSamples += e.samples->size() >> dec;
                }
            }
            const double fftInterval = 1.0 / double(std::max<uint32_t>(1u, fftFps_));
            if (c->spy.wantsFft() && now - c->spy.lastFftTime >= fftInterval) {
                if (c->queue.waitingBytes() < maxBytes && fftHistory_.size() >= 256) {
                    auto fft = spy::encodeFftFrame(c->spy, fftHistory_.data(), fftHistory_.size(), fftSize_);
                    if (!fft.empty()) {
                        push(*c, std::move(fft));
                        c->spy.lastFftTime = now;
                    }
                }
            }
            flush(*c);
        }
    }
}

/// Whether a SpyServer client may not have the stream it asks for, because its daily budget is used up. It gets a
/// moment to ask for a narrower one, and is then cut off: its program learns what is still on offer when it connects.
bool Server::overBudget(Conn& c, uint32_t rate, double now)
{
    if (c.home || !budget_.wide(rate) || !budget_.spent(c.address())) { c.overSince = 0; return false; }
    if (c.overSince == 0) {
        c.overSince = now;
    } else if (now - c.overSince > 3 && !c.dead) {
        logLine("info", "client %s: daily budget used up", c.peer.c_str());
        recordEvent(c.peer, "daily budget used up");
        c.dead = true;
    }
    return true;
}

void Server::dropDead()
{
    bool changed = false;
    for (auto it = conns_.begin(); it != conns_.end();) {
        if (!(*it)->dead) { ++it; continue; }
        if ((*it)->isSdrClient()) {
            logLine("info", "client %s (%s) disconnected", (*it)->peer.c_str(), (*it)->name.c_str());
            recordEvent((*it)->peer, "disconnected (" + (*it)->name + ")");
        }
        net::close((*it)->fd);
        if (controller_ == (*it)->id) controller_ = 0;
        if (granted_ == (*it)->id) granted_ = 0;
        it = conns_.erase(it);
        changed = true;
    }
    if (changed) chooseController();
}

/// Listeners from outside: all of them, or those from one address.
int Server::outsideCount(const std::string& address) const
{
    int n = 0;
    for (auto& c : conns_) if (!c->dead && c->isSdrClient() && !c->home && (address.empty() || c->address() == address)) n++;
    return n;
}

/// With nobody in control: the client connected longest of those that may have it.
void Server::chooseController()
{
    if (controller_ == 0) {
        for (auto& c : conns_) {
            if (mayControl(*c)) {
                controller_ = c->id;
                logLine("info", "client %s now controls the radio", c->peer.c_str());
                if (c->proto == WireProtocol::Oss && c->ossHandshakeDone) sendStateNow(*c);
                else if (c->proto == WireProtocol::SpyServer && c->spy.helloReceived) sendSpyClientSync(*c);
                break;
            }
        }
    }
}

int Server::run()
{
    if (opt_.device.rfind("sim", 0) == 0) dev_ = makeSimDevice(opt_.device);
    else if (opt_.device == "airspy") dev_ = makeAirspyDevice(std::strtoull(opt_.serial.c_str(), nullptr, 16));
    else if (opt_.device == "rtlsdr") dev_ = makeRtlSdrDevice(opt_.serial);
    else if (opt_.device == "rsp") dev_ = makeRspDevice(opt_.serial);
    else if (opt_.device == "pluto") dev_ = makePlutoDevice(opt_.serial);
    else if (opt_.device == "airspyhf") dev_ = makeAirspyHfDevice(std::strtoull(opt_.serial.c_str(), nullptr, 16));
    else { logLine("error", "--device is airspyhf, airspy, rtlsdr, rsp, pluto or sim, not %s", opt_.device.c_str()); return 2; }
    if (!dev_) { logLine("error", "this program was built without libairspyhf: '--device airspyhf' is not available"); return 2; }
    info_ = dev_->info();                       // what is known of its kind before one is opened
    if (!net::begin() || !net::wakePipe(wakePipe_)) { logLine("error", "cannot create wake pipe: %s", std::strerror(errno)); return 1; }
    pipeline_ = std::make_unique<Pipeline>(wakePipe_[1], opt_.quality);
    {
        std::string error;
        if (dev_->open(error)) { info_ = dev_->info(); infoKnown_ = true; dev_->close(); logLine("info", "radio: %s, serial %s, firmware %s", info_.name.c_str(), info_.serial.c_str(), info_.firmware.c_str()); }
        else logLine("warning", "the radio cannot be opened now (%s): it will be tried again when a client listens", error.c_str());
    }
    fitTuning();
    loadConfig();
    loadUsage();
    loadVisitors();
    openLocations();
    newEpoch();
    if (!listenOn()) return 1;
    {
        std::error_code ec;
        const std::filesystem::path base = opt_.configPath.empty() ? std::filesystem::temp_directory_path(ec) / ("openspyserver-" + std::to_string(opt_.port))
                                                                   : std::filesystem::path(opt_.configPath).parent_path();
        mcpFilesDir_ = (base / "mcp-recordings").string();
    }
    announcer_ = std::make_unique<directory::Announcer>(opt_.directoryHost, opt_.directoryPort, opt_.directorySeconds,
        [](bool ok, const std::string& text) { logLine(ok ? "info" : "warning", "directory listing: %s", text.c_str()); });
    updateListing(true);

    double lastStatus = monotonicSeconds();
    listeningCountedAt_ = lastListeningSave_ = lastStatus;
    double lastSse = lastStatus;
    std::vector<pollfd> fds;
    while (!quitRequested) {
        fds.clear();
        const short accepting = monotonicSeconds() >= acceptAgainAt_ ? short(POLLIN) : short(0);      // not while it has no files left
        fds.push_back(net::watch(listenFd_, accepting));
        fds.push_back(net::watch(wakePipe_[0], POLLIN));
        const bool haveWeb = webListenFd_ >= 0;
        if (haveWeb) fds.push_back(net::watch(webListenFd_, accepting));
        const size_t connBase = fds.size();
        for (auto& c : conns_) fds.push_back(net::watch(c->fd, short(POLLIN | (c->queue.empty() ? 0 : POLLOUT))));
        const int ready = net::poll(fds.data(), fds.size(), 100);
        if (ready < 0 && errno != EINTR) { logLine("error", "poll: %s", net::errorText(errno).c_str()); break; }
        if (ready > 0) {
            const size_t had = conns_.size();
            for (size_t i = 0; i < had; i++) {
                const short got = fds[connBase + i].revents;
                if (got & (POLLERR | POLLHUP | POLLNVAL)) { if (!(got & POLLIN)) conns_[i]->dead = true; }
                if (got & POLLIN) readFrom(*conns_[i]);
                if (got & POLLOUT) flush(*conns_[i]);
            }
            if (fds[1].revents & POLLIN) {
                net::drain(wakePipe_[0]);
                for (const Encoded& e : pipeline_->take()) distribute(e);
            }
            if (fds[0].revents & POLLIN) acceptClient(listenFd_, false);
            if (haveWeb && (fds[2].revents & POLLIN)) acceptClient(webListenFd_, true);
        }
        const double now = monotonicSeconds();
        finishMcpJobs();
        closeIdle(now);
        applyHeld(now);
        dropDead();
        manageRadio();
        locateOne();
        if (now - lastStatus >= 1.0) {
            const double seconds = now - lastStatus;
            bitsPerSample_ = samplesWindow_ ? 8.0 * double(codedBytesWindow_) / double(samplesWindow_) : 0;
            streamBps_ = 8.0 * double(codedBytesWindow_) / seconds;
            codedBytesWindow_ = samplesWindow_ = 0;
            lastStatus = now;
            double totalMbps = 0;
            for (auto& c : conns_) {
                if (c->isSdrClient()) {
                    sendStatus(*c, seconds);
                    totalMbps += c->lastTxMbps;
                }
            }
            totalTxMbps_ = totalMbps;
            keepDay();
            visitors_.prune(std::time(nullptr));
            if (const uint32_t whole = uint32_t(std::min(60.0, now - listeningCountedAt_))) { countListening(whole); listeningCountedAt_ = whole == 60 ? now : listeningCountedAt_ + whole; }
            if (now - lastListeningSave_ >= 300) { lastListeningSave_ = now; saveListening(); }
            if (now - lastUsageSave_ >= 60) { lastUsageSave_ = now; saveUsage(); saveVisitors(); openLocations(); }
            updateListing(false);
        }
        if (now - lastSse >= 0.5) {
            lastSse = now;
            bool anySse = false;
            for (auto& c : conns_) if (!c->dead && c->isSse) { anySse = true; break; }
            if (anySse) {
                updateWebPsd();
                const std::string ev = web::sseEvent(web::serializeStateJson(buildSnapshot()));
                std::string without;                 // the same for those who may not see addresses
                for (auto& c : conns_) if (!c->dead && c->isSse && !c->seesAddresses) { without = web::sseEvent(web::serializeStateJson(buildSnapshot(false))); break; }
                for (auto& c : conns_) {
                    if (!c->dead && c->isSse && c->queue.waitingBytes() < (1u << 20)) pushString(*c, c->seesAddresses ? ev : without);
                }
            }
        }
        for (auto& c : conns_) if (!c->queue.empty()) flush(*c);
        dropDead();
    }
    logLine("info", "stopping");
    saveUsage();
    saveVisitors();
    saveListening();
    announcer_.reset();
    stopRadio();
    dev_->close();
    for (auto& c : conns_) net::close(c->fd);
    conns_.clear();
    net::close(listenFd_);
    listenFd_ = -1;
    for (auto& j : mcpJobs_) j->thread.join();       // their connections are closed: they end at once
    mcpJobs_.clear();
    pipeline_.reset();
    if (webListenFd_ >= 0) net::close(webListenFd_);
    net::closeWakePipe(wakePipe_);
    return 0;
}

void usage()
{
    std::printf(
        "OpenSpyServer %s: streams the full IQ band of an Airspy HF+, Airspy R2 or Mini, RTL-SDR, SDRplay RSP or ADALM-PLUTO to network clients, compressed,\n"
        "with SpyServer compatibility and a real-time web dashboard on the same port.\n\n"
        "  --port N             TCP port (default %d; 0 picks a free one and prints 'listening on N')\n"
        "  --bind ADDRESS       IPv4 address to listen on (default 0.0.0.0 = all interfaces)\n"
        "  --device NAME        airspyhf (default), airspy (R2 or Mini), rtlsdr, rsp, pluto, or sim for a simulated radio\n"
        "  --serial TEXT        which radio of that kind to use if there are several (default: the first one found)\n"
        "  --rate N             sample rate until a client picks one (default 768000; airspy 2500000, rtlsdr 2048000, rsp and pluto 2000000)\n"
        "  --centre HZ          centre frequency until a client picks one (default 7200000, or 100000000 if the radio has no HF)\n"
        "  --quality Q          floor:N (round N dB below the noise floor; default floor:6) or bits:N (fixed N-bit samples)\n"
        "  --buffer-seconds S   how much to queue for a slow client before dropping samples (default 5)\n"
        "  --max-clients N      default 4; the first SDR client to connect controls the radio\n"
        "  --settle-ms N        samples to discard after a retune while the radio settles (default 100)\n"
        "  --web-port N         separate TCP port for Web UI (0 disables HTTP; omit to share --port)\n"
        "  --web-bind ADDRESS   IPv4 address for --web-port (default 0.0.0.0)\n"
        "  --web-token TOKEN    require Bearer / X-Auth-Token for POST /api/settings\n"
        "  --web-readonly       disable live settings mutations via the web UI\n"
        "  --web-host NAME      a further name the web page is reached by, such as radio.example.org (may be repeated)\n"
        "  --trusted-proxy ADDRESS  a proxy (such as Caddy or Nginx for wss://) whose X-Forwarded-For names the browser\n"
        "                       client behind it (may be repeated)\n"
        "  --ws-allow-origin ORIGIN  only pages of this site (such as https://example.org) may connect at /ws (may be\n"
        "                       repeated; default: any)\n"
        "  --idle-seconds S     close clients from outside that listen to nothing for so long (default 120; 0 = never)\n"
        "  --iq-coders LIST     the integer coders a client may choose for its blocks (default rice,arith; rice is\n"
        "                       always among them)\n"
        "  --iq-default-coder NAME  the coder a client gets when it lists that coder but chooses none itself\n"
        "                       (default rice; a client that does not list it always gets rice)\n"
        "  --iq-wraps LIST      the wrappers a client may choose, of %s (default %s; none is\n"
        "                       always among them). xz is off by default: it takes several milliseconds per block\n"
        "                       on a desktop and can exceed the block's own duration\n"
        "  --zstd-level N       how hard zstd compresses (default 3)\n"
        "  --xz-preset N        how hard xz compresses, 0 to 6 (default 1); a value above 6 is treated as 6\n"
        "  --log PATH           where the log is kept as well (default: the system's place for logs; none = no file)\n"
        "  --config PATH        load/save Web UI settings across restarts\n"
        "  --station TEXT  --antenna TEXT  --latitude DEG  --longitude DEG    station details passed on to clients\n"
        "  --locations PATH     a city database (MaxMind DB format), for the map of who connected; see deploy/get-locations.sh\n"
        "  --outside ADDRESS    an address in the home network that passes strangers on, such as a relay (may be repeated;\n"
        "                       the router is known)\n"
        "  --directory HOST:PORT  --directory-seconds S    where and how often the listing is sent, when it is on\n"
        "                       (default directory.api.airspy.com:8080, 15); it is turned on in the web page\n"
        "  --version  --help\n",
        Version, DefaultPort, joined(builtWraps()).c_str(), joined(defaultWraps()).c_str());
}

} // namespace

int main(int argc, char** argv)
{
    Options o;
    bool rateGiven = false, logGiven = false;
    std::string logPath;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--version") { std::printf("OpenSpyServer %s (protocol %d..%d)\n", Version, ProtocolVersionMin, ProtocolVersionMax); return 0; }
        else if (a == "--port") o.port = std::atoi(value().c_str());
        else if (a == "--bind") o.bind = value();
        else if (a == "--device") o.device = value();
        else if (a == "--serial") o.serial = value();
        else if (a == "--rate") { o.rate = uint32_t(std::strtoul(value().c_str(), nullptr, 10)); rateGiven = true; }
        else if (a == "--centre") o.centreHz = std::atof(value().c_str());
        else if (a == "--buffer-seconds") o.bufferSeconds = std::atof(value().c_str());
        else if (a == "--max-clients") o.maxClients = std::atoi(value().c_str());
        else if (a == "--settle-ms") o.settleMs = std::atoi(value().c_str());
        else if (a == "--web-port") o.webPort = std::atoi(value().c_str());
        else if (a == "--web-bind") o.webBind = value();
        else if (a == "--web-token") o.webToken = value();
        else if (a == "--web-readonly") o.webReadOnly = true;
        else if (a == "--web-host") o.webHosts.push_back(value());
        else if (a == "--trusted-proxy") o.trustedProxies.push_back(value());
        else if (a == "--ws-allow-origin") o.wsOrigins.push_back(value());
        else if (a == "--idle-seconds") o.idleSeconds = std::atof(value().c_str());
        else if (a == "--config") o.configPath = value();
        else if (a == "--iq-coders" || a == "--iq-wraps") {
            const bool coders = a == "--iq-coders";
            const std::vector<std::string> built = coders ? Options().offerCoders : builtWraps();
            std::vector<std::string>& offer = coders ? o.offerCoders : o.offerWraps;
            offer = {built.front()};      // rice, or none: a client may always have it
            for (const auto& name : parseList(value())) {
                if (!contains(built, name)) {
                    std::fprintf(stderr, "%s: %s is not one this server has (%s)\n", a.c_str(), name.c_str(), joined(built).c_str());
                    return 2;
                }
                if (!contains(offer, name)) offer.push_back(name);
            }
        }
        else if (a == "--iq-default-coder") {
            o.defaultCoder = value();
            if (!coderId(o.defaultCoder)) { std::fprintf(stderr, "--iq-default-coder: %s is not one this server has (%s)\n", o.defaultCoder.c_str(), joined(Options().offerCoders).c_str()); return 2; }
        }
        else if (a == "--zstd-level") o.zstdLevel = std::atoi(value().c_str());
        else if (a == "--xz-preset") o.xzPreset = std::atoi(value().c_str());
        else if (a == "--log") { logPath = value(); logGiven = true; }
        else if (a == "--locations") o.locationsPath = value();
        else if (a == "--outside") o.outside.push_back(value());
        else if (a == "--directory-seconds") o.directorySeconds = std::atof(value().c_str());
        else if (a == "--directory") {
            const std::string v = value();
            const size_t colon = v.rfind(':');
            o.directoryHost = v.substr(0, colon);
            if (colon != std::string::npos) o.directoryPort = std::atoi(v.c_str() + colon + 1);
        }
        else if (a == "--station") o.station = value();
        else if (a == "--antenna") o.antenna = value();
        else if (a == "--latitude") o.latitude = value();
        else if (a == "--longitude") o.longitude = value();
        else if (a == "--quality") {
            const std::string v = value();
            const auto q = parseQuality(v);
            if (!q) { std::fprintf(stderr, "--quality %s is not understood (floor:N or bits:N)\n", v.c_str()); return 2; }
            o.quality = *q;
        } else { std::fprintf(stderr, "unknown option %s (see --help)\n", a.c_str()); return 2; }
    }
    if (!rateGiven && o.device == "airspy") o.rate = 2500000;          // a Mini has 3000000 instead, which it is moved to
    if (!rateGiven && o.device == "rtlsdr") o.rate = 2048000;
    if (!rateGiven && (o.device == "rsp" || o.device == "pluto")) o.rate = 2000000;
    if (o.port < 0 || o.port > 65535 || o.maxClients < 1 || o.bufferSeconds <= 0 || o.settleMs < 0 || o.rate == 0 ||
        o.directoryHost.empty() || o.directoryPort < 1 || o.directoryPort > 65535 || !(o.directorySeconds >= 0.1) || !(o.idleSeconds >= 0)) {
        std::fprintf(stderr, "an option has a value that cannot be (see --help)\n");
        return 2;
    }
#ifdef _WIN32
    for (const int s : {SIGINT, SIGTERM, SIGBREAK}) std::signal(s, onSignal);
#else
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
#endif
    if (!logGiven) logPath = defaultLogPath(o.port);
    if (logPath != "none" && !logPath.empty()) {
        std::string error;
        if (logFile.open(logPath, error)) logLine("info", "OpenSpyServer %s starts; this log is also kept in %s", Version, logPath.c_str());
        else logLine("warning", "the log cannot be kept in %s: %s", logPath.c_str(), error.c_str());
    }
    setPackingLevels(o.zstdLevel, o.xzPreset);
    return Server(o).run();
}
