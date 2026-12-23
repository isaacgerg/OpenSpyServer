// SPDX-License-Identifier: AGPL-3.0-only
// The Airspy HF+ family (HF+, HF+ Discovery, Ranger), through libairspyhf.
#include "device.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <libairspyhf/airspyhf.h>

namespace oss {

namespace {

class AirspyHf : public Device {
public:
    explicit AirspyHf(uint64_t serial) : serial_(serial) {}
    ~AirspyHf() override { close(); }

    bool open(std::string& error) override
    {
        if (dev_) return true;
        const int rc = serial_ ? airspyhf_open_sn(&dev_, serial_) : airspyhf_open(&dev_);
        if (rc != AIRSPYHF_SUCCESS || !dev_) {
            dev_ = nullptr;
            error = "no Airspy HF+ could be opened (is it plugged in, and is another program using it?)";
            return false;
        }
        info_ = DeviceInfo{};
        info_.name = "Airspy HF+";
        char version[MAX_VERSION_STRING_SIZE] = "";
        if (airspyhf_version_string_read(dev_, version, sizeof version) == AIRSPYHF_SUCCESS) info_.firmware = version;
        airspyhf_read_partid_serialno_t id{};
        if (airspyhf_board_partid_serialno_read(dev_, &id) == AIRSPYHF_SUCCESS) {
            char s[40];
            std::snprintf(s, sizeof s, "%08X%08X", id.serial_no[0], id.serial_no[1]);
            info_.serial = s;
            std::snprintf(s, sizeof s, "%08X", id.serial_no[3]);
            info_.listedSerial = s;
        }
        airspyhf_lib_version_t lib{};
        airspyhf_lib_version(&lib);
        info_.library = "libairspyhf " + std::to_string(lib.major_version) + "." + std::to_string(lib.minor_version) + "." + std::to_string(lib.revision);
        uint32_t count = 0;
        airspyhf_get_samplerates(dev_, &count, 0);                  // with length 0: how many there are
        std::vector<uint32_t> rates(count);
        if (count && airspyhf_get_samplerates(dev_, rates.data(), count) == AIRSPYHF_SUCCESS) info_.rates = rates;
        std::sort(info_.rates.begin(), info_.rates.end());
        uint32_t steps = 0;
        airspyhf_get_att_steps(dev_, &steps, 0);
        std::vector<float> att(steps);
        if (steps && airspyhf_get_att_steps(dev_, att.data(), steps) == AIRSPYHF_SUCCESS) info_.attSteps = att;
        if (info_.attSteps.empty()) for (int db = 0; db <= 48; db += 6) info_.attSteps.push_back(float(db));
        info_.minHz = 500;                 // the library does not say; these are the HF+ Discovery's published limits
        info_.maxHz = 260e6;
        info_.agc = info_.lna = true;
        return true;
    }

    void close() override
    {
        if (!dev_) return;
        stop();
        airspyhf_close(dev_);
        dev_ = nullptr;
    }

    const DeviceInfo& info() const override { return info_; }

    bool start(uint32_t rate, Samples samples, std::string& error) override
    {
        if (!dev_) { error = "the radio is not open"; return false; }
        stop();
        if (airspyhf_set_samplerate(dev_, rate) != AIRSPYHF_SUCCESS) { error = "the radio refused " + std::to_string(rate) + " samples a second"; return false; }
        samples_ = std::move(samples);
        if (airspyhf_start(dev_, &AirspyHf::callback, this) != AIRSPYHF_SUCCESS) { error = "the radio would not start streaming"; return false; }
        streaming_ = true;
        return true;
    }

    void stop() override
    {
        if (dev_ && streaming_) airspyhf_stop(dev_);
        streaming_ = false;
    }

    bool alive() const override { return !streaming_ || airspyhf_is_streaming(dev_); }

    bool setCentre(double hz) override { return dev_ && airspyhf_set_freq_double(dev_, hz) == AIRSPYHF_SUCCESS; }
    bool setAtt(float db) override { return dev_ && airspyhf_set_hf_att(dev_, uint8_t(std::lround(db / 6))) == AIRSPYHF_SUCCESS; }
    bool setAgc(bool on) override { return dev_ && airspyhf_set_hf_agc(dev_, on ? 1 : 0) == AIRSPYHF_SUCCESS; }
    bool setLna(bool on) override { return dev_ && airspyhf_set_hf_lna(dev_, on ? 1 : 0) == AIRSPYHF_SUCCESS; }

private:
    static int callback(airspyhf_transfer_t* t)
    {
        auto* self = static_cast<AirspyHf*>(t->ctx);
        // airspyhf_complex_float_t is two floats, as std::complex<float> is
        self->samples_(reinterpret_cast<const cfloat*>(t->samples), size_t(t->sample_count), t->dropped_samples);
        return 0;
    }
    uint64_t serial_;
    airspyhf_device_t* dev_ = nullptr;
    bool streaming_ = false;
    DeviceInfo info_;
    Samples samples_;
};

} // namespace

std::unique_ptr<Device> makeAirspyHfDevice(uint64_t serial) { return std::make_unique<AirspyHf>(serial); }

} // namespace oss
