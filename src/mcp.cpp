// SPDX-License-Identifier: AGPL-3.0-only
#include "mcp.h"

#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <numbers>
#include <optional>
#include <oss/client.h>
#include <oss/codec.h>
#include "platform.h"

namespace oss::mcp {

using namespace std::chrono;
using json::JsonArray;
using json::JsonObject;
using json::JsonParser;
using json::dump;

namespace {

// ---------------------------------------------------------------- PNG (8-bit palette, stored deflate blocks)

uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu)
{
    static uint32_t table[256];
    static bool made = false;
    if (!made) {
        for (uint32_t i = 0; i < 256; i++) { uint32_t x = i; for (int k = 0; k < 8; k++) x = (x & 1) ? 0xEDB88320u ^ (x >> 1) : x >> 1; table[i] = x; }
        made = true;
    }
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}

void put32(std::vector<uint8_t>& o, uint32_t v) { o.push_back(uint8_t(v >> 24)); o.push_back(uint8_t(v >> 16)); o.push_back(uint8_t(v >> 8)); o.push_back(uint8_t(v)); }

void chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data)
{
    put32(png, uint32_t(data.size()));
    const size_t start = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    put32(png, crc32(png.data() + start, png.size() - start) ^ 0xFFFFFFFFu);
}

struct Image {
    int w, h;
    std::vector<uint8_t> px;           // palette indexes
    std::vector<uint8_t> palette;      // r, g, b per index
    Image(int w_, int h_) : w(w_), h(h_), px(size_t(w_) * size_t(h_), 0) {}
    void set(int x, int y, uint8_t c) { if (x >= 0 && y >= 0 && x < w && y < h) px[size_t(y) * size_t(w) + size_t(x)] = c; }
    std::vector<uint8_t> png() const
    {
        std::vector<uint8_t> raw;
        raw.reserve(px.size() + size_t(h));
        for (int y = 0; y < h; y++) { raw.push_back(0); raw.insert(raw.end(), px.begin() + long(y) * w, px.begin() + long(y + 1) * w); }
        std::vector<uint8_t> z = {0x78, 0x01};
        for (size_t at = 0; at < raw.size() || at == 0;) {
            const size_t n = std::min<size_t>(65535, raw.size() - at);
            const bool last = at + n >= raw.size();
            z.push_back(last ? 1 : 0);
            z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8)); z.push_back(uint8_t(~n)); z.push_back(uint8_t(~n >> 8));
            z.insert(z.end(), raw.begin() + long(at), raw.begin() + long(at + n));
            at += n;
            if (last) break;
        }
        uint32_t a = 1, b = 0;
        for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
        put32(z, (b << 16) | a);
        std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
        std::vector<uint8_t> ihdr;
        put32(ihdr, uint32_t(w)); put32(ihdr, uint32_t(h));
        ihdr.insert(ihdr.end(), {8, 3, 0, 0, 0});
        chunk(out, "IHDR", ihdr);
        chunk(out, "PLTE", palette);
        chunk(out, "IDAT", z);
        chunk(out, "IEND", {});
        return out;
    }
};

std::string base64(const std::vector<uint8_t>& d)
{
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((d.size() + 2) / 3 * 4);
    for (size_t i = 0; i < d.size(); i += 3) {
        const uint32_t v = uint32_t(d[i]) << 16 | (i + 1 < d.size() ? uint32_t(d[i + 1]) << 8 : 0) | (i + 2 < d.size() ? d[i + 2] : 0);
        o += t[v >> 18]; o += t[(v >> 12) & 63];
        o += i + 1 < d.size() ? t[(v >> 6) & 63] : '=';
        o += i + 2 < d.size() ? t[v & 63] : '=';
    }
    return o;
}

// A 3x5 font for the frequency labels: digits, '.', '-', 'M', 'k', 'H', 'z'.
const char* glyph(char c)
{
    switch (c) {
    case '0': return "111101101101111"; case '1': return "010110010010111"; case '2': return "111001111100111";
    case '3': return "111001111001111"; case '4': return "101101111001001"; case '5': return "111100111001111";
    case '6': return "111100111101111"; case '7': return "111001001001001"; case '8': return "111101111101111";
    case '9': return "111101111001111"; case '.': return "000000000000010"; case '-': return "000000111000000";
    case 'M': return "101111111101101"; case 'k': return "100101110101101"; case 'H': return "101101111101101";
    case 'z': return "000111001010111";
    default: return "000000000000000";
    }
}
void text(Image& im, int x, int y, const std::string& s, uint8_t c, int scale = 2)
{
    for (char ch : s) {
        const char* g = glyph(ch);
        for (int r = 0; r < 5; r++) for (int k = 0; k < 3; k++)
            if (g[r * 3 + k] == '1') for (int a = 0; a < scale; a++) for (int b = 0; b < scale; b++) im.set(x + k * scale + b, y + r * scale + a, c);
        x += 4 * scale;
    }
}
int textWidth(const std::string& s, int scale = 2) { return int(s.size()) * 4 * scale - scale; }

// ---------------------------------------------------------------- the radio, as a client sees it

std::string field(const oss::Fields& f, const char* key) { auto* v = oss::find(f, key); return v ? *v : std::string(); }

/// Info and State as JSON, numbers as numbers. lists: rates and att_db are lists (in Info; State has one att_db).
Json fieldsJson(const oss::Fields& f, bool lists = false)
{
    JsonObject o;
    for (auto& [k, v] : f) {
        char* end = nullptr;
        const double d = std::strtod(v.c_str(), &end);
        if (lists && (k == "rates" || k == "att_db")) {
            JsonArray a;
            for (size_t at = 0; at < v.size();) {
                const size_t comma = std::min(v.find(',', at), v.size());
                a.push_back(Json(std::atof(v.substr(at, comma - at).c_str())));
                at = comma + 1;
            }
            o.emplace_back(k, Json(std::move(a)));
        } else if (!v.empty() && end && *end == 0 && k != "serial" && k != "caps") o.emplace_back(k, Json(d));
        else o.emplace_back(k, Json(v));
    }
    return Json(std::move(o));
}

struct ToolError { std::string text; };

/// A connection that has said hello and been told Info and State.
struct Session {
    oss::Client client;
    oss::Fields info, state;
    std::map<uint32_t, oss::Fields> states;    // by epoch
    std::vector<std::string> notices;

    void open(const RadioAccess& a)
    {
        client.setReceiveBuffer(4 << 20);
        if (!client.connect(a.host, a.port)) throw ToolError{"cannot connect to the server's own port: " + client.error()};
        if (!client.hello({{"name", "MCP (AI assistant)"},
                           {"proto_min", std::to_string(oss::ProtocolVersionMin)},
                           {"proto_max", std::to_string(oss::ProtocolVersionMax)},
                           {"caps", oss::formatHexCaps(oss::CapTlv | oss::CapPing)}}))
            throw ToolError{"the server did not take the greeting: " + client.error()};
        const auto end = steady_clock::now() + seconds(5);
        while ((info.empty() || state.empty()) && steady_clock::now() < end) {
            auto m = client.read(0.5);
            if (!m) { if (!client.connected()) throw ToolError{"the connection ended: " + client.error()}; continue; }
            handle(*m);
        }
        if (info.empty() || state.empty()) throw ToolError{"the server did not describe its radio within 5 seconds"};
    }
    /// Info, State and Notice are kept, and true returned; false for anything else.
    bool handle(const oss::Client::Message& m)
    {
        const std::string t(m.payload.begin(), m.payload.end());
        if (m.type == oss::Msg::Info) { info = oss::parseFields(t); return true; }
        if (m.type == oss::Msg::State) {
            state = oss::parseFields(t);
            states[uint32_t(std::strtoul(field(state, "epoch").c_str(), nullptr, 10))] = state;
            return true;
        }
        if (m.type == oss::Msg::Notice) {
            const auto f = oss::parseFields(t);
            notices.push_back(field(f, "level") + ": " + field(f, "text"));
            return true;
        }
        return false;
    }
};

/// The settings a tool was asked to change, as the Set message has them.
oss::Fields tuningFrom(const Json& args, const RadioAccess& a)
{
    oss::Fields f;
    char b[40];
    if (const Json* v = args.get("centre_hz"); v && v->isNumber()) { std::snprintf(b, sizeof b, "%.0f", v->number()); f.emplace_back("centre_hz", b); }
    if (const Json* v = args.get("rate"); v && v->isNumber()) { std::snprintf(b, sizeof b, "%.0f", v->number()); f.emplace_back("rate", b); }
    if (const Json* v = args.get("att_db"); v && v->isNumber()) { std::snprintf(b, sizeof b, "%g", v->number()); f.emplace_back("att_db", b); }
    if (const Json* v = args.get("agc"); v && v->isBool()) f.emplace_back("agc", v->boolean() ? "1" : "0");
    if (const Json* v = args.get("lna"); v && v->isBool()) f.emplace_back("lna", v->boolean() ? "1" : "0");
    if (!f.empty() && !a.mayTune)
        throw ToolError{"this MCP connection may not change the radio's settings: the status page is read-only, or the request "
                        "came from outside the home network without the web token. Leave out centre_hz, rate, att_db, agc and lna to use the radio as it is."};
    return f;
}

bool stateMatches(const oss::Fields& state, const oss::Fields& asked)
{
    for (auto& [k, v] : asked) {
        if (k == "centre_hz" || k == "rate" || k == "att_db") {
            if (std::fabs(std::atof(field(state, k.c_str()).c_str()) - std::atof(v.c_str())) > 0.5) return false;
        } else if (field(state, k.c_str()) != v) return false;
    }
    return true;
}

struct Capture {
    oss::Fields state;          // the settings every sample was taken with
    uint64_t samples = 0;
    int64_t firstTimeNs = 0;
    uint64_t clipped = 0, radioLost = 0, gaps = 0;
    double floorDb = 0;
    std::string cutShort;       // why it has fewer samples than asked, if it has
};

using Sink = std::function<void(const oss::cfloat* x, size_t n)>;

/// Streams until \`want\` samples taken with one set of settings (the asked ones, if any) have gone to \`sink\`.
Capture stream(Session& s, const oss::Fields& asked, uint64_t want, const Sink& sink)
{
    oss::Fields set = {{"streaming", "1"}};
    set.insert(set.end(), asked.begin(), asked.end());
    const size_t noticesBefore = s.notices.size();
    s.client.send(set);
    Capture c;
    std::optional<uint32_t> epoch;
    uint64_t expected = 0;
    std::vector<oss::cfloat> block;
    const auto start = steady_clock::now();
    auto lastData = start;
    while (c.samples < want) {
        const auto now = steady_clock::now();
        if (now - lastData > seconds(10)) { c.cutShort = "no samples came for 10 seconds"; break; }
        if (!epoch) {
            for (size_t i = noticesBefore; i < s.notices.size(); i++)
                if (s.notices[i].rfind("warning", 0) == 0 || s.notices[i].rfind("error", 0) == 0)
                    throw ToolError{"the server refused: " + s.notices[i] + ". The radio is now " + dump(fieldsJson(s.state))};
            if (now - start > seconds(8)) throw ToolError{"the radio did not take the asked settings within 8 seconds. It is now " + dump(fieldsJson(s.state))};
        }
        auto m = s.client.read(0.5);
        if (!m) { if (!s.client.connected()) throw ToolError{"the connection ended: " + s.client.error()}; continue; }
        if (s.handle(*m) || m->type != oss::Msg::Iq) continue;
        oss::IqHeader h;
        if (!oss::decodeIq(m->payload.data(), m->payload.size(), h, block)) continue;
        lastData = steady_clock::now();
        const auto st = s.states.find(h.epoch);
        if (st == s.states.end()) continue;
        if (!epoch) {
            if (!stateMatches(st->second, asked)) continue;     // still the settings from before
            epoch = h.epoch;
            c.state = st->second;
            c.firstTimeNs = h.timeNs;
            expected = h.sampleIndex;
        } else if (h.epoch != *epoch) {
            c.cutShort = "another client changed the radio's settings during the capture";
            break;
        }
        if (h.sampleIndex != expected) c.gaps++;
        expected = h.sampleIndex + h.count;
        c.clipped += h.clipped;
        c.radioLost += h.lostBefore;
        c.floorDb = h.floorDb;
        const size_t take = size_t(std::min<uint64_t>(block.size(), want - c.samples));
        sink(block.data(), take);
        c.samples += take;
    }
    s.client.send({{"streaming", "0"}});
    if (!epoch) throw ToolError{"no samples arrived" + (c.cutShort.empty() ? std::string() : ": " + c.cutShort)};
    return c;
}

std::string utc(int64_t ns, bool compact = false)
{
    const tm u = oss::platform::utcTime(time_t(ns / 1000000000));
    char b[64];
    if (compact) { std::strftime(b, sizeof b, "%Y%m%dT%H%M%SZ", &u); return b; }
    std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%S", &u);
    char frac[16];
    std::snprintf(frac, sizeof frac, ".%03dZ", int((ns / 1000000) % 1000));
    return std::string(b) + frac;
}

double argNumber(const Json& args, const char* key, double otherwise, double lo, double hi)
{
    const Json* v = args.get(key);
    const double d = v && v->isNumber() ? v->number() : otherwise;
    if (!(d >= lo && d <= hi)) {
        char b[160];
        std::snprintf(b, sizeof b, "%s must be between %g and %g", key, lo, hi);
        throw ToolError{b};
    }
    return d;
}

double rateFor(const Session& s, const oss::Fields& asked)
{
    return std::atof(field(asked, "rate").empty() ? field(s.state, "rate").c_str() : field(asked, "rate").c_str());
}

/// Shifts a frequency to 0 Hz, filters, and keeps every decim-th sample.
class Ddc {
public:
    Ddc(double shiftHz, double rate, int decim) : decim_(decim), step_(-2 * std::numbers::pi * shiftHz / rate)
    {
        const int half = std::min(8 * decim, 1024);
        const double fc = 0.45 / decim;                  // cycles per sample: 90% of the new band passes
        double sum = 0;
        for (int k = -half; k <= half; k++) {
            const double x = 2 * fc * k, sinc = k == 0 ? 1.0 : std::sin(std::numbers::pi * x) / (std::numbers::pi * x);
            const double t = double(k + half) / double(2 * half);
            const double blackman = 0.42 - 0.5 * std::cos(2 * std::numbers::pi * t) + 0.08 * std::cos(4 * std::numbers::pi * t);
            taps_.push_back(float(2 * fc * sinc * blackman));
            sum += taps_.back();
        }
        for (float& t : taps_) t = float(t / sum);
    }
    void push(const oss::cfloat* x, size_t n, std::vector<oss::cfloat>& out)
    {
        for (size_t i = 0; i < n; i++) {
            buf_.push_back(x[i] * oss::cfloat(float(std::cos(phase_)), float(std::sin(phase_))));
            phase_ = std::remainder(phase_ + step_, 2 * std::numbers::pi);
        }
        size_t at = next_;
        for (; at + taps_.size() <= buf_.size(); at += size_t(decim_)) {
            oss::cfloat acc = 0;
            for (size_t k = 0; k < taps_.size(); k++) acc += buf_[at + k] * taps_[k];
            out.push_back(acc);
        }
        const size_t drop = std::min(at, buf_.size());
        buf_.erase(buf_.begin(), buf_.begin() + long(drop));
        next_ = at - drop;
    }

private:
    int decim_;
    double step_, phase_ = 0;
    std::vector<float> taps_;
    std::vector<oss::cfloat> buf_;
    size_t next_ = 0;
};

// ---------------------------------------------------------------- the tools

Result radioInfo(const Call&, const RadioAccess& a)
{
    Session s;
    s.open(a);
    return {dump(Json(JsonObject{
        {"info", fieldsJson(s.info, true)},
        {"state", fieldsJson(s.state)},
        {"may_tune", a.mayTune},
        {"notes", "info: what the radio is and can do. device and kind: the model; rates: its sample rates (samples/s, which is also the "
                  "width of the band it delivers, complex samples); min_hz..max_hz: where its centre frequency can be; att_db: attenuator "
                  "steps; agc and lna: 1 if it has them; bits: of its own samples. state: its settings now. control=1 means the MCP's own "
                  "connection would control the radio, because nobody else does. may_tune: whether this MCP connection may change the "
                  "settings. The server speaks OpenShannon (docs/PROTOCOL.md: compressed IQ with timestamps), SpyServer, and HTTP for the "
                  "status page, all on the same port."},
    }))};
}

Result toolSpectrum(const Json& args, const RadioAccess& a)
{
    const double seconds_ = argNumber(args, "seconds", 2, 0.05, 30);
    const double fftArg = argNumber(args, "fft_size", 4096, 64, 65536);
    const double snrDb = argNumber(args, "threshold_db", 10, 1, 60);
    size_t n = 64;
    while (n < size_t(fftArg)) n <<= 1;
    Session s;
    s.open(a);
    const oss::Fields asked = tuningFrom(args, a);
    const uint64_t want = std::max<uint64_t>(uint64_t(rateFor(s, asked) * seconds_), n);
    struct { std::vector<oss::cfloat> x; } c;
    c.x.reserve(size_t(want));
    const Capture got = stream(s, asked, want, [&](const oss::cfloat* p, size_t k) { c.x.insert(c.x.end(), p, p + k); });
    const auto& cstate = got.state;
    const double centre = std::atof(field(cstate, "centre_hz").c_str()), rate = std::atof(field(cstate, "rate").c_str());
    const size_t frames = c.x.size() / n;
    if (!frames) throw ToolError{"too few samples for one FFT"};

    // Hann window, scaled so that a full-scale carrier reads 0 dBFS.
    std::vector<double> w(n);
    double sum = 0;
    for (size_t i = 0; i < n; i++) { w[i] = 0.5 - 0.5 * std::cos(2 * std::numbers::pi * double(i) / double(n)); sum += w[i]; }
    const double scale = 1.0 / (sum * sum);
    const int rowsMax = 160;
    const size_t perRow = std::max<size_t>(1, (frames + rowsMax - 1) / rowsMax);
    const size_t rows = (frames + perRow - 1) / perRow;
    std::vector<double> avg(n, 0.0), rowAcc(n, 0.0);
    std::vector<std::vector<float>> water;
    oss::Fft fft(n);
    std::vector<std::complex<double>> b(n);
    size_t inRow = 0;
    for (size_t f = 0; f < frames; f++) {
        for (size_t i = 0; i < n; i++) b[i] = std::complex<double>(c.x[f * n + i].real(), c.x[f * n + i].imag()) * w[i];
        fft.forward(b.data());
        for (size_t i = 0; i < n; i++) {
            const size_t k = (i + n / 2) % n;          // negative frequencies first
            const double p = std::norm(b[i]) * scale;
            avg[k] += p; rowAcc[k] += p;
        }
        if (++inRow == perRow || f + 1 == frames) {
            std::vector<float> row(n);
            for (size_t k = 0; k < n; k++) row[k] = float(10 * std::log10(rowAcc[k] / double(inRow) + 1e-30));
            water.push_back(std::move(row));
            std::fill(rowAcc.begin(), rowAcc.end(), 0.0);
            inRow = 0;
        }
    }
    std::vector<double> db(n);
    for (size_t k = 0; k < n; k++) db[k] = 10 * std::log10(avg[k] / double(frames) + 1e-30);
    std::vector<double> sorted = db;
    std::nth_element(sorted.begin(), sorted.begin() + long(n / 2), sorted.end());
    const double floor = sorted[n / 2];
    const double binHz = rate / double(n);
    auto hzOf = [&](double k) { return centre - rate / 2 + k * binHz; };

    // Signals: runs of bins above the floor plus the threshold, joined across gaps of up to 2 bins.
    struct Sig { size_t a, b, peak; };
    std::vector<Sig> sigs;
    const double thr = floor + snrDb;
    // the outer 5% of each edge is the radio's filter roll-off: no signals are looked for there
    const size_t edge = n / 20;
    for (size_t k = edge; k < n - edge; k++) {
        if (db[k] < thr) continue;
        size_t e = k, pk = k;
        size_t quiet = 0;
        for (size_t j = k; j < n - edge; j++) {
            if (db[j] >= thr) { e = j; quiet = 0; if (db[j] > db[pk]) pk = j; }
            else if (++quiet > 2) break;
        }
        sigs.push_back({k, e, pk});
        k = e;
    }
    const size_t total = sigs.size();
    if (sigs.size() > 60) {
        std::sort(sigs.begin(), sigs.end(), [&](auto& x, auto& y) { return db[x.peak] > db[y.peak]; });
        sigs.resize(60);
        std::sort(sigs.begin(), sigs.end(), [](auto& x, auto& y) { return x.a < y.a; });
    }
    JsonArray list;
    for (auto& g : sigs) {
        double pw = 0, pk = 0;
        for (size_t k = g.a; k <= g.b; k++) { const double p = std::pow(10.0, db[k] / 10); pw += p; pk += p * double(k); }
        // how steady: the fraction of waterfall rows in which the peak bin is above the threshold
        size_t on = 0;
        for (auto& row : water) if (row[g.peak] >= thr) on++;
        list.push_back(Json(JsonObject{
            {"centre_hz", std::round(hzOf(pk / pw))},
            {"peak_hz", std::round(hzOf(double(g.peak)))},
            {"bandwidth_hz", std::round(double(g.b - g.a + 1) * binHz)},
            {"peak_dbfs", std::round(db[g.peak] * 10) / 10},
            {"snr_db", std::round((db[g.peak] - floor) * 10) / 10},
            {"power_dbfs", std::round(10 * std::log10(pw) * 10) / 10},
            {"on_fraction", std::round(double(on) / double(water.size()) * 100) / 100},
        }));
    }

    // The picture: the averaged spectrum on top, the waterfall below, frequency labels between.
    const int W = int(std::min<size_t>(n, 1024)), traceH = 150, labelH = 20, waterH = int(rows);
    Image im(W, traceH + labelH + waterH);
    im.palette.resize(256 * 3);
    for (int i = 0; i < 240; i++) {                 // the waterfall: black, blue, purple, red, yellow, white
        const double t = i / 239.0;
        auto ramp = [&](double a, double b2) { return std::clamp((t - a) / (b2 - a), 0.0, 1.0); };
        im.palette[size_t(i) * 3 + 0] = uint8_t(255 * ramp(0.25, 0.6));
        im.palette[size_t(i) * 3 + 1] = uint8_t(255 * ramp(0.55, 0.95));
        im.palette[size_t(i) * 3 + 2] = uint8_t(255 * std::clamp(ramp(0.0, 0.3) - ramp(0.45, 0.65) + ramp(0.85, 1.0), 0.0, 1.0));
    }
    const uint8_t Bg = 250, Grid = 251, Trace = 252, Label = 253, Floor = 254;
    auto rgb = [&](uint8_t i, int r2, int g2, int b2) { im.palette[size_t(i) * 3] = uint8_t(r2); im.palette[size_t(i) * 3 + 1] = uint8_t(g2); im.palette[size_t(i) * 3 + 2] = uint8_t(b2); };
    rgb(Bg, 16, 16, 24); rgb(Grid, 70, 70, 90); rgb(Trace, 120, 230, 120); rgb(Label, 230, 230, 230); rgb(Floor, 200, 90, 90);
    std::fill(im.px.begin(), im.px.begin() + long(W) * (traceH + labelH), Bg);
    // pixel x covers bins [x*n/W, (x+1)*n/W): the strongest of them, so narrow signals stay visible
    auto column = [&](const auto& v, int x) { double m = -1e9; for (size_t k = size_t(x) * n / size_t(W); k < size_t(x + 1) * n / size_t(W); k++) m = std::max(m, double(v[k])); return m; };
    double top = floor;
    for (double d : db) top = std::max(top, d);
    const double lo = floor - 10, hi = std::max(top + 5, floor + 40);
    auto yOf = [&](double d) { return int(std::lround((hi - d) / (hi - lo) * (traceH - 1))); };
    // grid: round frequencies
    const double span = rate;
    double step = std::pow(10.0, std::floor(std::log10(span / 6)));
    if (span / step > 12) step *= 5; else if (span / step > 6) step *= 2;
    const double first = std::ceil((centre - span / 2) / step) * step;
    std::vector<int> gridX;
    for (double f = first; f <= centre + span / 2; f += step) gridX.push_back(int(std::lround((f - (centre - span / 2)) / span * W)));
    for (int gx : gridX) for (int y = 0; y < traceH; y++) im.set(gx, y, Grid);
    for (double d = std::ceil(lo / 10) * 10; d <= hi; d += 10) for (int x = 0; x < W; x += 2) im.set(x, yOf(d), Grid);
    for (int x = 0; x < W; x++) im.set(x, yOf(floor), Floor);
    int prev = -1;
    for (int x = 0; x < W; x++) {
        const int y = yOf(column(db, x));
        if (prev < 0) prev = y;
        for (int yy = std::min(prev, y); yy <= std::max(prev, y); yy++) im.set(x, yy, Trace);
        prev = y;
    }
    const double decimals = step >= 1e6 ? 0 : step >= 1e5 ? 1 : step >= 1e4 ? 2 : step >= 1e3 ? 3 : step >= 100 ? 4 : 6;
    for (size_t i = 0; i < gridX.size(); i++) {
        char lab[32];
        std::snprintf(lab, sizeof lab, "%.*f", int(decimals), (first + double(i) * step) / 1e6);
        const int tw = textWidth(lab);
        const int x = std::clamp(gridX[i] - tw / 2, 0, W - tw);
        text(im, x, traceH + 5, lab, Label);
        im.set(gridX[i], traceH + 1, Label); im.set(gridX[i], traceH + 2, Label);
    }
    for (int y = 0; y < waterH; y++)
        for (int x = 0; x < W; x++) {
            const double t = (column(water[size_t(y)], x) - (floor - 3)) / (hi - 5 - (floor - 3));
            im.set(x, traceH + labelH + y, uint8_t(std::clamp(t, 0.0, 1.0) * 239));
        }

    JsonObject o = {
        {"device", field(s.info, "device")},
        {"centre_hz", centre}, {"rate", rate},
        {"att_db", std::atof(field(cstate, "att_db").c_str())},
        {"agc", field(cstate, "agc") == "1"}, {"lna", field(cstate, "lna") == "1"},
        {"start_utc", utc(got.firstTimeNs)},
        {"seconds", double(c.x.size()) / rate},
        {"fft_size", int64_t(n)}, {"bin_hz", binHz}, {"frames_averaged", int64_t(frames)},
        {"noise_floor_dbfs_per_bin", std::round(floor * 10) / 10},
        {"threshold_db", snrDb},
        {"signals_found", int64_t(total)},
        {"signals", Json(std::move(list))},
        {"clipped_samples", got.clipped}, {"samples_lost_by_radio", got.radioLost},
        {"picture", "top: the spectrum averaged over the capture (green; red line: the noise floor; dotted lines every 10 dB from "
                    + std::to_string(int(std::ceil(lo / 10) * 10)) + " dBFS at the bottom to " + std::to_string(int(hi)) + " dBFS at the top). Middle: frequency in MHz. "
                    "Bottom: the waterfall, time running downwards, " + std::to_string(rows) + " rows of " + std::to_string(perRow * n / rate * 1000).substr(0, 6) + " ms each. Frequency rises left to right across "
                    + std::to_string(int64_t(centre - rate / 2)) + ".." + std::to_string(int64_t(centre + rate / 2)) + " Hz."},
        {"notes", "Signals: runs of bins at least threshold_db above the noise floor, the outer 5% of the band left out (filter roll-off). A peak exactly at centre_hz may be the radio's own DC offset. on_fraction is the share of waterfall rows in which the signal was present: near 1 for carriers, less for bursts and speech."},
    };
    if (!got.cutShort.empty()) o.emplace_back("cut_short", got.cutShort);
    if (total > 60) o.emplace_back("signals_note", "only the 60 strongest are listed");
    return {dump(Json(std::move(o))), im.png()};
}


std::string newRecordingName(const RadioAccess& a)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(a.filesDir, ec);
    std::vector<fs::directory_entry> old;
    for (auto& e : fs::directory_iterator(a.filesDir, ec))
        if (e.path().extension() == ".sigmf-data") old.push_back(e);
    std::sort(old.begin(), old.end(), [](auto& x, auto& y) { return x.last_write_time() > y.last_write_time(); });
    for (size_t i = KeptRecordings - 1; i < old.size(); i++) {
        fs::remove(old[i].path(), ec);
        fs::path meta = old[i].path();
        fs::remove(meta.replace_extension(".sigmf-meta"), ec);
    }
    const auto ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    char tail[16];
    std::snprintf(tail, sizeof tail, "-%04x", unsigned(ns / 1000) & 0xFFFF);
    return "oss-" + utc(ns, true) + tail;
}

Result captureIq(const Call& call, const RadioAccess& a)
{
    const Json& args = call.args;
    const double seconds_ = argNumber(args, "seconds", 1, 0.01, 600);
    Session s;
    s.open(a);
    const oss::Fields asked = tuningFrom(args, a);
    const double rate = rateFor(s, asked);
    const double centre = std::atof(field(asked, "centre_hz").empty() ? field(s.state, "centre_hz").c_str() : field(asked, "centre_hz").c_str());
    const double want = args.get("frequency_hz") && args.get("frequency_hz")->isNumber() ? args.get("frequency_hz")->number() : centre;
    const double bw = argNumber(args, "bandwidth_hz", rate, 100, rate);
    if (std::fabs(want - centre) + bw / 2 > rate / 2 + 1)
        throw ToolError{"frequency_hz +- bandwidth_hz/2 is outside the band the radio receives (" + std::to_string(int64_t(centre - rate / 2)) + ".." + std::to_string(int64_t(centre + rate / 2)) + " Hz); retune with centre_hz"};
    const int decim = std::max(1, int(std::floor(rate * 0.9 / bw)));
    const bool shifted = decim > 1 || std::fabs(want - centre) > 0.5;
    const double outRate = rate / decim;
    uint64_t outWant = uint64_t(outRate * seconds_);
    std::string note;
    if (outWant > MaxRecordingSamples) {
        outWant = MaxRecordingSamples;
        char b[200];
        std::snprintf(b, sizeof b, "a recording holds at most %zu samples (%.1f s at %.0f samples/s); ask for a narrower bandwidth_hz for longer", MaxRecordingSamples, double(outWant) / outRate, outRate);
        note = b;
    }
    const std::string name = newRecordingName(a);
    const std::string dataPath = a.filesDir + "/" + name + ".sigmf-data", metaPath = a.filesDir + "/" + name + ".sigmf-meta";
    std::FILE* out = std::fopen(dataPath.c_str(), "wb");
    if (!out) throw ToolError{"cannot write " + dataPath};
    std::optional<Ddc> ddc;
    if (shifted) ddc.emplace(want - centre, rate, decim);
    std::vector<oss::cfloat> y;
    uint64_t written = 0;
    double power = 0, peak = 0;
    auto keep = [&](const oss::cfloat* p, size_t n) {
        n = size_t(std::min<uint64_t>(n, outWant - written));
        std::fwrite(p, sizeof(oss::cfloat), n, out);
        for (size_t i = 0; i < n; i++) { const double q = std::norm(std::complex<double>(p[i].real(), p[i].imag())); power += q; peak = std::max(peak, q); }
        written += n;
    };
    Capture c;
    try {
        // decimating needs the filter's length more input before the first output
        c = stream(s, asked, outWant * uint64_t(decim) + (shifted ? 2048 + 16 * uint64_t(decim) : 0), [&](const oss::cfloat* x, size_t n) {
            if (!ddc) { keep(x, n); return; }
            y.clear();
            ddc->push(x, n, y);
            keep(y.data(), y.size());
        });
    } catch (...) {
        std::fclose(out);
        std::remove(dataPath.c_str());
        throw;
    }
    std::fclose(out);
    const double realCentre = std::atof(field(c.state, "centre_hz").c_str()) + (want - centre);
    const Json meta = Json(JsonObject{
        {"global", Json(JsonObject{
            {"core:datatype", "cf32_le"}, {"core:sample_rate", outRate}, {"core:version", "1.0.0"},
            {"core:hw", field(s.info, "device") + " " + field(s.info, "serial")},
            {"core:recorder", field(s.info, "server") + " MCP"},
            {"core:description", "radio centre " + field(c.state, "centre_hz") + " Hz at " + field(c.state, "rate") + " samples/s, att_db=" + field(c.state, "att_db") +
                                 " agc=" + field(c.state, "agc") + " lna=" + field(c.state, "lna") + " quality=" + field(c.state, "quality") +
                                 (shifted ? ", shifted and decimated by " + std::to_string(decim) : std::string())},
        })},
        {"captures", Json(JsonArray{Json(JsonObject{{"core:sample_start", 0}, {"core:frequency", realCentre}, {"core:datetime", utc(c.firstTimeNs)}})})},
        {"annotations", Json(JsonArray{})},
    });
    if (std::FILE* m = std::fopen(metaPath.c_str(), "w")) { const std::string t = dump(meta); std::fwrite(t.data(), 1, t.size(), m); std::fclose(m); }
    const std::string fetch = a.needsToken ? " with the header 'Authorization: Bearer TOKEN' (the server's web token)" : "";
    JsonObject o = {
        {"data_url", a.filesUrl + "/" + name + ".sigmf-data"},
        {"meta_url", a.filesUrl + "/" + name + ".sigmf-meta"},
        {"download", "The recording stays on the server; fetch it over HTTP" + fetch + ", for example: curl -o " + name + ".sigmf-data " + a.filesUrl + "/" + name + ".sigmf-data. The server keeps the last " + std::to_string(KeptRecordings) + " recordings."},
        {"format", "SigMF: complex float32 little-endian (I, Q) pairs, full scale 1.0. In Python: numpy.fromfile(path, numpy.complex64)"},
        {"samples", written}, {"seconds", double(written) / outRate},
        {"centre_hz", realCentre}, {"sample_rate", outRate},
        {"radio_centre_hz", std::atof(field(c.state, "centre_hz").c_str())}, {"radio_rate", std::atof(field(c.state, "rate").c_str())},
        {"att_db", std::atof(field(c.state, "att_db").c_str())},
        {"start_utc", utc(c.firstTimeNs)},
        {"mean_power_dbfs", written ? std::round(10 * std::log10(power / double(written) + 1e-30) * 10) / 10 : 0},
        {"peak_power_dbfs", std::round(10 * std::log10(peak + 1e-30) * 10) / 10},
        {"radio_noise_floor_dbfs", std::round(c.floorDb * 10) / 10},
        {"clipped_samples", c.clipped}, {"samples_lost_by_radio", c.radioLost}, {"gaps", c.gaps},
    };
    if (shifted) o.emplace_back("filter", "shifted to 0 Hz and decimated by " + std::to_string(decim) + "; the inner 90% of sample_rate is passed flat");
    if (!c.cutShort.empty()) note += (note.empty() ? "" : "; ") + c.cutShort;
    if (!note.empty()) o.emplace_back("cut_short", note);
    return {dump(Json(std::move(o)))};
}

Json parseOr(const std::string& text)
{
    auto j = JsonParser(text).parse();
    return j ? *j : Json(text);
}

Json schema(JsonObject props)
{
    return Json(JsonObject{{"type", "object"}, {"properties", Json(std::move(props))}});
}
Json prop(const char* type, const char* about) { return Json(JsonObject{{"type", type}, {"description", about}}); }

JsonObject tuningProps()
{
    return {
        {"centre_hz", prop("number", "Retune the radio's centre frequency first (Hz). This changes the radio for everyone listening, and it stays there.")},
        {"rate", prop("number", "Change the sample rate first (one of the radio's rates). Also stays.")},
        {"att_db", prop("number", "Change the attenuator first (one of att_db).")},
        {"agc", prop("boolean", "Radio AGC on or off first.")},
        {"lna", prop("boolean", "Preamp on or off first.")},
    };
}

Json toolList()
{
    JsonObject spectrum = tuningProps();
    spectrum.emplace_back("seconds", prop("number", "How long to listen (default 2, at most 30)."));
    spectrum.emplace_back("fft_size", prop("number", "FFT length, rounded up to a power of 2 (default 4096). The resolution is rate / fft_size."));
    spectrum.emplace_back("threshold_db", prop("number", "How far above the noise floor a signal must be to be listed (default 10)."));
    JsonObject capture = tuningProps();
    capture.emplace_back("seconds", prop("number", "How long to record (default 1). A recording holds at most 4 194 304 samples; a narrower bandwidth_hz gives longer ones."));
    capture.emplace_back("frequency_hz", prop("number", "Centre of the piece to record (Hz, within the band). Default: the radio's centre."));
    capture.emplace_back("bandwidth_hz", prop("number", "Width to record (Hz). Default: the whole band. Narrower: the piece is shifted to 0 Hz, filtered and decimated."));
    return Json(JsonArray{
        Json(JsonObject{{"name", "radio_info"},
                        {"description", "What this OpenSpyServer's radio is and can do (model, frequency range, sample rates, attenuator steps, AGC, preamp, bits) and its settings now. Call it first, and before writing code for the radio."},
                        {"inputSchema", schema({})}}),
        Json(JsonObject{{"name", "spectrum"},
                        {"description", "Listens for a few seconds and returns the band: a picture (averaged spectrum above a waterfall) and a list of the signals found, with frequency, bandwidth, strength above the noise and how steadily each was present. Can retune the radio first. Use it to see what is on a band."},
                        {"inputSchema", schema(std::move(spectrum))}}),
        Json(JsonObject{{"name", "capture_iq"},
                        {"description", "Records IQ samples, the whole band or a narrower piece of it, to a SigMF recording on the server and returns its download URL, settings and levels. Can retune first. Use it to look closer at a signal with code (FFT, demodulation, symbol rates)."},
                        {"inputSchema", schema(std::move(capture))}}),
        Json(JsonObject{{"name", "clients"},
                        {"description", "Who is connected now: each client's name, protocol, address and rough location, where it listens, its data rate and daily budget, and the server's recent events. For monitoring."},
                        {"inputSchema", schema({})}}),
        Json(JsonObject{{"name", "usage"},
                        {"description", "How the server has been used: the outside visitors of the last 24 hours and where they are, and listening time by hour of day and frequency band over 7, 30 or 90 days."},
                        {"inputSchema", schema({{"days", prop("number", "7, 30 or 90 (default 7).")}})}}),
    });
}

std::string rpc(const Json& id, const char* key, Json value)
{
    return dump(Json(JsonObject{{"jsonrpc", "2.0"}, {"id", id}, {key, std::move(value)}}));
}

} // namespace

bool parse(const std::string& body, Call& out, std::string& error)
{
    auto msg = JsonParser(body).parse();
    if (!msg || !msg->object()) { error = msg && msg->array() ? "batches are not supported" : "not a JSON-RPC message"; return false; }
    const Json* m = msg->get("method");
    if (!m || !m->isString()) {
        // a response from the client to a request this server never makes
        out.notification = true;
        return true;
    }
    out.method = m->string();
    if (const Json* id = msg->get("id")) out.id = *id; else out.notification = true;
    out.params = msg->get("params") ? *msg->get("params") : Json(JsonObject{});
    if (out.method == "tools/call") {
        out.tool = out.params.get("name") ? out.params.get("name")->string() : std::string();
        const Json* a = out.params.get("arguments");
        out.args = a && a->object() ? *a : Json(JsonObject{});
    }
    return true;
}

bool isTool(const Call& c, const char* name) { return c.method == "tools/call" && c.tool == name; }
bool needsRadio(const Call& c) { return isTool(c, "radio_info") || isTool(c, "spectrum") || isTool(c, "capture_iq"); }

std::string errorAnswer(const Json& id, int code, const std::string& message)
{
    return rpc(id, "error", Json(JsonObject{{"code", code}, {"message", message}}));
}

std::string answer(const Call& c)
{
    if (c.method == "initialize") {
        const std::string asked = c.params.get("protocolVersion") ? c.params.get("protocolVersion")->string() : std::string();
        const bool known = asked == "2025-06-18" || asked == "2025-03-26" || asked == "2024-11-05";
        return rpc(c.id, "result", Json(JsonObject{
            {"protocolVersion", known ? asked : "2025-06-18"},
            {"capabilities", Json(JsonObject{{"tools", Json(JsonObject{})}})},
            {"serverInfo", Json(JsonObject{{"name", "openspyserver"}, {"version", OSS_VERSION}})},
            {"instructions", "Tools for an OpenSpyServer software-defined radio. Call radio_info first to learn what the radio can do. spectrum shows "
                             "the band as a picture and a list of signals; capture_iq records samples for closer analysis with code; clients and usage "
                             "show who uses the server. Retuning (centre_hz, rate, att_db, agc, lna) changes the radio for everyone connected."},
        }));
    }
    if (c.method == "ping") return rpc(c.id, "result", Json(JsonObject{}));
    if (c.method == "tools/list") return rpc(c.id, "result", Json(JsonObject{{"tools", toolList()}}));
    if (c.method == "tools/call") return errorAnswer(c.id, -32602, "no tool is called " + c.tool);
    return errorAnswer(c.id, -32601, "no method " + c.method);
}

std::string toolAnswer(const Json& id, const Result& r)
{
    JsonArray content = {Json(JsonObject{{"type", "text"}, {"text", r.text}})};
    if (!r.png.empty()) content.push_back(Json(JsonObject{{"type", "image"}, {"data", base64(r.png)}, {"mimeType", "image/png"}}));
    return rpc(id, "result", Json(JsonObject{{"content", Json(std::move(content))}, {"isError", r.failed}}));
}

Result runRadioTool(const Call& c, const RadioAccess& a)
{
    try {
        if (c.tool == "radio_info") return radioInfo(c, a);
        if (c.tool == "spectrum") return toolSpectrum(c.args, a);
        if (c.tool == "capture_iq") return captureIq(c, a);
        return {"no tool is called " + c.tool, {}, true};
    } catch (const ToolError& e) {
        return {e.text, {}, true};
    } catch (const std::exception& e) {
        return {std::string("the tool failed: ") + e.what(), {}, true};
    }
}

Result clients(const std::string& stateJson, const std::string& usageJson)
{
    const Json st = parseOr(stateJson);
    JsonArray list;
    if (const Json* cl = st.get("clients"); cl && cl->array())
        for (Json c : *cl->array()) { c.erase("tx_history"); c.erase("history_step_sec"); list.push_back(c); }
    JsonObject o;
    for (const char* k : {"device", "radio_running", "centre_hz", "rate", "total_tx_mbps", "stream_mbps", "bits_per_sample", "allow_control"})
        if (const Json* v = st.get(k)) o.emplace_back(k, *v);
    o.emplace_back("clients", Json(std::move(list)));
    if (const Json* ev = st.get("events")) o.emplace_back("recent_events", *ev);
    o.emplace_back("daily_budgets", parseOr(usageJson));
    o.emplace_back("notes", "peer: the client's address; place: its rough location from the address; tuned_hz: where it listens; home: whether it is in "
                            "the home network; can_control: whether it tunes the radio; samples_today and budget_used: against the daily budget for outside "
                            "listeners. The MCP's own connection, named \"MCP (AI assistant)\", appears while radio_info, spectrum or capture_iq runs.");
    return {dump(Json(std::move(o)))};
}

Result usage(const std::string& visitorsJson, const std::string& listeningJson, int days)
{
    return {dump(Json(JsonObject{
        {"visitors_last_24h", parseOr(visitorsJson)},
        {"listening_days", days},
        {"listening", parseOr(listeningJson)},
        {"notes", "visitors: the outside addresses that connected in the last 24 hours, what came of each, and where they are. listening: time spent listening by hour of day and frequency band, as the status page's chart has it."},
    }))};
}

int usageDays(const Call& c)
{
    const double d = c.args.get("days") ? c.args.get("days")->number(7) : 7;
    return d <= 7 ? 7 : d <= 30 ? 30 : 90;
}

bool safeFileName(const std::string& name)
{
    if (name.empty() || name.size() > 100 || name[0] == '.') return false;
    for (char ch : name) if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '.' && ch != '_' && ch != '-') return false;
    return true;
}

} // namespace oss::mcp
