// SPDX-License-Identifier: AGPL-3.0-only
// RTL-SDR receivers, through librtlsdr. The library is loaded when the radio is opened, so the server builds and runs
// without it. An RTL-SDR does not say when samples were lost.
#include "device.h"
#include "platform.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace oss {

namespace {

using RtlDev = void;                                   // rtlsdr_dev_t, which only the library looks into
using ReadCallback = void (*)(unsigned char* buf, uint32_t len, void* ctx);

/// The functions of librtlsdr used here.
struct RtlApi {
    uint32_t (*deviceCount)() = nullptr;
    int (*usbStrings)(uint32_t, char*, char*, char*) = nullptr;
    int (*open)(RtlDev**, uint32_t) = nullptr;
    int (*close)(RtlDev*) = nullptr;
    int (*setCentre)(RtlDev*, uint32_t) = nullptr;
    int (*setRate)(RtlDev*, uint32_t) = nullptr;
    int (*tunerType)(RtlDev*) = nullptr;
    int (*tunerGains)(RtlDev*, int*) = nullptr;
    int (*setGain)(RtlDev*, int) = nullptr;
    int (*setGainMode)(RtlDev*, int) = nullptr;
    int (*setDirectSampling)(RtlDev*, int) = nullptr;
    int (*resetBuffer)(RtlDev*) = nullptr;
    int (*readAsync)(RtlDev*, ReadCallback, void*, uint32_t, uint32_t) = nullptr;
    int (*cancelAsync)(RtlDev*) = nullptr;
};

/// The library, loaded once and kept. nullptr, with the reason, when it is not there.
const RtlApi* rtlApi(std::string& error)
{
    static std::mutex mu;
    static RtlApi api;
    static bool loaded = false;
    std::lock_guard l(mu);
    if (loaded) return &api;
    void* lib = nullptr;
    if (const char* own = std::getenv("OSS_RTLSDR_LIB"); own && *own) lib = platform::openLibrary(own);
    else for (const char* name : {"librtlsdr.so.2", "librtlsdr.so.0", "librtlsdr.so", "librtlsdr.dylib", "rtlsdr.dll", "librtlsdr.dll"})
        if ((lib = platform::openLibrary(name))) break;
    if (!lib) { error = "librtlsdr is not installed"; return nullptr; }
    bool all = true;
    auto bind = [&](auto& f, const char* name) {
        f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(platform::symbol(lib, name));
        if (!f && all) { all = false; error = std::string("librtlsdr has no ") + name; }
    };
    bind(api.deviceCount, "rtlsdr_get_device_count");
    bind(api.usbStrings, "rtlsdr_get_device_usb_strings");
    bind(api.open, "rtlsdr_open");
    bind(api.close, "rtlsdr_close");
    bind(api.setCentre, "rtlsdr_set_center_freq");
    bind(api.setRate, "rtlsdr_set_sample_rate");
    bind(api.tunerType, "rtlsdr_get_tuner_type");
    bind(api.tunerGains, "rtlsdr_get_tuner_gains");
    bind(api.setGain, "rtlsdr_set_tuner_gain");
    bind(api.setGainMode, "rtlsdr_set_tuner_gain_mode");
    bind(api.setDirectSampling, "rtlsdr_set_direct_sampling");
    bind(api.resetBuffer, "rtlsdr_reset_buffer");
    bind(api.readAsync, "rtlsdr_read_async");
    bind(api.cancelAsync, "rtlsdr_cancel_async");
    if (!all) { platform::closeLibrary(lib); return nullptr; }
    loaded = true;
    return &api;
}

struct Tuner { const char* name; double minHz, maxHz; };

/// By the number the library gives the tuner chip.
Tuner tunerOf(int type)
{
    switch (type) {
    case 1: return {"E4000", 52e6, 2200e6};
    case 2: return {"FC0012", 22e6, 948.6e6};
    case 3: return {"FC0013", 22e6, 1100e6};
    case 4: return {"FC2580", 146e6, 924e6};
    case 5: return {"R820T", 24e6, 1766e6};
    case 6: return {"R828D", 24e6, 1766e6};
    default: return {"unknown tuner", 24e6, 1766e6};
    }
}

constexpr double HfEdge = 24e6;             // below it an RTL-SDR Blog receiver uses its HF input
constexpr int DirectQ = 2;                  // where the RTL-SDR Blog V3 has that input

class RtlSdr : public Device {
public:
    explicit RtlSdr(std::string serial) : serial_(std::move(serial)) { describe(); }
    ~RtlSdr() override { close(); }

    bool open(std::string& error) override
    {
        if (dev_) return true;
        api_ = rtlApi(error);
        if (!api_) return false;
        const uint32_t count = api_->deviceCount();
        bool found = false;
        char maker[256] = "", product[256] = "", serial[256] = "";
        for (uint32_t i = 0; i < count && !dev_; i++) {
            maker[0] = product[0] = serial[0] = 0;
            if (api_->usbStrings(i, maker, product, serial) != 0 && !serial_.empty()) continue;
            if (!serial_.empty() && serial_ != serial) continue;
            found = true;
            if (api_->open(&dev_, i) != 0) dev_ = nullptr;           // another program has it: the next one, if any
        }
        if (!dev_) {
            error = found ? "the RTL-SDR cannot be opened (is another program using it, or a television driver, or is this user not allowed to?)"
                  : count && !serial_.empty() ? "no RTL-SDR has the serial number " + serial_
                  : "no RTL-SDR is plugged in";
            return false;
        }
        describe();
        const Tuner tuner = tunerOf(api_->tunerType(dev_));
        const std::string make = maker, model = product;
        const bool blog = make.find("RTLSDRBlog") != std::string::npos;
        directHf_ = blog && model.find("V4") == std::string::npos;    // the V4 converts HF itself, inside the library
        info_.name = blog && model.find("V4") != std::string::npos ? "RTL-SDR Blog V4" : blog ? "RTL-SDR Blog" : "RTL-SDR";
        info_.serial = info_.listedSerial = serial;
        info_.firmware = tuner.name;
        info_.minHz = blog ? 500e3 : tuner.minHz;
        info_.maxHz = tuner.maxHz;
        gains_.assign(size_t(std::max(0, api_->tunerGains(dev_, nullptr))), 0);
        if (!gains_.empty()) api_->tunerGains(dev_, gains_.data());
        std::sort(gains_.rbegin(), gains_.rend());                    // tenths of a dB, the highest first
        for (int g : gains_) info_.attSteps.push_back(float(gains_.front() - g) / 10);
        info_.agc = true;
        direct_ = false;
        return true;
    }

    void close() override
    {
        if (!dev_) return;
        stop();
        api_->close(dev_);
        dev_ = nullptr;
    }

    const DeviceInfo& info() const override { return info_; }

    bool start(uint32_t rate, Samples samples, std::string& error) override
    {
        if (!dev_) { error = "the radio is not open"; return false; }
        stop();
        if (api_->setRate(dev_, rate) != 0) { error = "the radio refused " + std::to_string(rate) + " samples a second"; return false; }
        if (!setCentre(centre_)) { error = "the radio could not be tuned"; return false; }
        applyGain();
        api_->resetBuffer(dev_);
        samples_ = std::move(samples);
        ended_ = heard_ = false;
        // 10 ms of samples (two bytes each) at a time, in the whole 16 KB pieces that USB likes; 32 of them waiting
        const uint32_t bytes = (rate / 50 + 16383) / 16384 * 16384;
        thread_ = std::thread([this, bytes] {
            api_->readAsync(dev_, &RtlSdr::callback, this, 32, bytes);
            ended_ = true;                                            // cancelled, or the radio is gone
        });
        // The library says only by ending at once that it cannot read: wait for the first samples, or for that.
        for (int i = 0; i < 100 && !heard_ && !ended_; i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (ended_) { thread_.join(); error = "the radio would not start streaming"; return false; }
        return true;
    }

    void stop() override
    {
        if (!thread_.joinable()) return;
        // Asked again until it ends: the library forgets a request that comes before its reading has begun.
        while (!ended_) { api_->cancelAsync(dev_); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        thread_.join();
    }

    bool alive() const override { return !ended_; }

    bool setCentre(double hz) override
    {
        centre_ = hz;
        if (!dev_) return false;
        if (const bool direct = directHf_ && hz < HfEdge; direct != direct_) {
            if (api_->setDirectSampling(dev_, direct ? DirectQ : 0) != 0) return false;
            direct_ = direct;
            if (!direct) applyGain();                                 // the tuner was off
        }
        return api_->setCentre(dev_, uint32_t(std::llround(hz))) == 0;
    }
    bool setAtt(float db) override { att_ = db; return applyGain(); }
    bool setAgc(bool on) override { agc_ = on; return applyGain(); }
    bool setLna(bool) override { return true; }

private:
    void describe()
    {
        info_ = DeviceInfo{};
        info_.kind = "rtlsdr";
        info_.name = "RTL-SDR";
        info_.library = "librtlsdr";
        info_.rates = {250000, 1024000, 1536000, 1792000, 1920000, 2048000, 2400000};
        info_.spyType = 3;
        info_.bits = info_.listedBits = 8;
        info_.finestStep = 1 / 510.0f;      // a quarter of the converter's own step
        info_.listedType = "RTL-SDR";
    }
    bool applyGain()
    {
        if (!dev_) return false;
        if (agc_ || gains_.empty()) return api_->setGainMode(dev_, 0) == 0;
        const int wanted = gains_.front() - int(std::lround(att_ * 10));
        int best = gains_.front();
        for (int g : gains_) if (std::abs(g - wanted) < std::abs(best - wanted)) best = g;
        return api_->setGainMode(dev_, 1) == 0 && api_->setGain(dev_, best) == 0;
    }
    static void callback(unsigned char* buf, uint32_t len, void* ctx)
    {
        static const auto level = [] {
            std::array<float, 256> t{};
            for (size_t i = 0; i < t.size(); i++) t[i] = (float(i) - 127.5f) / 127.5f;
            return t;
        }();
        auto* self = static_cast<RtlSdr*>(ctx);
        self->heard_ = true;
        self->batch_.resize(len / 2);
        for (size_t i = 0; i < self->batch_.size(); i++) self->batch_[i] = cfloat(level[buf[2 * i]], level[buf[2 * i + 1]]);
        self->samples_(self->batch_.data(), self->batch_.size(), 0);
    }

    std::string serial_;
    const RtlApi* api_ = nullptr;
    RtlDev* dev_ = nullptr;
    DeviceInfo info_;
    std::vector<int> gains_;
    double centre_ = 100e6;
    float att_ = 0;
    bool agc_ = true;
    bool directHf_ = false, direct_ = false;
    Samples samples_;
    std::vector<cfloat> batch_;
    std::thread thread_;
    std::atomic<bool> ended_{false}, heard_{false};
};

} // namespace

std::unique_ptr<Device> makeRtlSdrDevice(const std::string& serial) { return std::make_unique<RtlSdr>(serial); }

} // namespace oss
