// SPDX-License-Identifier: AGPL-3.0-only
// The simulated radio: for the tests, and for trying a client without a radio. What it "hears" is fixed in the
// radio spectrum, so tuning moves it across the band as tuning a real radio would:
//   noise of sigma 0.001 in I and in Q
//   a carrier of amplitude 0.1 at 7 100 000 Hz, and one of 0.003 at 7 130 000 Hz
// all reduced by the attenuator. Options, after "sim:" and separated by commas:
//   openfail=N  after it has been opened once (the server does that as it starts), the next N attempts to open fail
//   overrun=N   every N-th batch of samples, 1000 samples are lost in the "radio" (and reported as lost)
//   zeros       output all 0+0j samples (no noise, no default carriers)
//   tone=HZ     add a single -20 dBFS (0.1) carrier at HZ (useful with 'zeros' for calibration checks)
#include "device.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <random>
#include <thread>

namespace oss {

namespace {

struct Carrier { double hz; float amplitude; };
constexpr Carrier Carriers[] = {{7'100'000.0, 0.1f}, {7'130'000.0, 0.003f}};
constexpr float NoiseSigma = 0.001f;
constexpr size_t Batch = 2048;
constexpr uint64_t OverrunSamples = 1000;

class SimDevice : public Device {
public:
    explicit SimDevice(const std::string& options)
    {
        info_.kind = "sim";
        info_.name = "Simulated radio";
        info_.serial = "SIM";
        info_.firmware = "none";
        info_.library = "built in";
        info_.rates = {192000, 256000, 512000, 650000, 768000, 1024000, 1475000};
        info_.minHz = 500; info_.maxHz = 260e6;
        for (int db = 0; db <= 48; db += 6) info_.attSteps.push_back(float(db));
        info_.agc = info_.lna = true;
        const size_t at = options.find("overrun=");
        if (at != std::string::npos) overrunEvery_ = std::atoi(options.c_str() + at + 8);
        const size_t fail = options.find("openfail=");
        if (fail != std::string::npos) openFailures_ = std::atoi(options.c_str() + fail + 9);
        zeros_ = options.find("zeros") != std::string::npos;
        const size_t tone = options.find("tone=");
        if (tone != std::string::npos) { hasTone_ = true; toneHz_ = std::atof(options.c_str() + tone + 5); }
    }
    ~SimDevice() override { close(); }
    bool open(std::string& error) override
    {
        if (openedBefore_ && openFailures_ > 0) { openFailures_--; error = "the simulated radio refuses to open"; return false; }
        open_ = openedBefore_ = true;
        return true;
    }
    void close() override { stop(); open_ = false; }
    const DeviceInfo& info() const override { return info_; }
    bool start(uint32_t rate, Samples samples, std::string& error) override
    {
        if (!open_) { error = "the simulated radio is not open"; return false; }
        stop();
        run_ = true;
        thread_ = std::thread([this, rate, samples = std::move(samples)] { loop(rate, samples); });
        return true;
    }
    void stop() override
    {
        run_ = false;
        if (thread_.joinable()) thread_.join();
    }
    bool setCentre(double hz) override { centre_ = hz; return true; }
    bool setAtt(float db) override { att_ = db; return true; }
    bool setAgc(bool) override { return true; }
    bool setLna(bool) override { return true; }

private:
    void loop(uint32_t rate, const Samples& samples)
    {
        std::mt19937 gen(12345);
        std::normal_distribution<float> noise(0, NoiseSigma);
        std::vector<cfloat> x(Batch);
        uint64_t n = 0, batches = 0;
        const auto began = std::chrono::steady_clock::now();
        while (run_) {
            const double centre = centre_;
            const float gain = std::pow(10.0f, -att_.load() / 20);
            if (zeros_) {
                std::fill(x.begin(), x.end(), cfloat(0.0f, 0.0f));
            } else {
                for (auto& v : x) v = cfloat(noise(gen), noise(gen)) * gain;
                for (const Carrier& c : Carriers) {
                    const double offset = c.hz - centre;
                    if (std::abs(offset) >= rate / 2.0) continue;
                    std::complex<double> p = std::polar(double(c.amplitude * gain), 2 * M_PI * std::fmod(offset * double(n) / rate, 1.0));
                    const std::complex<double> turn = std::polar(1.0, 2 * M_PI * offset / rate);
                    for (auto& v : x) { v += cfloat(float(p.real()), float(p.imag())); p *= turn; }
                }
            }
            if (hasTone_) {
                const double offset = toneHz_ - centre;
                if (std::abs(offset) < rate / 2.0) {
                    std::complex<double> p = std::polar(double(0.1f * gain), 2 * M_PI * std::fmod(offset * double(n) / rate, 1.0));
                    const std::complex<double> turn = std::polar(1.0, 2 * M_PI * offset / rate);
                    for (auto& v : x) { v += cfloat(float(p.real()), float(p.imag())); p *= turn; }
                }
            }
            batches++;
            uint64_t dropped = 0;
            if (overrunEvery_ > 0 && batches % uint64_t(overrunEvery_) == 0) { dropped = OverrunSamples; n += dropped; }
            samples(x.data(), x.size(), dropped);
            n += x.size();
            std::this_thread::sleep_until(began + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(double(n) / rate)));
        }
    }
    DeviceInfo info_;
    bool open_ = false;
    int overrunEvery_ = 0;
    int openFailures_ = 0;
    bool openedBefore_ = false;
    bool zeros_ = false;
    bool hasTone_ = false;
    double toneHz_ = 0;
    std::atomic<bool> run_{false};
    std::atomic<double> centre_{7'200'000};
    std::atomic<float> att_{0};
    std::thread thread_;
};

} // namespace

std::unique_ptr<Device> makeSimDevice(const std::string& options) { return std::make_unique<SimDevice>(options); }

#ifndef OSS_HAVE_AIRSPYHF
std::unique_ptr<Device> makeAirspyHfDevice(uint64_t) { return nullptr; }
#endif

} // namespace oss
