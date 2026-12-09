// OpenSpyServer: streams the full IQ band of an Airspy HF+ to network clients, compressed.
//
// Three threads. The radio's own thread hands samples to the Blocker, which cuts them into blocks. The coding thread
// (Pipeline) estimates the noise floor, chooses the step and codes each block once, for all clients. The network
// thread (Server::run) owns the sockets, the clients' queues and the radio's settings.
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include <oss/protocol.h>
#include "blocker.h"
#include "clientqueue.h"
#include "device.h"
#include "floor.h"
#include "health.h"
#include "quality.h"

namespace {

using namespace oss;

constexpr const char* Version = "0.1.0";
constexpr size_t MaxSetBytes = 65536;          // no Set message is anywhere near this
constexpr size_t MaxRawBlocksWaiting = 100;    // about a second, waiting to be coded

volatile std::sig_atomic_t quitRequested = 0;
void onSignal(int) { quitRequested = 1; }

void logLine(const char* level, const char* format, ...) __attribute__((format(printf, 2, 3)));
void logLine(const char* level, const char* format, ...)
{
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    tm parts{};
    gmtime_r(&now.tv_sec, &parts);
    std::fprintf(stderr, "%02d:%02d:%02d.%03ld %-7s %s\n", parts.tm_hour, parts.tm_min, parts.tm_sec, now.tv_nsec / 1000000, level, text);
    std::fflush(stderr);
}

int64_t realtimeNs()
{
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    return int64_t(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
}

double monotonicSeconds()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return double(t.tv_sec) + double(t.tv_nsec) * 1e-9;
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

const char* codingName(Coding c) { return c == Coding::Samples ? "samples" : c == Coding::Transform ? "transform" : "auto"; }

struct Options {
    std::string bind = "0.0.0.0";
    int port = DefaultPort;
    std::string device = "airspyhf";
    uint64_t serial = 0;
    double bufferSeconds = 5;
    int maxClients = 4;
    int settleMs = 100;
    Quality quality;
    double centreHz = 7'200'000;
    uint32_t rate = 768000;
    std::string station, antenna, latitude, longitude;
};

/// How the radio is set. Every change of it starts a new epoch.
struct Tuning {
    double centreHz = 7'200'000;
    uint32_t rate = 768000;
    float attDb = 0;
    bool agc = true, lna = false;
    bool operator==(const Tuning&) const = default;
};

struct Encoded {
    Bytes bytes;
    uint64_t index = 0;
    uint32_t count = 0, epoch = 0, lostBefore = 0;
};

// ------------------------------------------------------------------------------------------------ the coding thread
class Pipeline {
public:
    Pipeline(int eventFd, Quality quality) : quality_(quality), eventFd_(eventFd), thread_([this] { run(); }) {}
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
    void restart() { std::lock_guard l(mu_); raw_.clear(); skipped_ = 0; reset_ = true; }
    void setQuality(Quality q) { std::lock_guard l(mu_); quality_ = q; }
    void setCoding(Coding c) { std::lock_guard l(mu_); coding_ = c; }
    Coding coding() { std::lock_guard l(mu_); return coding_; }
    Quality quality() { std::lock_guard l(mu_); return quality_; }
    std::vector<Encoded> take() { std::lock_guard l(outMu_); return std::exchange(out_, {}); }

private:
    void run()
    {
        FloorEstimator floor;
        StepChooser chooser;
        for (;;) {
            RawBlock b;
            Coding coding;
            {
                std::unique_lock l(mu_);
                cv_.wait(l, [this] { return stop_ || !raw_.empty(); });
                if (stop_) return;
                b = std::move(raw_.front());
                raw_.pop_front();
                if (std::exchange(reset_, false)) { floor.reset(); chooser = StepChooser(quality_); }
                chooser.setQuality(quality_);
                // a fixed number of bits promises the samples themselves to that many bits: never the transform
                coding = quality_.kind == Quality::Bits ? Coding::Samples : coding_;
            }
            floor.add(b.samples.data(), b.samples.size());
            IqHeader h;
            h.sampleIndex = b.index; h.timeNs = b.timeNs; h.epoch = b.epoch;
            h.count = uint32_t(b.samples.size());
            h.step = chooser.next(floor.floorPower());
            h.floorDb = floor.floorPower() > 0 ? float(10 * std::log10(floor.floorPower())) : -200.0f;
            h.lostBefore = b.lostBefore; h.flags = b.flags;
            for (const cfloat& v : b.samples) if (std::abs(v.real()) >= 0.999f || std::abs(v.imag()) >= 0.999f) h.clipped++;
            Encoded e;
            e.bytes = std::make_shared<const std::vector<uint8_t>>(encodeIq(h, b.samples.data(), coding));
            e.index = h.sampleIndex; e.count = h.count; e.epoch = h.epoch; e.lostBefore = h.lostBefore;
            { std::lock_guard l(outMu_); out_.push_back(std::move(e)); }
            const uint64_t one = 1;
            if (write(eventFd_, &one, sizeof one) < 0) {}       // wakes the network thread; a full counter wakes it too
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<RawBlock> raw_;
    uint64_t skipped_ = 0;
    bool stop_ = false, reset_ = false;
    Quality quality_;
    Coding coding_ = Coding::Auto;
    std::mutex outMu_;
    std::vector<Encoded> out_;
    int eventFd_;
    std::thread thread_;       // last: it uses everything above
};

// ----------------------------------------------------------------------------------------------- the network thread
struct Conn {
    int fd = -1;
    uint64_t id = 0;
    std::string peer, name = "client";
    std::vector<uint8_t> in;
    ClientQueue queue{0};
    bool streaming = false, dead = false;
    bool haveEpoch = false;
    uint32_t epochSent = 0;          // the epoch of the last State it was sent
    uint64_t sentBytes = 0, sentBytesAtStatus = 0;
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
    void acceptClient();
    void readFrom(Conn& c);
    void flush(Conn& c);
    void push(Conn& c, std::vector<uint8_t> message) { Item it; it.bytes = std::make_shared<const std::vector<uint8_t>>(std::move(message)); c.queue.push(std::move(it)); }
    void notice(Conn& c, const char* level, const std::string& text) { push(c, textMessage(Msg::Notice, {{"level", level}, {"text", text}})); }
    void sendInfo(Conn& c);
    void sendState(Conn& c, uint32_t epoch);
    void sendStateNow(Conn& c);
    void sendStatus(Conn& c, double seconds);
    void handleSet(Conn& c, const Fields& f);
    void apply(const Tuning& t, const Quality& q);
    uint32_t newEpoch();
    bool startRadio();
    void stopRadio();
    void manageRadio();
    void distribute(const Encoded& e);
    void dropDead();
    uint64_t maxQueueSamples() const { return uint64_t(opt_.bufferSeconds * double(tuning_.rate)); }
    bool anyStreaming() const { for (auto& c : conns_) if (c->streaming && !c->dead) return true; return false; }

    Options opt_;
    int listenFd_ = -1, eventFd_ = -1;
    std::unique_ptr<Device> dev_;
    std::unique_ptr<Pipeline> pipeline_;
    std::unique_ptr<Blocker> blocker_;
    DeviceInfo info_;
    bool infoKnown_ = false;
    Tuning tuning_;
    struct Epoch { Tuning tuning; uint32_t stream = 0; };
    std::map<uint32_t, Epoch> epochs_;
    uint32_t currentEpoch_ = 0, stream_ = 0;
    bool running_ = false;
    double nextRadioTry_ = 0;
    std::string lastRadioError_;
    int radioFailures_ = 0;          // starts that failed in a row
    std::vector<std::unique_ptr<Conn>> conns_;
    uint64_t nextId_ = 1, controller_ = 0;
    // for the Status message
    uint64_t radioLost_ = 0;
    uint64_t codedBytesWindow_ = 0, samplesWindow_ = 0;
    double bitsPerSample_ = 0, streamBps_ = 0;
};

bool Server::listenOn()
{
    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) { logLine("error", "cannot make a socket: %s", std::strerror(errno)); return false; }
    const int one = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(opt_.port));
    if (inet_pton(AF_INET, opt_.bind.c_str(), &a.sin_addr) != 1) { logLine("error", "'%s' is not an IPv4 address to listen on", opt_.bind.c_str()); return false; }
    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(listenFd_, 8) != 0) {
        logLine("error", "cannot listen on %s:%d: %s", opt_.bind.c_str(), opt_.port, std::strerror(errno));
        return false;
    }
    fcntl(listenFd_, F_SETFL, fcntl(listenFd_, F_GETFL, 0) | O_NONBLOCK);
    socklen_t len = sizeof a;
    getsockname(listenFd_, reinterpret_cast<sockaddr*>(&a), &len);
    opt_.port = ntohs(a.sin_port);
    std::printf("listening on %d\n", opt_.port);
    std::fflush(stdout);
    logLine("info", "OpenSpyServer %s listening on %s:%d", Version, opt_.bind.c_str(), opt_.port);
    return true;
}

void Server::acceptClient()
{
    sockaddr_in a{};
    socklen_t len = sizeof a;
    const int fd = accept(listenFd_, reinterpret_cast<sockaddr*>(&a), &len);
    if (fd < 0) return;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    char ip[64] = "?";
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
    auto c = std::make_unique<Conn>();
    c->fd = fd;
    c->id = nextId_++;
    c->peer = std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
    c->queue.setMaxSamples(maxQueueSamples());
    if (int(conns_.size()) >= opt_.maxClients) {
        notice(*c, "error", "this server already has its " + std::to_string(opt_.maxClients) + " clients");
        flush(*c);
        close(fd);
        logLine("warning", "refused %s: already %d clients", c->peer.c_str(), opt_.maxClients);
        return;
    }
    if (controller_ == 0) controller_ = c->id;
    logLine("info", "client %s connected%s", c->peer.c_str(), controller_ == c->id ? " (controls the radio)" : " (listens only)");
    sendInfo(*c);
    sendStateNow(*c);
    flush(*c);
    conns_.push_back(std::move(c));
}

void Server::sendInfo(Conn& c)
{
    Fields f = {{"protocol", std::to_string(ProtocolVersion)}, {"server", std::string("OpenSpyServer ") + Version}};
    if (infoKnown_) {
        std::string rates, att;
        for (uint32_t r : info_.rates) rates += (rates.empty() ? "" : ",") + std::to_string(r);
        for (float a : info_.attSteps) att += (att.empty() ? "" : ",") + numberText(a);
        f.insert(f.end(), {{"device", info_.name}, {"serial", info_.serial}, {"firmware", info_.firmware}, {"library", info_.library},
                           {"rates", rates}, {"min_hz", hzText(info_.minHz)}, {"max_hz", hzText(info_.maxHz)}, {"att_db", att},
                           {"agc", info_.agc ? "1" : "0"}, {"lna", info_.lna ? "1" : "0"}});
    } else {
        f.emplace_back("device", "");       // not known yet: the radio could not be opened (another program has it)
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
    push(c, textMessage(Msg::State, {{"epoch", std::to_string(epoch)}, {"stream", std::to_string(stream)},
                                     {"centre_hz", hzText(t.centreHz)}, {"rate", std::to_string(t.rate)},
                                     {"att_db", numberText(t.attDb)}, {"agc", t.agc ? "1" : "0"}, {"lna", t.lna ? "1" : "0"},
                                     {"quality", toString(pipeline_->quality())}, {"coding", codingName(pipeline_->coding())}, {"control", controller_ == c.id ? "1" : "0"},
                                     {"block_samples", std::to_string(blockSamplesFor(t.rate))}}));
    c.haveEpoch = true;
    c.epochSent = epoch;
}

/// The State a client should have at this moment: of the epoch its blocks are in while it is being streamed to
/// (a newer one is announced when its first block is sent), of the newest epoch otherwise.
void Server::sendStateNow(Conn& c)
{
    sendState(c, c.streaming && running_ && c.haveEpoch ? c.epochSent : currentEpoch_);
}

void Server::sendStatus(Conn& c, double seconds)
{
    const double rate = double(tuning_.rate);
    Fields f = {{"time_ns", std::to_string(realtimeNs())},
                {"radio", running_ ? "1" : "0"},
                {"clients", std::to_string(conns_.size())},
                {"queue_ms", numberText(std::round(1000.0 * double(c.queue.waitingSamples()) / rate))},
                {"queue_bytes", std::to_string(c.queue.waitingBytes())},
                {"queue_dropped", std::to_string(c.queue.droppedSamples())},
                {"queue_drop_events", std::to_string(c.queue.dropEvents())},
                {"radio_lost", std::to_string(radioLost_)},
                {"bits_per_sample", numberText(std::round(bitsPerSample_ * 100) / 100)},
                {"stream_bps", numberText(std::round(streamBps_))},
                {"sent_bps", numberText(std::round(8.0 * double(c.sentBytes - c.sentBytesAtStatus) / seconds))}};
    c.sentBytesAtStatus = c.sentBytes;
    addHealth(f);
    push(c, textMessage(Msg::Status, f));
}

void Server::flush(Conn& c)
{
    while (!c.dead) {
        auto [p, n] = c.queue.front();
        if (!p) return;
        const ssize_t sent = send(c.fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent > 0) { c.queue.consumed(size_t(sent)); c.sentBytes += uint64_t(sent); continue; }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (sent < 0 && errno == EINTR) continue;
        c.dead = true;
    }
}

void Server::readFrom(Conn& c)
{
    uint8_t buf[4096];
    for (;;) {
        const ssize_t got = recv(c.fd, buf, sizeof buf, MSG_DONTWAIT);
        if (got > 0) { c.in.insert(c.in.end(), buf, buf + got); continue; }
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (got < 0 && errno == EINTR) continue;
        c.dead = true;
        return;
    }
    size_t used = 0;
    while (!c.dead) {
        MsgHeader h{};
        const Parse p = readMsgHeader(c.in.data() + used, c.in.size() - used, h);
        if (p == Parse::NeedMore) break;
        if (p == Parse::Bad || h.length > MaxSetBytes) {
            logLine("warning", "client %s sent something that is not this protocol: closing it", c.peer.c_str());
            c.dead = true;
            return;
        }
        if (c.in.size() - used < MsgHeaderSize + h.length) break;
        if (h.type == Msg::Set)
            handleSet(c, parseFields(std::string_view(reinterpret_cast<const char*>(c.in.data() + used + MsgHeaderSize), h.length)));
        used += MsgHeaderSize + h.length;        // a type this version does not know is passed over
    }
    c.in.erase(c.in.begin(), c.in.begin() + long(used));
}

uint32_t Server::newEpoch()
{
    currentEpoch_++;
    epochs_[currentEpoch_] = {tuning_, stream_};
    while (epochs_.size() > 64) epochs_.erase(epochs_.begin());
    return currentEpoch_;
}

void Server::handleSet(Conn& c, const Fields& f)
{
    if (auto* v = find(f, "name")) { c.name = v->substr(0, 64); logLine("info", "client %s is '%s'", c.peer.c_str(), c.name.c_str()); }

    Tuning t = tuning_;
    Quality q = pipeline_->quality();
    bool asked = false;
    for (const char* key : {"centre_hz", "rate", "att_db", "agc", "lna", "quality", "coding"}) if (find(f, key)) asked = true;
    if (asked && controller_ != c.id) {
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
        apply(t, q);
    }
    if (auto* v = find(f, "streaming")) {
        const bool want = *v == "1";
        if (want != c.streaming) {
            c.streaming = want;
            logLine("info", "client %s (%s) %s", c.peer.c_str(), c.name.c_str(), want ? "is listening" : "stopped listening");
        }
    }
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
    if (running_ && t.rate != old.rate) {
        stopRadio();
        startRadio();                            // a new stream, and with it a new epoch
    } else {
        newEpoch();
        if (running_) {
            if (t.centreHz != old.centreHz) dev_->setCentre(t.centreHz);
            if (t.agc != old.agc) dev_->setAgc(t.agc);
            if (t.attDb != old.attDb) dev_->setAtt(t.attDb);
            if (t.lna != old.lna) dev_->setLna(t.lna);
            blocker_->newEpoch(currentEpoch_, uint64_t(double(t.rate) * opt_.settleMs / 1000.0));
        }
    }
    // Clients being streamed to learn of the new epoch just before its first block; the others, now.
    for (auto& c : conns_) if (!(c->streaming && running_)) sendState(*c, currentEpoch_);
}

bool Server::startRadio()
{
    std::string error;
    // A radio that was closed a moment ago may refuse to open once: the first failure is tried again quietly after
    // half a second, and only a second one in a row is reported.
    auto failed = [&](const std::string& why) {
        radioFailures_++;
        if (radioFailures_ >= 2 && why != lastRadioError_) {
            lastRadioError_ = why;
            logLine("error", "the radio could not be started: %s", why.c_str());
            for (auto& c : conns_) if (c->streaming) notice(*c, "error", "the radio could not be started: " + why + " (trying again every 2 s)");
        }
        nextRadioTry_ = monotonicSeconds() + (radioFailures_ >= 2 ? 2.0 : 0.5);
        return false;
    };
    if (!dev_->open(error)) return failed(error);
    const bool firstInfo = !infoKnown_;
    info_ = dev_->info();
    infoKnown_ = true;
    if (firstInfo) for (auto& c : conns_) sendInfo(*c);
    bool rateOk = false;
    for (uint32_t r : info_.rates) if (r == tuning_.rate) rateOk = true;
    if (!rateOk && !info_.rates.empty()) {
        const uint32_t was = tuning_.rate;
        tuning_.rate = info_.rates.front();
        for (uint32_t r : info_.rates) if (std::abs(double(r) - double(was)) < std::abs(double(tuning_.rate) - double(was))) tuning_.rate = r;
        logLine("warning", "the radio has no rate of %u S/s: using %u", was, tuning_.rate);
        for (auto& c : conns_) c->queue.setMaxSamples(maxQueueSamples());
    }
    stream_++;
    newEpoch();
    pipeline_->restart();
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

void Server::stopRadio()
{
    if (!running_) return;
    dev_->stop();
    blocker_.reset();
    running_ = false;
}

void Server::manageRadio()
{
    const bool wanted = anyStreaming();
    if (wanted && !running_ && monotonicSeconds() >= nextRadioTry_) startRadio();
    if (!wanted && running_) {
        stopRadio();
        dev_->close();
        logLine("info", "radio released: nobody is listening");
    }
    if (!wanted) { lastRadioError_.clear(); nextRadioTry_ = 0; radioFailures_ = 0; }
}

void Server::distribute(const Encoded& e)
{
    radioLost_ += e.lostBefore;
    codedBytesWindow_ += e.bytes->size();
    samplesWindow_ += e.count;
    for (auto& c : conns_) {
        if (!c->streaming || c->dead) continue;
        if (!c->haveEpoch || c->epochSent != e.epoch) sendState(*c, e.epoch);
        Item it;
        it.bytes = e.bytes; it.iq = true; it.index = e.index; it.count = e.count; it.epoch = e.epoch;
        c->queue.push(std::move(it));
        flush(*c);
    }
}

void Server::dropDead()
{
    bool changed = false;
    for (auto it = conns_.begin(); it != conns_.end();) {
        if (!(*it)->dead) { ++it; continue; }
        logLine("info", "client %s (%s) disconnected", (*it)->peer.c_str(), (*it)->name.c_str());
        close((*it)->fd);
        if (controller_ == (*it)->id) controller_ = 0;
        it = conns_.erase(it);
        changed = true;
    }
    if (changed && controller_ == 0 && !conns_.empty()) {
        controller_ = conns_.front()->id;
        logLine("info", "client %s now controls the radio", conns_.front()->peer.c_str());
        sendStateNow(*conns_.front());
    }
}

int Server::run()
{
    dev_ = opt_.device.rfind("sim", 0) == 0 ? makeSimDevice(opt_.device) : makeAirspyHfDevice(opt_.serial);
    if (!dev_) { logLine("error", "this program was built without libairspyhf: only '--device sim' is available"); return 2; }
    eventFd_ = eventfd(0, EFD_NONBLOCK);
    pipeline_ = std::make_unique<Pipeline>(eventFd_, opt_.quality);
    {   // What the radio is, for the first client's Info. It is closed again at once: the radio is held only while
        // somebody listens, so that another program may use it in between.
        std::string error;
        if (dev_->open(error)) { info_ = dev_->info(); infoKnown_ = true; dev_->close(); logLine("info", "radio: %s, serial %s, firmware %s", info_.name.c_str(), info_.serial.c_str(), info_.firmware.c_str()); }
        else logLine("warning", "the radio cannot be opened now (%s): it will be tried again when a client listens", error.c_str());
    }
    newEpoch();
    if (!listenOn()) return 1;

    double lastStatus = monotonicSeconds();
    std::vector<pollfd> fds;
    while (!quitRequested) {
        fds.clear();
        fds.push_back({listenFd_, POLLIN, 0});
        fds.push_back({eventFd_, POLLIN, 0});
        for (auto& c : conns_) fds.push_back({c->fd, short(POLLIN | (c->queue.empty() ? 0 : POLLOUT)), 0});
        const int ready = poll(fds.data(), nfds_t(fds.size()), 100);
        if (ready < 0 && errno != EINTR) { logLine("error", "poll: %s", std::strerror(errno)); break; }
        if (ready > 0) {
            const size_t had = conns_.size();
            for (size_t i = 0; i < had; i++) {
                const short got = fds[i + 2].revents;
                if (got & (POLLERR | POLLHUP | POLLNVAL)) { if (!(got & POLLIN)) conns_[i]->dead = true; }
                if (got & POLLIN) readFrom(*conns_[i]);
                if (got & POLLOUT) flush(*conns_[i]);
            }
            if (fds[1].revents & POLLIN) {
                uint64_t count;
                if (read(eventFd_, &count, sizeof count) < 0) {}
                for (const Encoded& e : pipeline_->take()) distribute(e);
            }
            if (fds[0].revents & POLLIN) acceptClient();
        }
        dropDead();
        manageRadio();
        const double now = monotonicSeconds();
        if (now - lastStatus >= 1.0) {
            const double seconds = now - lastStatus;
            bitsPerSample_ = samplesWindow_ ? 8.0 * double(codedBytesWindow_) / double(samplesWindow_) : 0;
            streamBps_ = 8.0 * double(codedBytesWindow_) / seconds;
            codedBytesWindow_ = samplesWindow_ = 0;
            lastStatus = now;
            for (auto& c : conns_) sendStatus(*c, seconds);
        }
        for (auto& c : conns_) if (!c->queue.empty()) flush(*c);
    }
    logLine("info", "stopping");
    stopRadio();
    dev_->close();
    for (auto& c : conns_) close(c->fd);
    conns_.clear();
    pipeline_.reset();
    close(listenFd_);
    close(eventFd_);
    return 0;
}

void usage()
{
    std::printf(
        "OpenSpyServer %s: streams the full IQ band of an Airspy HF+ to network clients, compressed.\n\n"
        "  --port N             TCP port (default %d; 0 picks a free one and prints 'listening on N')\n"
        "  --bind ADDRESS       IPv4 address to listen on (default 0.0.0.0 = all interfaces)\n"
        "  --device NAME        airspyhf (default), or sim for a simulated radio\n"
        "  --serial HEX         which Airspy HF+ to use if there are several (default: the first one found)\n"
        "  --rate N             sample rate until a client picks one (default 768000)\n"
        "  --centre HZ          centre frequency until a client picks one (default 7200000)\n"
        "  --quality Q          floor:N (round N dB below the noise floor; default floor:6) or bits:N (fixed N-bit samples)\n"
        "  --buffer-seconds S   how much to queue for a slow client before dropping samples (default 5)\n"
        "  --max-clients N      default 4; the first to connect controls the radio\n"
        "  --settle-ms N        samples to discard after a retune while the radio settles (default 100)\n"
        "  --station TEXT  --antenna TEXT  --latitude DEG  --longitude DEG    station details passed on to clients\n"
        "  --version  --help\n",
        Version, DefaultPort);
}

} // namespace

int main(int argc, char** argv)
{
    Options o;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--version") { std::printf("OpenSpyServer %s (protocol %d)\n", Version, ProtocolVersion); return 0; }
        else if (a == "--port") o.port = std::atoi(value().c_str());
        else if (a == "--bind") o.bind = value();
        else if (a == "--device") o.device = value();
        else if (a == "--serial") o.serial = std::strtoull(value().c_str(), nullptr, 16);
        else if (a == "--rate") o.rate = uint32_t(std::strtoul(value().c_str(), nullptr, 10));
        else if (a == "--centre") o.centreHz = std::atof(value().c_str());
        else if (a == "--buffer-seconds") o.bufferSeconds = std::atof(value().c_str());
        else if (a == "--max-clients") o.maxClients = std::atoi(value().c_str());
        else if (a == "--settle-ms") o.settleMs = std::atoi(value().c_str());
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
    if (o.port < 0 || o.port > 65535 || o.maxClients < 1 || o.bufferSeconds <= 0 || o.settleMs < 0 || o.rate == 0) {
        std::fprintf(stderr, "an option has a value that cannot be (see --help)\n");
        return 2;
    }
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
    return Server(o).run();
}
