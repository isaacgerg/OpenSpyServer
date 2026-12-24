// SPDX-License-Identifier: AGPL-3.0-only
// SDRplay RSP receivers, through SDRplay's API v3. The API is not free software: its library is loaded when the radio
// is opened, if the owner of the machine has installed it, and the server builds without it. An RSP's antenna port A
// is used, its bias voltage is off, and an RSPduo works as one receiver.
#include "device.h"
#include "platform.h"
#include "sdrplay_abi.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace oss {

namespace {

using namespace sdrplay_abi;

/// The library, loaded once and kept. nullptr, with the reason, when it is not there.
const ApiTable* rspApi(std::string& error)
{
    static std::mutex mu;
    static ApiTable api;
    std::lock_guard l(mu);
    if (api.complete()) return &api;
    void* lib = nullptr;
    if (const char* own = std::getenv("OSS_SDRPLAY_LIB"); own && *own) lib = platform::openLibrary(own);
    else for (const char* name : {"libsdrplay_api.so.3", "libsdrplay_api.so", "/usr/local/lib/libsdrplay_api.so.3", "/usr/local/lib/libsdrplay_api.so",
                                  "/usr/local/lib/libsdrplay_api.dylib", "C:\\Program Files\\SDRplay\\API\\x64\\sdrplay_api.dll"})
        if ((lib = platform::openLibrary(name))) break;
    if (!lib) { error = "the SDRplay API is not installed (version 3, from sdrplay.com)"; return nullptr; }
    ApiTable t;
    auto bind = [&](auto& f, const char* name) { f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(platform::symbol(lib, name)); };
    bind(t.Open, "sdrplay_api_Open");
    bind(t.Close, "sdrplay_api_Close");
    bind(t.ApiVersion, "sdrplay_api_ApiVersion");
    bind(t.LockDeviceApi, "sdrplay_api_LockDeviceApi");
    bind(t.UnlockDeviceApi, "sdrplay_api_UnlockDeviceApi");
    bind(t.GetDevices, "sdrplay_api_GetDevices");
    bind(t.SelectDevice, "sdrplay_api_SelectDevice");
    bind(t.ReleaseDevice, "sdrplay_api_ReleaseDevice");
    bind(t.GetErrorString, "sdrplay_api_GetErrorString");
    bind(t.GetDeviceParams, "sdrplay_api_GetDeviceParams");
    bind(t.Init, "sdrplay_api_Init");
    bind(t.Uninit, "sdrplay_api_Uninit");
    bind(t.Update, "sdrplay_api_Update");
    if (!t.complete()) { platform::closeLibrary(lib); error = "the SDRplay API that is installed is not version 3"; return nullptr; }
    api = t;
    return &api;
}

struct Model { const char* name; int bits; double minHz; };

Model modelOf(uint8_t hw)
{
    switch (hw) {
    case kHwRsp1:    return {"SDRplay RSP1", 12, 10e3};
    case kHwRsp2:    return {"SDRplay RSP2", 12, 1e3};
    case kHwRspDuo:  return {"SDRplay RSPduo", 14, 1e3};
    case kHwRspDx:   return {"SDRplay RSPdx", 14, 1e3};
    case kHwRsp1B:   return {"SDRplay RSP1B", 14, 1e3};
    case kHwRspDxR2: return {"SDRplay RSPdx-R2", 14, 1e3};
    case kHwRsp1A:   return {"SDRplay RSP1A", 14, 1e3};
    default:         return {"SDRplay RSP", 14, 10e3};
    }
}

/// The preamplifier's setting for "off": about 20 dB below its highest gain, which is setting 0. The settings and
/// what they do differ between the models.
unsigned char lnaOffState(uint8_t hw)
{
    switch (hw) {
    case kHwRsp1: return 2;
    case kHwRspDx: case kHwRspDxR2: return 6;
    default: return 3;
    }
}

/// The widest filter that lets nothing in from beyond the edges of the band.
Bw_MHzT filterFor(uint32_t rate)
{
    Bw_MHzT best = BW_0_200;
    for (Bw_MHzT b : {BW_0_300, BW_0_600, BW_1_536, BW_5_000, BW_6_000, BW_7_000, BW_8_000}) if (uint32_t(b) * 1000 <= rate) best = b;
    return best;
}

class Rsp : public Device {
public:
    explicit Rsp(std::string serial) : serial_(std::move(serial)) { describe(); }
    ~Rsp() override { close(); }

    bool open(std::string& error) override
    {
        if (params_) return true;
        api_ = rspApi(error);
        if (!api_) return false;
        if (const ErrT e = api_->Open(); e != Err_Success) { error = "the SDRplay API does not answer (is its service running?): " + text(e); return false; }
        opened_ = true;
        if (float version = 0; api_->ApiVersion(&version) != Err_Success || version < 3.07f) {
            error = "the SDRplay API must be version 3.07 or later";
            close();
            return false;
        } else {
            char b[40];
            std::snprintf(b, sizeof b, "SDRplay API %.2f", double(version));
            library_ = b;
        }
        if (!select(error)) { close(); return false; }
        const Model m = modelOf(dev_.hwVer);
        describe();
        info_.name = m.name;
        info_.serial = std::string(dev_.SerNo, strnlen(dev_.SerNo, sizeof dev_.SerNo));
        info_.library = library_;
        info_.minHz = m.minHz;
        info_.maxHz = 2e9;
        info_.bits = m.bits;
        for (int db = 0; db <= 39; db += 3) info_.attSteps.push_back(float(db));
        info_.agc = info_.lna = true;
        return true;
    }

    void close() override
    {
        stop();
        if (selected_) api_->ReleaseDevice(&dev_);
        if (opened_) api_->Close();
        selected_ = opened_ = false;
        params_ = nullptr;
        dev_ = {};
    }

    const DeviceInfo& info() const override { return info_; }

    bool start(uint32_t rate, Samples samples, std::string& error) override
    {
        if (!params_) { error = "the radio is not open"; return false; }
        stop();
        unsigned char decimation = 1;
        while (double(rate) * decimation < 2e6 && decimation < 32) decimation *= 2;      // the converter runs at 2 MS/s or more
        params_->devParams->fsFreq.fsHz = double(rate) * decimation;
        auto& ch = *channel();
        ch.ctrlParams.decimation.enable = decimation > 1;
        ch.ctrlParams.decimation.decimationFactor = decimation;
        ch.ctrlParams.decimation.wideBandSignal = decimation > 1;
        ch.tunerParams.ifType = IF_Zero;
        ch.tunerParams.bwType = filterFor(rate);
        samples_ = std::move(samples);
        decimation_ = decimation;
        counting_ = false;
        countPerSample_ = 1;
        gone_ = false;
        CallbackFnsT f{};
        f.StreamACbFn = f.StreamBCbFn = &Rsp::onSamples;
        f.EventCbFn = &Rsp::onEvent;
        streaming_ = true;
        if (const ErrT e = api_->Init(dev_.dev, &f, this); e != Err_Success) {
            streaming_ = false;
            error = "the radio would not start streaming: " + text(e);
            return false;
        }
        running_ = true;
        return true;
    }

    void stop() override
    {
        if (!running_) return;
        running_ = false;
        streaming_ = false;
        api_->Uninit(dev_.dev);
        std::lock_guard l(callback_);                                 // the last call has returned
    }

    bool alive() const override { return !gone_; }

    bool setCentre(double hz) override
    {
        if (!params_) return false;
        channel()->tunerParams.rfFreq.rfHz = hz;
        return update(Update_Tuner_Frf);
    }
    /// The gain after the mixer. The preamplifier is apart from it.
    bool setAtt(float db) override
    {
        if (!params_) return false;
        att_ = std::clamp(int(std::lround(db)), 0, 39);
        return applyGain();
    }
    bool setAgc(bool on) override
    {
        if (!params_) return false;
        agc_ = on;
        auto& agc = channel()->ctrlParams.agc;
        agc.enable = on ? AGC_50HZ : AGC_DISABLE;
        agc.setPoint_dBfs = -30;
        return update(Update_Ctrl_Agc) && (on || applyGain());
    }
    bool setLna(bool on) override
    {
        if (!params_) return false;
        lna_ = on;
        return applyGain();
    }

private:
    void describe()
    {
        info_ = DeviceInfo{};
        info_.kind = "rsp";
        info_.name = "SDRplay RSP";
        info_.library = "SDRplay API";
        info_.rates = {250000, 500000, 1000000, 2000000, 3000000, 4000000, 5000000, 6000000, 8000000};
        info_.spyType = 2;                  // the protocol has no number for an RSP, and 0 means that there is no radio
        info_.bits = 14;
        info_.finestStep = 1 / 65536.0f;    // the library gives 16-bit samples
        info_.listedType.clear();           // SpyServer has no RSP, so neither does Airspy's directory
    }
    RxChannelParamsT* channel() const { return params_->rxChannelA; }
    std::string text(ErrT e) const
    {
        const char* s = api_->GetErrorString(e);
        return s && *s ? s : "error " + std::to_string(int(e));
    }
    bool select(std::string& error)
    {
        api_->LockDeviceApi();
        DeviceT devices[kMaxDevices]{};
        unsigned int count = 0;
        ErrT e = api_->GetDevices(devices, &count, kMaxDevices);
        int chosen = -1;
        for (unsigned int i = 0; e == Err_Success && i < count && chosen < 0; i++)
            if (devices[i].SerNo[0] && (serial_.empty() || serial_ == devices[i].SerNo)) chosen = int(i);
        if (chosen >= 0) {
            dev_ = devices[chosen];
            dev_.tuner = Tuner_A;
            if (dev_.hwVer == kHwRspDuo) dev_.rspDuoMode = RspDuoMode_Single_Tuner;
            e = api_->SelectDevice(&dev_);
            selected_ = e == Err_Success;
        }
        api_->UnlockDeviceApi();
        if (chosen < 0) {
            error = e != Err_Success ? "the SDRplay API cannot list the radios: " + text(e)
                  : count && !serial_.empty() ? "no free RSP has the serial number " + serial_
                  : "no free RSP was found (is it plugged in, and is another program using it?)";
            return false;
        }
        if (!selected_) { error = "the RSP cannot be opened: " + text(e); return false; }
        DeviceParamsT* p = nullptr;
        e = api_->GetDeviceParams(dev_.dev, &p);
        if (e != Err_Success || !p || !p->devParams || !p->rxChannelA) { error = "the RSP's settings cannot be read: " + text(e); return false; }
        params_ = p;
        p->rxChannelA->ctrlParams.dcOffset.DCenable = 1;
        p->rxChannelA->ctrlParams.dcOffset.IQenable = 1;
        return true;
    }
    bool applyGain()
    {
        auto& g = channel()->tunerParams.gain;
        g.minGr = NORMAL_MIN_GR;
        g.LNAstate = lna_ ? 0 : lnaOffState(dev_.hwVer);
        if (!agc_) g.gRdB = 20 + att_;                                // 20 dB of reduction is the least there is
        return update(Update_Tuner_Gr);
    }
    /// Tells the radio of settings that were changed. Before it streams there is no need: it reads them as it starts.
    bool update(ReasonForUpdateT what)
    {
        return !running_ || api_->Update(dev_.dev, dev_.tuner, what, Update_Ext1_None) == Err_Success;
    }

    static void onSamples(short* xi, short* xq, StreamCbParamsT* p, unsigned int n, unsigned int reset, void* ctx)
    {
        auto* self = static_cast<Rsp*>(ctx);
        std::lock_guard l(self->callback_);
        if (!self->streaming_ || !xi || !xq || !p || n == 0) return;
        uint64_t lost = 0;
        if (reset) self->counting_ = false;
        if (self->counting_) {
            const uint32_t gap = p->firstSampleNum - self->next_;
            // When the radio's library reduces the rate, its numbers may count the samples before or after that.
            if (self->countPerSample_ == 1 && self->decimation_ > 1 && gap == self->last_ * (self->decimation_ - 1u)) self->countPerSample_ = self->decimation_;
            else if (gap < 0x80000000u) lost = gap / self->countPerSample_;
        }
        self->counting_ = true;
        self->last_ = n;
        self->next_ = p->firstSampleNum + n * self->countPerSample_;
        self->batch_.resize(n);
        for (unsigned int i = 0; i < n; i++) self->batch_[i] = cfloat(float(xi[i]) / 32768, float(xq[i]) / 32768);
        self->samples_(self->batch_.data(), n, lost);
    }
    static void onEvent(EventT event, TunerSelectT tuner, EventParamsT*, void* ctx)
    {
        auto* self = static_cast<Rsp*>(ctx);
        if (event == Event_DeviceRemoved || event == Event_DeviceFailure) self->gone_ = true;
        // The API wants to be told that the message about too strong a signal was seen, or it sends no more of them.
        else if (event == Event_PowerOverloadChange) self->api_->Update(self->dev_.dev, tuner, Update_Ctrl_OverloadMsgAck, Update_Ext1_None);
    }

    std::string serial_, library_;
    const ApiTable* api_ = nullptr;
    DeviceT dev_{};
    DeviceParamsT* params_ = nullptr;
    DeviceInfo info_;
    bool opened_ = false, selected_ = false, running_ = false;
    int att_ = 0;
    bool agc_ = true, lna_ = false;
    std::atomic<bool> streaming_{false}, gone_{false};
    std::mutex callback_;
    Samples samples_;
    std::vector<cfloat> batch_;
    bool counting_ = false;
    uint32_t next_ = 0, last_ = 0, decimation_ = 1, countPerSample_ = 1;
};

} // namespace

std::unique_ptr<Device> makeRspDevice(const std::string& serial) { return std::make_unique<Rsp>(serial); }

} // namespace oss
