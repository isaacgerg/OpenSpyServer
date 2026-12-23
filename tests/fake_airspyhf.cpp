// SPDX-License-Identifier: AGPL-3.0-only
// Stands in for libairspyhf: two HF+ receivers that hear a carrier at 7 100 000 Hz. Orders: "unplug" ends the stream
// and leaves none, "gap" loses 500 samples once, "no-open", "no-rate" and "no-start" make that step fail.
#include "fakeradio.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <random>
#include <thread>
#include <vector>
#include <libairspyhf/airspyhf.h>

struct airspyhf_device_t { std::atomic<double> centre{0}; uint32_t rate = 768000; std::atomic<bool> run{false}; std::thread feeder; uint64_t serial = 0; };

namespace {
airspyhf_device_t dev;
constexpr uint64_t Serials[] = {0x1111222233334444, 0xAAAABBBBCCCCDDDD};

void feed(airspyhf_sample_block_cb_fn cb, void* ctx)
{
    constexpr int N = 4096;
    std::vector<airspyhf_complex_float_t> x(N);
    std::mt19937 gen(1);
    std::normal_distribution<float> noise(0, 0.0005f);
    const double rate = dev.rate;
    uint64_t n = 0;
    const auto began = std::chrono::steady_clock::now();
    while (dev.run) {
        if (ordered("unplug")) { dev.run = false; return; }
        airspyhf_transfer_t t{&dev, ctx, x.data(), N, 0};
        if (once("gap")) { t.dropped_samples = 500; n += 500; }
        const double offset = 7.1e6 - dev.centre;
        for (int k = 0; k < N; k++) {
            const double phase = 2 * M_PI * std::fmod(offset * double(n + uint64_t(k)) / rate, 1.0), a = std::abs(offset) < rate / 2 ? 0.25 : 0;
            x[size_t(k)] = {float(a * std::cos(phase)) + noise(gen), float(a * std::sin(phase)) + noise(gen)};
        }
        cb(&t);
        n += N;
        std::this_thread::sleep_until(began + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(double(n) / rate)));
    }
}
int open(airspyhf_device_t** d, uint64_t serial)
{
    if (ordered("unplug") || ordered("no-open")) return AIRSPYHF_ERROR;
    dev.serial = serial;
    *d = &dev;
    note("open %016llx", (unsigned long long)serial);
    return AIRSPYHF_SUCCESS;
}
}

extern "C" {
void airspyhf_lib_version(airspyhf_lib_version_t* v) { *v = {1, 8, 1}; }
int airspyhf_open(airspyhf_device_t** d) { return open(d, Serials[0]); }
int airspyhf_open_sn(airspyhf_device_t** d, uint64_t serial)
{
    for (uint64_t s : Serials) if (s == serial) return open(d, s);
    return AIRSPYHF_ERROR;
}
int airspyhf_close(airspyhf_device_t*) { note("close"); return AIRSPYHF_SUCCESS; }
int airspyhf_version_string_read(airspyhf_device_t*, char* s, uint8_t) { std::strcpy(s, "R5.0.0-CD"); return AIRSPYHF_SUCCESS; }
int airspyhf_board_partid_serialno_read(airspyhf_device_t* d, airspyhf_read_partid_serialno_t* id)
{
    *id = {1, {uint32_t(d->serial >> 32), uint32_t(d->serial), 0, 0x12345678}};
    return AIRSPYHF_SUCCESS;
}
int airspyhf_get_samplerates(airspyhf_device_t*, uint32_t* r, uint32_t n)
{
    const uint32_t all[] = {912000, 768000, 384000, 192000};
    if (n == 0) *r = 4; else std::memcpy(r, all, sizeof all);
    return AIRSPYHF_SUCCESS;
}
int airspyhf_set_samplerate(airspyhf_device_t* d, uint32_t r) { if (ordered("no-rate")) return AIRSPYHF_ERROR; d->rate = r; note("rate %u", r); return AIRSPYHF_SUCCESS; }
int airspyhf_get_att_steps(airspyhf_device_t*, void* out, uint32_t n)
{
    if (n == 0) { const uint32_t count = 9; std::memcpy(out, &count, sizeof count); return AIRSPYHF_SUCCESS; }
    for (uint32_t i = 0; i < n; i++) static_cast<float*>(out)[i] = float(i) * 6;
    return AIRSPYHF_SUCCESS;
}
int airspyhf_start(airspyhf_device_t* d, airspyhf_sample_block_cb_fn cb, void* ctx)
{
    if (ordered("no-start")) return AIRSPYHF_ERROR;
    if (d->feeder.joinable()) d->feeder.join();
    d->run = true;
    d->feeder = std::thread(feed, cb, ctx);
    note("start");
    return AIRSPYHF_SUCCESS;
}
int airspyhf_stop(airspyhf_device_t* d) { d->run = false; if (d->feeder.joinable()) d->feeder.join(); note("stop"); return AIRSPYHF_SUCCESS; }
int airspyhf_is_streaming(airspyhf_device_t* d) { return d->run; }
int airspyhf_set_freq_double(airspyhf_device_t* d, double hz) { d->centre = hz; note("centre %.0f", hz); return AIRSPYHF_SUCCESS; }
int airspyhf_set_hf_att(airspyhf_device_t*, uint8_t i) { note("att %d", int(i)); return AIRSPYHF_SUCCESS; }
int airspyhf_set_hf_agc(airspyhf_device_t*, uint8_t on) { note("agc %d", int(on)); return AIRSPYHF_SUCCESS; }
int airspyhf_set_hf_lna(airspyhf_device_t*, uint8_t on) { note("lna %d", int(on)); return AIRSPYHF_SUCCESS; }
}
