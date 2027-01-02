// SPDX-License-Identifier: AGPL-3.0-only
// oss-cli: a command-line client for an OpenSpyServer. Shows what the server and its radio are, streams for a
// while, reports the stream second by second and in a summary line, and can save the samples.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <oss/client.h>
#include <oss/packing.h>

using namespace std::chrono;

static void usage()
{
    std::printf(
        "oss-cli HOST[:PORT] [options]\n"
        "Connects to an OpenSpyServer, streams for a while, and reports how the stream did.\n\n"
        "  --rate N          sample rate (must be one the radio supports)\n"
        "  --centre HZ       centre frequency\n"
        "  --quality Q       floor:N (round N dB below the noise floor) or bits:N (fixed N-bit samples)\n"
        "  --att DB          attenuator        --agc 0|1    radio AGC        --lna 0|1    preamp\n"
        "  --coder rice|arith|arith2  how the server codes each block's numbers (default rice)\n"
        "  --wrap none|zstd|xz        what it compresses the coded block with (default none)\n"
        "  --lossy none|pns           opt into a lossy representation (default none)\n"
        "  --pns-db DB                PNS active-bin threshold above noise floor in dB (1..20, default 5)\n"
        "  --iq-quality Q             per-client quality override (floor:-9..40 or bits:4..24)\n"
        "  --seconds S       how long to stream (default 10; 0 just prints the server's Info and State)\n"
        "  --out FILE        save the samples as 32-bit float I/Q pairs (.cf32)\n"
        "  --times FILE      save one line per block: sample index, server time (ns since 1970), samples, epoch, flags\n"
        "  --quiet           print only the summary line\n"
        "  --version         print the version and end\n");
}

static std::string field(const oss::Fields& f, const char* key) { auto* v = oss::find(f, key); return v ? *v : std::string(); }

int main(int argc, char** argv)
{
    if (argc < 2 || !std::strcmp(argv[1], "--help") || !std::strcmp(argv[1], "-h")) { usage(); return argc < 2 ? 2 : 0; }
    if (!std::strcmp(argv[1], "--version")) { std::printf("oss-cli %s (protocol %d..%d)\n", OSS_VERSION, oss::ProtocolVersionMin, oss::ProtocolVersionMax); return 0; }
    std::string host = argv[1];
    uint16_t port = oss::DefaultPort;
    if (const size_t colon = host.rfind(':'); colon != std::string::npos) { port = uint16_t(std::atoi(host.c_str() + colon + 1)); host.resize(colon); }
    oss::Fields settings = {{"name", "oss-cli"}};
    double seconds = 10;
    std::string outPath, timesPath;
    bool quiet = false;
    for (int i = 2; i < argc; i++) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string { if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); } return argv[++i]; };
        if (a == "--rate") settings.emplace_back("rate", value());
        else if (a == "--centre") settings.emplace_back("centre_hz", value());
        else if (a == "--quality") settings.emplace_back("quality", value());
        else if (a == "--att") settings.emplace_back("att_db", value());
        else if (a == "--agc") settings.emplace_back("agc", value());
        else if (a == "--lna") settings.emplace_back("lna", value());
        else if (a == "--coder" || a == "--wrap") {
            const std::string name = value();
            const bool coder = a == "--coder";
            if (!(coder ? oss::coderId(name) : oss::wrapId(name))) { std::fprintf(stderr, "there is no %s %s (see --help)\n", a.c_str(), name.c_str()); return 2; }
            settings.emplace_back(coder ? "iq_coder" : "iq_wrap", name);
        }
        else if (a == "--lossy") {
            const std::string name = value();
            if (!oss::lossyId(name)) { std::fprintf(stderr, "there is no --lossy %s (see --help)\n", name.c_str()); return 2; }
            settings.emplace_back("iq_rep", name);
        }
        else if (a == "--pns-db") settings.emplace_back("iq_pns_db", value());
        else if (a == "--iq-quality") settings.emplace_back("iq_quality", value());
        else if (a == "--seconds") seconds = std::atof(value().c_str());
        else if (a == "--out") outPath = value();
        else if (a == "--times") timesPath = value();
        else if (a == "--quiet") quiet = true;
        else { std::fprintf(stderr, "unknown option %s (see --help)\n", a.c_str()); return 2; }
    }

    // what this program can decode, which the server has to hear before a packing can be chosen
    const std::string coders = std::string(oss::coderName(oss::CoderRice)) + "," + oss::coderName(oss::CoderArith) + "," + oss::coderName(oss::CoderArith2);
    std::string wraps = oss::wrapName(oss::WrapNone);
    for (const auto& w : oss::systemPacking().wrappers) wraps += std::string(",") + w.name;
    const std::string lossy = std::string(oss::lossyName(0)) + "," + oss::lossyName(oss::CodecPns);

    oss::Client client;
    if (!client.connect(host, port)) { std::fprintf(stderr, "%s\n", client.error().c_str()); return 1; }
    if (!client.hello({{"name", "oss-cli"},
                       {"proto_min", std::to_string(oss::ProtocolVersionMin)},
                       {"proto_max", std::to_string(oss::ProtocolVersionMax)},
                       {"caps", oss::formatHexCaps(oss::CapTlv | oss::CapPing | oss::CapCodecV2)},
                       {"iq_coders", coders},
                       {"iq_wraps", wraps},
                       {"iq_lossy", lossy}})) {
        std::fprintf(stderr, "%s\n", client.error().c_str());
        return 1;
    }
    std::FILE* out = outPath.empty() ? nullptr : std::fopen(outPath.c_str(), "wb");
    if (!outPath.empty() && !out) { std::fprintf(stderr, "cannot write %s\n", outPath.c_str()); return 1; }
    std::FILE* times = timesPath.empty() ? nullptr : std::fopen(timesPath.c_str(), "w");
    if (!timesPath.empty() && !times) { std::fprintf(stderr, "cannot write %s\n", timesPath.c_str()); return 1; }

    oss::Fields info, state, status;
    bool sent = false;
    uint64_t samples = 0, codedBytes = 0, blocks = 0, gaps = 0, radioLost = 0, queueDropped = 0, dropEvents = 0, clipped = 0;
    uint64_t secondSamples = 0, secondBytes = 0, expected = 0, wireAtFirst = 0;
    bool haveExpected = false;
    double longestGapMs = 0, maxQueueMs = 0, floorDb = 0, step = 0, rate = 0, ageMs = 0;
    int gapsOver100 = 0, second = 0;
    double decodeMs = 0;
    steady_clock::time_point firstBlock{}, lastBlock{}, lastReport{};
    std::vector<oss::cfloat> x;
    const auto connected = steady_clock::now();

    for (;;) {
        const auto now = steady_clock::now();
        if (seconds <= 0 && !info.empty() && !state.empty()) break;
        if (blocks && duration<double>(now - firstBlock).count() >= seconds) break;
        if (!blocks && duration<double>(now - connected).count() > seconds + 15) { std::fprintf(stderr, "no samples arrived\n"); break; }
        auto m = client.read(0.5);
        if (!m) { if (!client.connected()) { std::fprintf(stderr, "%s\n", client.error().c_str()); break; } continue; }
        const std::string text(m->payload.begin(), m->payload.end());
        switch (m->type) {
        case oss::Msg::Info:
            info = oss::parseFields(text);
            if (!quiet) { std::printf("server:\n"); for (auto& [k, v] : info) std::printf("  %-15s %s\n", k.c_str(), v.c_str()); }
            break;
        case oss::Msg::State:
            state = oss::parseFields(text);
            rate = std::atof(field(state, "rate").c_str());
            if (!quiet) {
                std::printf("state:");
                for (auto& [k, v] : state) std::printf(" %s=%s", k.c_str(), v.c_str());
                std::printf("\n");
            }
            if (!sent && seconds > 0) { settings.emplace_back("streaming", "1"); client.send(settings); sent = true; }
            break;
        case oss::Msg::Notice: {
            const auto f = oss::parseFields(text);
            std::fprintf(stderr, "%s: %s\n", field(f, "level").c_str(), field(f, "text").c_str());
            break;
        }
        case oss::Msg::Status:
            status = oss::parseFields(text);
            maxQueueMs = std::max(maxQueueMs, std::atof(field(status, "queue_ms").c_str()));
            break;
        case oss::Msg::Dropped: {
            oss::DropNotice d;
            if (oss::readDropNotice(m->payload.data(), m->payload.size(), d)) {
                queueDropped += d.count; dropEvents++;
                if (haveExpected && d.firstIndex == expected) expected += d.count;
                std::fprintf(stderr, "left out by the server for this client: %llu samples from sample %llu\n", (unsigned long long)d.count, (unsigned long long)d.firstIndex);
            }
            break;
        }
        case oss::Msg::Iq: {
            oss::IqHeader h;
            const auto received = steady_clock::now();
            if (!oss::decodeIq(m->payload.data(), m->payload.size(), h, x, &oss::systemPacking())) { std::fprintf(stderr, "a block could not be decoded\n"); break; }
            const auto arrived = steady_clock::now();
            decodeMs += duration<double, std::milli>(arrived - received).count();
            if (!blocks) { firstBlock = lastReport = arrived; wireAtFirst = client.bytesReceived(); }
            else {
                const double gapMs = duration<double, std::milli>(arrived - lastBlock).count();
                longestGapMs = std::max(longestGapMs, gapMs);
                if (gapMs > 100) gapsOver100++;
            }
            lastBlock = arrived;
            if (haveExpected && h.sampleIndex != expected && !(h.flags & oss::IqGap)) gaps++;       // unannounced: must not happen
            if (blocks && (h.flags & oss::IqGap)) gaps++;
            expected = h.sampleIndex + h.count; haveExpected = true;
            blocks++; samples += h.count; codedBytes += m->payload.size() + oss::MsgHeaderSize;
            secondSamples += h.count; secondBytes += m->payload.size() + oss::MsgHeaderSize;
            radioLost += h.lostBefore; clipped += h.clipped;
            floorDb = h.floorDb; step = h.step;
            const double nowNs = double(duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count());
            if (rate > 0) ageMs = (nowNs - double(h.timeNs)) / 1e6 - 1000.0 * h.count / rate;
            if (out) std::fwrite(x.data(), sizeof(oss::cfloat), x.size(), out);
            if (times) std::fprintf(times, "%llu %lld %u %u %u\n", (unsigned long long)h.sampleIndex, (long long)h.timeNs, h.count, h.epoch, unsigned(h.flags));
            if (duration<double>(arrived - lastReport).count() >= 1.0) {
                const double dt = duration<double>(arrived - lastReport).count();
                if (!quiet)
                    std::printf("%3d s  %8.0f S/s  %6.2f Mbit/s  %5.2f bits/sample  floor %6.1f dBFS  step %.2e  behind %4.0f ms  lost: radio %llu, link %llu\n",
                                ++second, double(secondSamples) / dt, 8e-6 * double(secondBytes) / dt, 8.0 * double(secondBytes) / double(secondSamples),
                                floorDb, step, ageMs, (unsigned long long)radioLost, (unsigned long long)queueDropped);
                secondSamples = secondBytes = 0;
                lastReport = arrived;
            }
            break;
        }
        default: break;
        }
    }
    if (out) std::fclose(out);
    if (times) std::fclose(times);
    if (blocks) {
        const double took = std::max(1e-9, duration<double>(lastBlock - firstBlock).count());
        std::printf("summary: seconds=%.1f rate=%.0f samples=%llu samples_per_second=%.0f mbit=%.3f wire_mbit=%.3f bits_per_sample=%.2f blocks=%llu gaps=%llu "
                    "radio_lost=%llu link_dropped=%llu drop_events=%llu longest_arrival_gap_ms=%.0f arrival_gaps_over_100ms=%d clipped=%llu "
                    "floor_db=%.1f step=%.3g max_queue_ms=%.0f behind_ms=%.0f throttled=%s cpu_temp_c=%s wifi_dbm=%s packing=%s+%s decode_ms=%.3f\n",
                    took, rate, (unsigned long long)samples, double(samples) / took, 8e-6 * double(codedBytes) / took,
                    8e-6 * double(client.bytesReceived() - wireAtFirst) / took, 8.0 * double(codedBytes) / double(samples),
                    (unsigned long long)blocks, (unsigned long long)gaps, (unsigned long long)radioLost, (unsigned long long)queueDropped,
                    (unsigned long long)dropEvents, longestGapMs, gapsOver100, (unsigned long long)clipped, floorDb, step, maxQueueMs, ageMs,
                    field(status, "throttled").c_str(), field(status, "cpu_temp_c").c_str(), field(status, "wifi_dbm").c_str(),
                    // as State confirmed it; a server that says nothing of packing sends rice and none
                    oss::find(state, "iq_coder") ? field(state, "iq_coder").c_str() : "rice",
                    oss::find(state, "iq_wrap") ? field(state, "iq_wrap").c_str() : "none", decodeMs / double(blocks));
    }
    return blocks || seconds <= 0 ? 0 : 1;
}
