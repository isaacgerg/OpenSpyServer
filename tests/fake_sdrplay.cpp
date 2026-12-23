// SPDX-License-Identifier: AGPL-3.0-only
// Stands in for the SDRplay API: an RSP1A and an RSPdx that hear a carrier at 7 100 000 Hz. Orders: "unplug" takes
// the radio away, "gap" loses 500 samples once, "count-all" numbers the samples as they were before the rate was
// reduced, "overload" reports too strong a signal once, "no-open" and "no-start" make that step fail.
#include "fakeradio.h"
#include "sdrplay_abi.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

using namespace oss::sdrplay_abi;

namespace {
DevParamsT devParams{};
RxChannelParamsT channel{};
DeviceParamsT params{&devParams, &channel, nullptr};
std::thread feeder;
std::atomic<bool> run{false};

void feed(CallbackFnsT f, void* ctx)
{
    constexpr unsigned int N = 1008;
    std::vector<short> i(N), q(N);
    const unsigned int factor = channel.ctrlParams.decimation.enable ? channel.ctrlParams.decimation.decimationFactor : 1;
    const double rate = devParams.fsFreq.fsHz / factor;
    const unsigned int each = ordered("count-all") ? factor : 1;
    uint64_t n = 0;
    bool first = true;
    std::mt19937 gen(1);
    std::normal_distribution<double> noise(0, ordered("quiet") ? 1e-9 : 30);
    std::vector<double> hiss(65536);
    for (double& h : hiss) h = noise(gen);
    const auto began = std::chrono::steady_clock::now();
    while (run) {
        EventParamsT e{};
        if (ordered("unplug")) { f.EventCbFn(Event_DeviceRemoved, Tuner_A, &e, ctx); return; }
        if (once("overload")) f.EventCbFn(Event_PowerOverloadChange, Tuner_A, &e, ctx);
        if (once("gap")) n += 500;
        const double offset = 7.1e6 - channel.tunerParams.rfFreq.rfHz;
        for (unsigned int k = 0; k < N; k++) {
            const double phase = 2 * M_PI * std::fmod(offset * double(n + k) / rate, 1.0), a = std::abs(offset) < rate / 2 ? 8192 : 0;
            const size_t at = gen() % hiss.size();
            i[k] = short(std::lround(a * std::cos(phase) + hiss[at]));
            q[k] = short(std::lround(a * std::sin(phase) + hiss[hiss.size() - 1 - at]));
        }
        StreamCbParamsT p{};
        p.firstSampleNum = 0xFFFF0000u + uint32_t(n * each);                  // runs over soon
        p.numSamples = N;
        f.StreamACbFn(i.data(), q.data(), &p, N, first, ctx);
        first = false;
        n += N;
        std::this_thread::sleep_until(began + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(double(n) / rate)));
    }
}
}

extern "C" {
ErrT sdrplay_api_Open() { return Err_Success; }
ErrT sdrplay_api_Close() { return Err_Success; }
ErrT sdrplay_api_ApiVersion(float* v) { *v = 3.15f; return Err_Success; }
ErrT sdrplay_api_LockDeviceApi() { return Err_Success; }
ErrT sdrplay_api_UnlockDeviceApi() { return Err_Success; }
ErrT sdrplay_api_GetDevices(DeviceT* d, unsigned int* n, unsigned int)
{
    *n = 0;
    if (ordered("unplug")) return Err_Success;
    std::strcpy(d[0].SerNo, "1811000001"); d[0].hwVer = kHwRsp1A; d[0].tuner = Tuner_A;
    std::strcpy(d[1].SerNo, "2003000002"); d[1].hwVer = kHwRspDx; d[1].tuner = Tuner_A;
    *n = 2;
    return Err_Success;
}
ErrT sdrplay_api_SelectDevice(DeviceT* d) { if (ordered("no-open")) return Err_Fail; d->dev = &params; note("select %s", d->SerNo); return Err_Success; }
ErrT sdrplay_api_ReleaseDevice(DeviceT*) { note("release"); return Err_Success; }
const char* sdrplay_api_GetErrorString(ErrT) { return "an error"; }
ErrT sdrplay_api_GetDeviceParams(void*, DeviceParamsT** p) { *p = &params; return Err_Success; }
ErrT sdrplay_api_Init(void*, CallbackFnsT* f, void* ctx)
{
    if (ordered("no-start")) return Err_HwError;
    const auto& t = channel.tunerParams;
    note("init fs=%.0f dec=%d bw=%d centre=%.0f gr=%d lna=%d agc=%d", devParams.fsFreq.fsHz, int(channel.ctrlParams.decimation.decimationFactor),
         int(t.bwType), t.rfFreq.rfHz, t.gain.gRdB, int(t.gain.LNAstate), int(channel.ctrlParams.agc.enable));
    run = true;
    feeder = std::thread(feed, *f, ctx);
    return Err_Success;
}
ErrT sdrplay_api_Uninit(void*) { run = false; if (feeder.joinable()) feeder.join(); note("uninit"); return Err_Success; }
ErrT sdrplay_api_Update(void*, TunerSelectT, ReasonForUpdateT why, ReasonForUpdateExtension1T)
{
    const auto& t = channel.tunerParams;
    note("update %08x centre=%.0f gr=%d lna=%d agc=%d", unsigned(why), t.rfFreq.rfHz, t.gain.gRdB, int(t.gain.LNAstate), int(channel.ctrlParams.agc.enable));
    return Err_Success;
}
}
