// SPDX-License-Identifier: AGPL-3.0-only
// The Airspy R2 and Airspy Mini, through libairspy. The library is loaded when the radio is opened, so the server builds
// and runs without it. The library turns the converter's real samples into complex ones at the rates the radio offers:
// 10 and 2.5 MS/s on an R2, 6 and 3 MS/s on a Mini.
#include "device.h"
#include "platform.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace oss {

namespace {

using AirspyDev = void;                                // struct airspy_device, which only the library looks into

/// airspy_transfer_t, as libairspy lays it out.
struct Transfer {
    AirspyDev* device;
    void* ctx;
    void* samples;
    int sample_count;
    uint64_t dropped_samples;
    int sample_type;
};
using BlockCallback = int (*)(Transfer*);

struct LibVersion { uint32_t major, minor, revision; };
struct PartIdSerial { uint32_t partId[2]; uint32_t serial[4]; };

constexpr int Success = 0, True = 1;
constexpr int SampleFloat32Iq = 0;                     // AIRSPY_SAMPLE_FLOAT32_IQ: two floats, as std::complex<float> is
constexpr int MaxLinearity = 21;                       // the library's gain settings, from 0 to 21

/// The functions of libairspy used here.
struct AirspyApi {
    void (*libVersion)(LibVersion*) = nullptr;
    int (*list)(uint64_t*, int) = nullptr;
    int (*openSn)(AirspyDev**, uint64_t) = nullptr;
    int (*close)(AirspyDev*) = nullptr;
    int (*versionString)(AirspyDev*, char*, uint8_t) = nullptr;
    int (*partIdSerial)(AirspyDev*, PartIdSerial*) = nullptr;
    int (*getRates)(AirspyDev*, uint32_t*, uint32_t) = nullptr;
    int (*setRate)(AirspyDev*, uint32_t) = nullptr;
    int (*setSampleType)(AirspyDev*, int) = nullptr;
    int (*startRx)(AirspyDev*, BlockCallback, void*) = nullptr;
    int (*stopRx)(AirspyDev*) = nullptr;
    int (*isStreaming)(AirspyDev*) = nullptr;
    int (*setFreq)(AirspyDev*, uint32_t) = nullptr;
    int (*setLinearity)(AirspyDev*, uint8_t) = nullptr;
    int (*setLnaAgc)(AirspyDev*, uint8_t) = nullptr;
    int (*setMixerAgc)(AirspyDev*, uint8_t) = nullptr;
};

/// The library, loaded once and kept. nullptr, with the reason, when it is not there.
const AirspyApi* airspyApi(std::string& error)
{
    static std::mutex mu;
    static AirspyApi api;
    static bool loaded = false;
    std::lock_guard l(mu);
    if (loaded) return &api;
    void* lib = nullptr;
    if (const char* own = std::getenv("OSS_AIRSPY_LIB"); own && *own) lib = platform::openLibrary(own);
    else for (const char* name : {"libairspy.so.0", "libairspy.so", "libairspy.0.dylib", "libairspy.dylib", "airspy.dll", "libairspy.dll"})
        if ((lib = platform::openLibrary(name))) break;
    if (!lib) { error = "libairspy is not installed"; return nullptr; }
    bool all = true;
    auto bind = [&](auto& f, const char* name) {
        f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(platform::symbol(lib, name));
        if (!f && all) { all = false; error = std::string("libairspy has no ") + name; }
    };
    bind(api.libVersion, "airspy_lib_version");
    bind(api.list, "airspy_list_devices");
    bind(api.openSn, "airspy_open_sn");
    bind(api.close, "airspy_close");
    bind(api.versionString, "airspy_version_string_read");
    bind(api.partIdSerial, "airspy_board_partid_serialno_read");
    bind(api.getRates, "airspy_get_samplerates");
    bind(api.setRate, "airspy_set_samplerate");
    bind(api.setSampleType, "airspy_set_sample_type");
    bind(api.startRx, "airspy_start_rx");
    bind(api.stopRx, "airspy_stop_rx");
    bind(api.isStreaming, "airspy_is_streaming");
    bind(api.setFreq, "airspy_set_freq");
    bind(api.setLinearity, "airspy_set_linearity_gain");
    bind(api.setLnaAgc, "airspy_set_lna_agc");
    bind(api.setMixerAgc, "airspy_set_mixer_agc");
    if (!all) { platform::closeLibrary(lib); return nullptr; }
    loaded = true;
    return &api;
}

std::string hex16(uint64_t v) { char s[20]; std::snprintf(s, sizeof s, "%016llX", (unsigned long long)v); return s; }

class Airspy : public Device {
public:
    explicit Airspy(uint64_t serial) : serial_(serial) { describe(); }
    ~Airspy() override { close(); }

    bool open(std::string& error) override
    {
        if (dev_) return true;
        api_ = airspyApi(error);
        if (!api_) return false;
        uint64_t serials[16] = {};
        const int count = std::clamp(api_->list(serials, 16), 0, 16);
        bool found = false;
        for (int i = 0; i < count && !dev_; i++) {
            if (serial_ && serials[i] != serial_) continue;
            found = true;
            if (api_->openSn(&dev_, serials[i]) != Success) dev_ = nullptr;   // another program has it: the next one, if any
        }
        if (!dev_) {
            error = found ? "the Airspy cannot be opened (is another program using it, or is this user not allowed to?)"
                  : count && serial_ ? "no Airspy has the serial number " + hex16(serial_)
                  : "no Airspy R2 or Mini is plugged in";
            return false;
        }
        describe();
        char version[128] = "";
        if (api_->versionString(dev_, version, sizeof version - 1) == Success) info_.firmware = version;
        PartIdSerial id{};
        if (api_->partIdSerial(dev_, &id) == Success) {
            info_.serial = hex16(uint64_t(id.serial[2]) << 32 | id.serial[3]);
            char s[12];
            std::snprintf(s, sizeof s, "%08X", id.serial[3]);
            info_.listedSerial = s;
        }
        LibVersion lib{};
        api_->libVersion(&lib);
        info_.library = "libairspy " + std::to_string(lib.major) + "." + std::to_string(lib.minor) + "." + std::to_string(lib.revision);
        uint32_t n = 0;
        api_->getRates(dev_, &n, 0);                                  // with length 0: how many there are
        rates_.assign(std::min<uint32_t>(n, 16), 0);
        if (rates_.empty() || api_->getRates(dev_, rates_.data(), uint32_t(rates_.size())) != Success) rates_ = {10000000, 2500000};
        info_.rates = rates_;
        std::sort(info_.rates.begin(), info_.rates.end());
        // The firmware names a Mini; an R2's says "NOS". A Mini is also the one with 6 MS/s.
        const bool mini = info_.firmware.find("MINI") != std::string::npos ||
                          std::find(rates_.begin(), rates_.end(), 6000000u) != rates_.end();
        info_.name = mini ? "Airspy Mini" : "Airspy R2";
        api_->setSampleType(dev_, SampleFloat32Iq);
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
        // By its place in the radio's own list, which every version of the library takes.
        const auto at = std::find(rates_.begin(), rates_.end(), rate);
        if (at == rates_.end() || api_->setSampleType(dev_, SampleFloat32Iq) != Success ||
            api_->setRate(dev_, uint32_t(at - rates_.begin())) != Success) {
            error = "the radio refused " + std::to_string(rate) + " samples a second";
            return false;
        }
        if (!setCentre(centre_)) { error = "the radio could not be tuned"; return false; }
        applyGain();
        samples_ = std::move(samples);
        if (api_->startRx(dev_, &Airspy::callback, this) != Success) { error = "the radio would not start streaming"; return false; }
        streaming_ = true;
        return true;
    }

    void stop() override
    {
        if (dev_ && streaming_) api_->stopRx(dev_);
        streaming_ = false;
    }

    bool alive() const override { return !streaming_ || api_->isStreaming(dev_) == True; }

    bool setCentre(double hz) override
    {
        centre_ = hz;
        return dev_ && api_->setFreq(dev_, uint32_t(std::llround(std::clamp(hz, info_.minHz, info_.maxHz)))) == Success;
    }
    bool setAtt(float db) override { att_ = db; return applyGain(); }
    bool setAgc(bool on) override { agc_ = on; return applyGain(); }
    bool setLna(bool) override { return true; }

private:
    void describe()
    {
        info_ = DeviceInfo{};
        info_.kind = "airspy";
        info_.name = "Airspy R2";
        info_.library = "libairspy";
        info_.rates = {2500000, 10000000};
        info_.minHz = 24e6;                 // the R820T2 tuner's published limits
        info_.maxHz = 1800e6;
        // Steps down from the highest of the library's linearity gains. They are about a decibel or two each, not exact.
        for (int i = 0; i <= MaxLinearity; i++) info_.attSteps.push_back(float(i));
        info_.agc = true;
        info_.spyType = 1;                  // AIRSPY_ONE in the SpyServer protocol, for the R2 and the Mini
        info_.bits = 12;
        info_.finestStep = 1 / 8192.0f;     // a quarter of the converter's own step
        info_.listedType.clear();           // its name in Airspy's directory is not known here, so it is not listed
    }
    bool applyGain()
    {
        if (!dev_) return false;
        if (agc_) return api_->setLnaAgc(dev_, 1) == Success && api_->setMixerAgc(dev_, 1) == Success;
        const int index = std::clamp(MaxLinearity - int(std::lround(att_)), 0, MaxLinearity);
        return api_->setLinearity(dev_, uint8_t(index)) == Success;   // turns both AGCs off as well
    }
    static int callback(Transfer* t)
    {
        auto* self = static_cast<Airspy*>(t->ctx);
        self->samples_(static_cast<const cfloat*>(t->samples), size_t(t->sample_count), t->dropped_samples);
        return 0;
    }

    uint64_t serial_;
    const AirspyApi* api_ = nullptr;
    AirspyDev* dev_ = nullptr;
    DeviceInfo info_;
    std::vector<uint32_t> rates_;           // in the radio's own order
    double centre_ = 100e6;
    float att_ = 0;
    bool agc_ = true;
    bool streaming_ = false;
    Samples samples_;
};

} // namespace

std::unique_ptr<Device> makeAirspyDevice(uint64_t serial) { return std::make_unique<Airspy>(serial); }

} // namespace oss
