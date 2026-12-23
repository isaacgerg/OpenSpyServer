// SPDX-License-Identifier: AGPL-3.0-only
// Stands in for librtlsdr: two receivers, an ordinary one and an RTL-SDR Blog V3, both with an R820T. They hear a
// carrier at 100 100 000 Hz, and through the HF input one at 7 100 000 Hz. While the order "unplug" stands, none is there;
// "no-open", "no-rate" and "no-start" make that step fail.
#include "fakeradio.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

namespace {
struct Dev { uint32_t index = 0; std::atomic<uint32_t> centre{0}, rate{2048000}; std::atomic<int> direct{0}; std::atomic<bool> reading{false}, cancelled{false}; } dev;
}

extern "C" {
uint32_t rtlsdr_get_device_count() { return ordered("unplug") ? 0 : 2; }
int rtlsdr_get_device_usb_strings(uint32_t i, char* maker, char* product, char* serial)
{
    std::strcpy(maker, i ? "RTLSDRBlog" : "Realtek");
    std::strcpy(product, i ? "Blog V3" : "RTL2838UHIDIR");
    std::strcpy(serial, i ? "77771111" : "00000001");
    return 0;
}
int rtlsdr_open(void** d, uint32_t i)
{
    if (ordered("no-open") || (i == 0 && ordered("busy"))) return -6;
    dev.index = i; dev.direct = 0; *d = &dev;
    note("open %u", i);
    return 0;
}
int rtlsdr_close(void*) { note("close"); return 0; }
int rtlsdr_set_center_freq(void*, uint32_t hz) { dev.centre = hz; note("centre %u", hz); return 0; }
int rtlsdr_set_sample_rate(void*, uint32_t r) { if (ordered("no-rate")) return -1; dev.rate = r; note("rate %u", r); return 0; }
int rtlsdr_get_tuner_type(void*) { return 5; }
int rtlsdr_get_tuner_gains(void*, int* g) { const int all[] = {0, 90, 207, 402, 496}; if (g) std::memcpy(g, all, sizeof all); return 5; }
int rtlsdr_set_tuner_gain(void*, int g) { note("gain %d", g); return 0; }
int rtlsdr_set_tuner_gain_mode(void*, int m) { note("manual %d", m); return 0; }
int rtlsdr_set_direct_sampling(void*, int on) { dev.direct = on; note("direct %d", on); return 0; }
int rtlsdr_reset_buffer(void*) { return 0; }
int rtlsdr_read_async(void*, void (*cb)(unsigned char*, uint32_t, void*), void* ctx, uint32_t, uint32_t bytes)
{
    if (ordered("no-start")) return -1;
    note("read %u", bytes);
    dev.cancelled = false;
    dev.reading = true;
    std::vector<unsigned char> b(bytes);
    uint64_t n = 0;
    std::mt19937 gen(1);
    std::normal_distribution<double> noise(0, ordered("quiet") ? 1e-9 : 1.5);
    std::vector<double> hiss(65536);
    for (double& h : hiss) h = noise(gen);
    const auto began = std::chrono::steady_clock::now();
    while (!dev.cancelled && !ordered("unplug")) {
        const double rate = dev.rate, offset = (dev.direct ? 7.1e6 : 100.1e6) - dev.centre;
        for (uint32_t i = 0; i < bytes / 2; i++) {
            const double phase = 2 * M_PI * std::fmod(offset * double(n + i) / rate, 1.0), a = std::abs(offset) < rate / 2 ? 63.75 : 0;
            const size_t at = gen() % hiss.size();
            b[2 * i] = (unsigned char)std::lround(127.5 + a * std::cos(phase) + hiss[at]);
            b[2 * i + 1] = (unsigned char)std::lround(127.5 + a * std::sin(phase) + hiss[hiss.size() - 1 - at]);
        }
        cb(b.data(), bytes, ctx);
        n += bytes / 2;
        std::this_thread::sleep_until(began + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(double(n) / rate)));
    }
    dev.reading = false;
    return 0;
}
int rtlsdr_cancel_async(void*) { if (!dev.reading) return -2; dev.cancelled = true; return 0; }
}
