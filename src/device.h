// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// A radio, as the server sees it.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <oss/codec.h>

namespace oss {

struct DeviceInfo {
    std::string name, serial, firmware, library;
    std::string listedSerial;           ///< the one stock SpyServer gives the directory: the last word of the chip's ID
    std::vector<uint32_t> rates;        ///< samples a second it can deliver
    double minHz = 0, maxHz = 0;        ///< centre frequencies it can be tuned to
    std::vector<float> attSteps;        ///< attenuator settings, dB
    bool agc = false, lna = false;      ///< has an AGC that can be switched; has a preamplifier
};

class Device {
public:
    /// n samples, and how many the radio lost just before them. Called on the radio's own thread.
    using Samples = std::function<void(const cfloat* x, size_t n, uint64_t dropped)>;
    virtual ~Device() = default;
    virtual bool open(std::string& error) = 0;
    virtual void close() = 0;                         ///< stops first if need be
    virtual const DeviceInfo& info() const = 0;       ///< as read at the last successful open()
    virtual bool start(uint32_t rate, Samples samples, std::string& error) = 0;
    virtual void stop() = 0;                          ///< no call of `samples` is in progress or follows when it returns
    virtual bool setCentre(double hz) = 0;
    virtual bool setAtt(float db) = 0;
    virtual bool setAgc(bool on) = 0;
    virtual bool setLna(bool on) = 0;
};

/// A radio that is not there: noise and two carriers at fixed radio frequencies (see device_sim.cpp).
std::unique_ptr<Device> makeSimDevice(const std::string& options);
/// The Airspy HF+ family through libairspyhf. nullptr when this program was built without the library.
std::unique_ptr<Device> makeAirspyHfDevice(uint64_t serial);

} // namespace oss
