// SPDX-License-Identifier: AGPL-3.0-only
// Stands in for libiio with two Plutos on USB: they hear a carrier at 400 100 000 Hz. While the order "unplug" stands,
// none is there; "no-open", "no-rate" and "no-start" make that step fail, "no-quiet-tx" leaves the transmitter on, and
// "gap" loses 0.2 s of samples and raises the flag for it. Below 2.08 MS/s the numbers are half as large, as from a real one.
#include "fakeradio.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

namespace {
struct Named { std::string id; };
Named context, scanned, phy{"phy"}, adc{"adc"}, rxLo{"rx-lo"}, txLo{"tx-lo"}, rx{"rx"}, adcI{"i"}, adcQ{"q"}, buffer;
Named found[2] = {{"0"}, {"1"}};
Named* foundList[2] = {&found[0], &found[1]};
int opened = 0;
std::atomic<long long> centre{0}, chipRate{0}, rate{0};
std::atomic<bool> overflow{false};
std::vector<int16_t> samples;
uint64_t count = 0;
std::mt19937 gen(1);
std::chrono::steady_clock::time_point began;
const char* serials[2] = {"1044730000000001", "1044730000000002"};
}

extern "C" {
void* iio_create_scan_context(const char*, unsigned) { return &scanned; }
void iio_scan_context_destroy(void*) {}
ssize_t iio_scan_context_get_info_list(void*, Named*** list) { *list = foundList; return ordered("unplug") ? 0 : 2; }
void iio_context_info_list_free(Named**) {}
const char* iio_context_info_get_description(const Named* f)
{
    static std::string text[2];
    const int k = f == &found[1];
    text[k] = std::string("0456:b673 (Analog Devices Inc. PlutoSDR (ADALM-PLUTO)), serial=") + serials[k];
    return text[k].c_str();
}
const char* iio_context_info_get_uri(const Named* f) { return f == &found[1] ? "usb:1.3.5" : "usb:1.2.5"; }
void* iio_create_context_from_uri(const char* uri)
{
    if (ordered("no-open") || ordered("unplug")) { errno = EBUSY; return nullptr; }
    opened = std::strcmp(uri, "usb:1.3.5") == 0;
    note("open %s", uri);
    return &context;
}
void iio_context_destroy(void*) { note("close"); }
int iio_context_set_timeout(void*, unsigned) { return 0; }
const char* iio_context_get_attr_value(const void*, const char* name)
{
    return !std::strcmp(name, "hw_serial") ? serials[opened] : !std::strcmp(name, "fw_version") ? "v0.34" : nullptr;
}
void* iio_context_find_device(const void*, const char* name) { return !std::strcmp(name, "ad9361-phy") ? &phy : !std::strcmp(name, "cf-ad9361-lpc") ? &adc : nullptr; }
void* iio_device_find_channel(const void* d, const char* name, bool output)
{
    const std::string n = name;
    if (d == &phy) return output && n == "altvoltage0" ? &rxLo : output && n == "altvoltage1" ? &txLo : !output && n == "voltage0" ? &rx : nullptr;
    return output ? nullptr : n == "voltage0" ? &adcI : n == "voltage1" ? &adcQ : nullptr;
}
void iio_channel_enable(void*) {}
ssize_t iio_channel_attr_read(const void* c, const char* name, char* out, size_t size)
{
    const std::string n = name;
    const char* v = c == &rxLo && n == "frequency_available" ? "[325000000 1 3800000000]"
                  : c == &rx && n == "hardwaregain_available" ? (centre > 1300000000 ? "[-3 1 71]" : "[-1 1 73]") : nullptr;
    if (!v) return -ENOENT;
    std::snprintf(out, size, "%s", v);
    return ssize_t(std::strlen(v)) + 1;
}
int iio_channel_attr_read_longlong(const void* c, const char*, long long* v) { if (c != &adcI) return -ENOENT; *v = rate - 1; return 0; }
ssize_t iio_channel_attr_write(const void* c, const char* name, const char* v) { note("%s %s %s", static_cast<const Named*>(c)->id.c_str(), name, v); return ssize_t(std::strlen(v)) + 1; }
int iio_channel_attr_write_longlong(const void* c, const char* name, long long v)
{
    const std::string n = name;
    if (c == &txLo && ordered("no-quiet-tx")) return -EIO;
    if (n == "sampling_frequency") {
        if (ordered("no-rate") || (c == &rx && (v < 2083333 || v > 61440000)) || (c == &adcI && v != chipRate && v != chipRate / 8)) return -EINVAL;
        (c == &rx ? chipRate : rate) = v;
    }
    if (c == &rxLo && n == "frequency") { if (v < 325000000 || v > 3800000000) return -EINVAL; centre = v; }
    note("%s %s %lld", static_cast<const Named*>(c)->id.c_str(), name, v);
    return 0;
}
int iio_device_set_kernel_buffers_count(const void*, unsigned) { return 0; }
int iio_device_reg_read(void*, uint32_t, uint32_t* v) { *v = overflow ? 5 : 1; return 0; }
int iio_device_reg_write(void*, uint32_t, uint32_t v) { if (v & 4) overflow = false; return 0; }
void* iio_device_create_buffer(const void*, size_t n, bool)
{
    if (ordered("no-start")) return nullptr;
    note("stream %zu", n);
    samples.assign(2 * n, 0);
    count = 0;
    began = std::chrono::steady_clock::now();
    return &buffer;
}
void iio_buffer_destroy(void*) { note("end"); }
ssize_t iio_buffer_refill(void*)
{
    if (ordered("unplug")) return -ENODEV;
    static const std::vector<double> hiss = [] { std::normal_distribution<double> d(0, 6); std::vector<double> h(65536); for (double& x : h) x = d(gen); return h; }();
    const double loud = ordered("quiet") ? 0 : 1, fs = double(rate), offset = 400.1e6 - double(centre), a = std::abs(offset) < fs / 2 ? (rate == chipRate ? 512 : 256) : 0;
    const size_t n = samples.size() / 2;
    if (once("gap")) { count += uint64_t(fs / 5); overflow = true; }
    for (size_t k = 0; k < n; k++) {
        const double phase = 2 * M_PI * std::fmod(offset * double(count + k) / fs, 1.0);
        const size_t at = gen() % hiss.size();
        samples[2 * k] = int16_t(std::lround(a * std::cos(phase) + loud * hiss[at]));
        samples[2 * k + 1] = int16_t(std::lround(a * std::sin(phase) + loud * hiss[hiss.size() - 1 - at]));
    }
    count += n;
    std::this_thread::sleep_until(began + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(double(count) / fs)));
    return ssize_t(samples.size() * sizeof(int16_t));
}
void* iio_buffer_start(const void*) { return samples.data(); }
}
