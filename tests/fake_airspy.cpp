// SPDX-License-Identifier: AGPL-3.0-only
// Stands in for libairspy: an Airspy R2 and an Airspy Mini, which hear a carrier at 100 100 000 Hz. While the order
// "unplug" stands, none is there and a stream ends; "busy" makes the first one fail to open; "gap" loses 500 samples
// once; "no-open", "no-rate" and "no-start" make that step fail.
#include "fakeradio.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

namespace {
struct Transfer { void* device; void* ctx; void* samples; int sample_count; uint64_t dropped_samples; int sample_type; };
using BlockCallback = int (*)(Transfer*);
struct Model { uint64_t serial; const char* firmware; uint32_t rates[2]; };
constexpr Model Models[] = {
    {0x1234567800000001, "AirSpy NOS v1.0.0-rc10-6-g4008185 2020-05-08", {10000000, 2500000}},
    {0x89ABCDEF00000002, "AirSpy MINI v1.0.0-rc10-6-g4008185 2020-05-08", {6000000, 3000000}},
};
struct Dev { const Model* model = &Models[0]; std::atomic<double> centre{0}; std::atomic<uint32_t> rate{0}; std::atomic<bool> run{false}; std::thread feeder; } dev;

void feed(BlockCallback cb, void* ctx)
{
    constexpr int N = 16384;
    std::vector<std::complex<float>> x(N);
    std::mt19937 gen(1);
    std::normal_distribution<float> noise(0, ordered("quiet") ? 1e-9f : 0.0005f);
    std::vector<float> hiss(65536);
    for (float& h : hiss) h = noise(gen);
    const double rate = dev.rate;
    uint64_t n = 0;
    const auto began = std::chrono::steady_clock::now();
    while (dev.run) {
        if (ordered("unplug")) { dev.run = false; return; }
        Transfer t{&dev, ctx, x.data(), N, 0, 0};
        if (once("gap")) { t.dropped_samples = 500; n += 500; }
        const double offset = 100.1e6 - dev.centre, a = std::abs(offset) < rate / 2 ? 0.25 : 0;
        // The carrier's phase is worked out afresh for each block and turned on from there, which is quick enough at 10 MS/s.
        std::complex<double> z = std::polar(a, 2 * M_PI * std::fmod(offset * double(n) / rate, 1.0));
        const std::complex<double> turn = std::polar(1.0, 2 * M_PI * offset / rate);
        for (int k = 0; k < N; k++) {
            const size_t at = gen() % hiss.size();
            x[size_t(k)] = {float(z.real()) + hiss[at], float(z.imag()) + hiss[hiss.size() - 1 - at]};
            z *= turn;
        }
        cb(&t);
        n += N;
        std::this_thread::sleep_until(began + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(double(n) / rate)));
    }
}
}

extern "C" {
void airspy_lib_version(uint32_t* v) { v[0] = 1; v[1] = 0; v[2] = 11; }
int airspy_list_devices(uint64_t* serials, int count)
{
    if (ordered("unplug")) return 0;
    int n = 0;
    for (const Model& m : Models) if (n < count) serials[n++] = m.serial;
    return n;
}
int airspy_open_sn(void** d, uint64_t serial)
{
    if (ordered("unplug") || ordered("no-open") || (serial == Models[0].serial && ordered("busy"))) return -1000;
    for (const Model& m : Models)
        if (m.serial == serial) { dev.model = &m; *d = &dev; note("open %016llX", (unsigned long long)serial); return 0; }
    return -5;
}
int airspy_close(void*) { note("close"); return 0; }
int airspy_version_string_read(void*, char* s, uint8_t length) { std::snprintf(s, length, "%s", dev.model->firmware); return 0; }
int airspy_board_partid_serialno_read(void*, uint32_t* id)
{
    // part_id[2], then serial_no[4], of which the library's own tools show the last two
    const uint32_t all[6] = {0x6906002B, 0x00000030, 0, 0, uint32_t(dev.model->serial >> 32), uint32_t(dev.model->serial)};
    std::memcpy(id, all, sizeof all);
    return 0;
}
int airspy_get_samplerates(void*, uint32_t* r, uint32_t n)
{
    if (n == 0) *r = 2; else std::memcpy(r, dev.model->rates, sizeof dev.model->rates);
    return 0;
}
int airspy_set_samplerate(void*, uint32_t r)
{
    if (ordered("no-rate") || r >= 2) return -2;
    dev.rate = dev.model->rates[r];
    note("rate %u", dev.rate.load());
    return 0;
}
int airspy_set_sample_type(void*, int type) { note("sample-type %d", type); return type == 0 ? 0 : -2; }
int airspy_start_rx(void*, BlockCallback cb, void* ctx)
{
    if (ordered("no-start") || dev.rate == 0) return -1000;
    if (dev.feeder.joinable()) dev.feeder.join();
    dev.run = true;
    dev.feeder = std::thread(feed, cb, ctx);
    note("start");
    return 0;
}
int airspy_stop_rx(void*) { dev.run = false; if (dev.feeder.joinable()) dev.feeder.join(); note("stop"); return 0; }
int airspy_is_streaming(void*) { return dev.run ? 1 : 0; }
int airspy_set_freq(void*, uint32_t hz) { dev.centre = hz; note("centre %u", hz); return 0; }
int airspy_set_linearity_gain(void*, uint8_t g) { note("linearity %d", int(g)); return 0; }
int airspy_set_lna_agc(void*, uint8_t on) { note("lna-agc %d", int(on)); return 0; }
int airspy_set_mixer_agc(void*, uint8_t on) { note("mixer-agc %d", int(on)); return 0; }
}
