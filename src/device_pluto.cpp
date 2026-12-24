// SPDX-License-Identifier: AGPL-3.0-only
// The ADALM-PLUTO (PlutoSDR), through libiio 0.x. The library is loaded when the radio is opened, so the server builds
// and runs without it. Only the receiver is used: the transmitter's oscillator is switched off, and a Pluto that does
// not do that is not used. A Pluto says that it lost samples, but not how many: that is worked out from the time.
#include "device.h"
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

namespace oss {

namespace {

// What only the library looks into.
struct IioContext; struct IioScan; struct IioFound; struct IioDevice; struct IioChannel; struct IioBuffer;

/// The functions of libiio used here.
struct IioApi {
    IioScan* (*scan)(const char*, unsigned) = nullptr;
    void (*scanDestroy)(IioScan*) = nullptr;
    std::ptrdiff_t (*foundList)(IioScan*, IioFound***) = nullptr;
    void (*foundListFree)(IioFound**) = nullptr;
    const char* (*foundText)(const IioFound*) = nullptr;
    const char* (*foundUri)(const IioFound*) = nullptr;
    IioContext* (*open)(const char*) = nullptr;
    void (*destroy)(IioContext*) = nullptr;
    int (*setTimeout)(IioContext*, unsigned) = nullptr;
    const char* (*contextValue)(const IioContext*, const char*) = nullptr;
    IioDevice* (*findDevice)(const IioContext*, const char*) = nullptr;
    IioChannel* (*findChannel)(const IioDevice*, const char*, bool) = nullptr;
    void (*enable)(IioChannel*) = nullptr;
    std::ptrdiff_t (*read)(const IioChannel*, const char*, char*, size_t) = nullptr;
    int (*readNumber)(const IioChannel*, const char*, long long*) = nullptr;
    std::ptrdiff_t (*write)(const IioChannel*, const char*, const char*) = nullptr;
    int (*writeNumber)(const IioChannel*, const char*, long long) = nullptr;
    int (*setKernelBuffers)(const IioDevice*, unsigned) = nullptr;
    int (*readRegister)(IioDevice*, uint32_t, uint32_t*) = nullptr;
    int (*writeRegister)(IioDevice*, uint32_t, uint32_t) = nullptr;
    IioBuffer* (*createBuffer)(const IioDevice*, size_t, bool) = nullptr;
    void (*destroyBuffer)(IioBuffer*) = nullptr;
    std::ptrdiff_t (*refill)(IioBuffer*) = nullptr;
    void* (*bufferStart)(const IioBuffer*) = nullptr;
};

/// The library, loaded once and kept. nullptr, with the reason, when it is not there.
const IioApi* iioApi(std::string& error)
{
    static std::mutex mu;
    static IioApi api;
    static bool loaded = false;
    std::lock_guard l(mu);
    if (loaded) return &api;
    void* lib = nullptr;
    if (const char* own = std::getenv("OSS_IIO_LIB"); own && *own) lib = platform::openLibrary(own);
    else for (const char* name : {"libiio.so.0", "libiio.so", "libiio.dylib", "libiio.dll"})
        if ((lib = platform::openLibrary(name))) break;
    if (!lib) { error = "libiio is not installed"; return nullptr; }
    bool all = true;
    auto bind = [&](auto& f, const char* name) {
        f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(platform::symbol(lib, name));
        if (!f && all) { all = false; error = std::string("libiio has no ") + name + " (version 0.x is needed)"; }
    };
    bind(api.scan, "iio_create_scan_context");
    bind(api.scanDestroy, "iio_scan_context_destroy");
    bind(api.foundList, "iio_scan_context_get_info_list");
    bind(api.foundListFree, "iio_context_info_list_free");
    bind(api.foundText, "iio_context_info_get_description");
    bind(api.foundUri, "iio_context_info_get_uri");
    bind(api.open, "iio_create_context_from_uri");
    bind(api.destroy, "iio_context_destroy");
    bind(api.setTimeout, "iio_context_set_timeout");
    bind(api.contextValue, "iio_context_get_attr_value");
    bind(api.findDevice, "iio_context_find_device");
    bind(api.findChannel, "iio_device_find_channel");
    bind(api.enable, "iio_channel_enable");
    bind(api.read, "iio_channel_attr_read");
    bind(api.readNumber, "iio_channel_attr_read_longlong");
    bind(api.write, "iio_channel_attr_write");
    bind(api.writeNumber, "iio_channel_attr_write_longlong");
    bind(api.setKernelBuffers, "iio_device_set_kernel_buffers_count");
    bind(api.readRegister, "iio_device_reg_read");
    bind(api.writeRegister, "iio_device_reg_write");
    bind(api.createBuffer, "iio_device_create_buffer");
    bind(api.destroyBuffer, "iio_buffer_destroy");
    bind(api.refill, "iio_buffer_refill");
    bind(api.bufferStart, "iio_buffer_start");
    if (!all) { platform::closeLibrary(lib); return nullptr; }
    loaded = true;
    return &api;
}

constexpr uint32_t ChipMinRate = 2'083'334;     // the converter's lowest rate; below it the Pluto keeps one sample in eight
constexpr unsigned KernelBuffers = 16;          // on the Pluto, 10 ms each
constexpr int AttRange = 72;                    // dB; the gain goes from about -1 to 73, a little less above 1.3 GHz

class Pluto : public Device {
public:
    explicit Pluto(std::string serial) : serial_(std::move(serial)) { describe(); }
    ~Pluto() override { close(); }

    bool open(std::string& error) override
    {
        if (ctx_) return true;
        api_ = iioApi(error);
        if (!api_) return false;
        const bool address = serial_.rfind("ip:", 0) == 0 || serial_.rfind("usb:", 0) == 0;
        const std::string uri = address ? serial_ : find(error);
        if (uri.empty()) return false;
        errno = 0;
        ctx_ = api_->open(uri.c_str());
        if (!ctx_) {
            error = "the Pluto (" + uri + ") cannot be opened: " + (errno ? std::strerror(errno) : "no reason given")
                  + " (is another program using it, or is this user not allowed to?)";
            return false;
        }
        api_->setTimeout(ctx_, 2000);
        IioDevice* phy = api_->findDevice(ctx_, "ad9361-phy");
        adc_ = api_->findDevice(ctx_, "cf-ad9361-lpc");
        IioChannel* txLo = nullptr;
        if (phy) {
            lo_ = api_->findChannel(phy, "altvoltage0", true);
            txLo = api_->findChannel(phy, "altvoltage1", true);
            rx_ = api_->findChannel(phy, "voltage0", false);
        }
        if (adc_) {
            i_ = api_->findChannel(adc_, "voltage0", false);
            q_ = api_->findChannel(adc_, "voltage1", false);
        }
        if (!lo_ || !txLo || !rx_ || !i_ || !q_) { error = "the radio at " + uri + " is not a Pluto"; close(); return false; }
        if (api_->writeNumber(txLo, "powerdown", 1) != 0) { error = "the Pluto did not switch its transmitter off, so it is not used"; close(); return false; }
        api_->enable(i_);
        api_->enable(q_);
        describe();
        auto value = [&](const char* name) { const char* v = api_->contextValue(ctx_, name); return std::string(v ? v : ""); };
        info_.serial = value("hw_serial");
        info_.firmware = value("fw_version");
        // Its range is "[325000000 1 3800000000]" as sold, and wider when it was told that it has an AD9364.
        char text[128] = "";
        long long low = 0, step = 0, high = 0;
        if (api_->read(lo_, "frequency_available", text, sizeof text - 1) > 0 && std::sscanf(text, "[%lld %lld %lld]", &low, &step, &high) == 3 && high > low) {
            info_.minHz = double(low);
            info_.maxHz = double(high);
        }
        for (int db = 0; db <= AttRange; db += 3) info_.attSteps.push_back(float(db));
        info_.agc = true;
        gainSet_ = false;
        return true;
    }

    void close() override
    {
        stop();
        if (ctx_) api_->destroy(ctx_);
        ctx_ = nullptr;
        adc_ = nullptr;
        lo_ = rx_ = i_ = q_ = nullptr;
    }

    const DeviceInfo& info() const override { return info_; }

    bool start(uint32_t rate, Samples samples, std::string& error) override
    {
        if (!ctx_) { error = "the radio is not open"; return false; }
        stop();
        if (!setRate(rate)) { error = "the radio refused " + std::to_string(rate) + " samples a second"; return false; }
        if (!setCentre(centre_)) { error = "the radio could not be tuned"; return false; }
        applyGain();
        api_->setKernelBuffers(adc_, KernelBuffers);
        buffer_ = api_->createBuffer(adc_, rate / 100, false);
        if (!buffer_) { error = "the radio would not start streaming"; return false; }
        lostSome();                                                   // while nobody listened
        rate_ = rate;
        samples_ = std::move(samples);
        stopping_ = ended_ = heard_ = false;
        thread_ = std::thread([this] { read(); });
        for (int n = 0; n < 500 && !heard_ && !ended_; n++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (heard_ && !ended_) return true;
        stop();
        error = "the radio would not start streaming";
        return false;
    }

    void stop() override
    {
        stopping_ = true;                                             // seen after the buffer being read, or the timeout
        if (thread_.joinable()) thread_.join();
        if (buffer_) api_->destroyBuffer(buffer_);
        buffer_ = nullptr;
    }

    bool alive() const override { return !ended_; }

    bool setCentre(double hz) override
    {
        centre_ = hz;
        if (!ctx_ || api_->writeNumber(lo_, "frequency", std::llround(hz)) != 0) return false;
        return agc_ || applyGain();                                   // the highest gain depends on the frequency
    }
    bool setAtt(float db) override { att_ = db; return applyGain(); }
    bool setAgc(bool on) override { agc_ = on; return applyGain(); }
    bool setLna(bool) override { return true; }

private:
    void describe()
    {
        info_ = DeviceInfo{};
        info_.kind = "pluto";
        info_.name = "ADALM-PLUTO";
        info_.library = "libiio";
        info_.rates = {300000, 500000, 1000000, 2000000, 2500000, 3000000, 4000000, 5000000, 6000000};
        info_.minHz = 325e6;
        info_.maxHz = 3800e6;
        info_.spyType = 2;                  // the protocol has no number for a Pluto, and 0 means that there is no radio
        info_.bits = 12;
        info_.finestStep = 1 / 8192.0f;     // a quarter of the converter's own step
        info_.listedType.clear();           // SpyServer has no Pluto, so neither does Airspy's directory
    }
    /// The address of the first Pluto on USB, or of the one with the serial number asked for.
    std::string find(std::string& error)
    {
        std::string uri;
        bool any = false;
        if (IioScan* scan = api_->scan("usb", 0)) {
            IioFound** list = nullptr;
            const std::ptrdiff_t n = api_->foundList(scan, &list);
            for (std::ptrdiff_t k = 0; k < n && uri.empty(); k++) {
                const char* t = api_->foundText(list[k]);             // "0456:b673 (Analog Devices Inc. PlutoSDR (ADALM-PLUTO)), serial=1044..."
                const std::string text = t ? t : "";
                if (text.find("PlutoSDR") == std::string::npos && text.find("0456:b673") == std::string::npos) continue;
                any = true;
                const size_t at = text.find("serial=");
                if (serial_.empty() || (at != std::string::npos && text.substr(at + 7) == serial_)) uri = api_->foundUri(list[k]);
            }
            if (n >= 0) api_->foundListFree(list);
            api_->scanDestroy(scan);
        }
        if (uri.empty()) error = any ? "no Pluto has the serial number " + serial_ : "no Pluto is plugged in";
        return uri;
    }
    bool setRate(uint32_t rate)
    {
        const uint32_t chip = rate < ChipMinRate ? rate * 8 : rate;
        if (api_->writeNumber(rx_, "sampling_frequency", chip) != 0) return false;
        // The stage after the converter passes every sample or one in eight: it is asked for the one rate or the other.
        if (api_->writeNumber(i_, "sampling_frequency", rate) != 0) return false;
        long long got = 0;
        if (api_->readNumber(i_, "sampling_frequency", &got) != 0 || std::abs(double(got) - rate) > 0.001 * rate) return false;
        // The analog filter ends a little inside the band, so that little from beyond its edges folds in.
        return api_->writeNumber(rx_, "rf_bandwidth", std::max<long long>(200000, rate * 4LL / 5)) == 0;
    }
    bool applyGain()
    {
        if (!ctx_) return false;
        if (agc_) { gainSet_ = false; return api_->write(rx_, "gain_control_mode", "slow_attack") > 0; }
        char text[64] = "";
        int low = -1, step = 1, high = 73;                            // "[-1 1 73]"
        if (api_->read(rx_, "hardwaregain_available", text, sizeof text - 1) > 0) std::sscanf(text, "[%d %d %d]", &low, &step, &high);
        const int gain = std::clamp(high - int(std::lround(att_)), low, high);
        if (gainSet_ && gain == gain_) return true;
        gain_ = gain;
        gainSet_ = api_->write(rx_, "gain_control_mode", "manual") > 0 && api_->writeNumber(rx_, "hardwaregain", gain) == 0;
        return gainSet_;
    }
    /// Whether the Pluto's own buffers were full since the last call: a flag of its converter interface, cleared by writing it.
    bool lostSome()
    {
        constexpr uint32_t Status = 0x80000088, Overflow = 4;
        uint32_t v = 0;
        if (api_->readRegister(adc_, Status, &v) != 0 || !(v & Overflow)) return false;
        api_->writeRegister(adc_, Status, Overflow);
        return true;
    }
    /// How far the samples are behind the clock is steady until some are missing. Those that wait on the Pluto when its
    /// buffers are full are still good and come first, so the count is made once they have been read.
    class Losses {
    public:
        explicit Losses(double rate) : rate_(rate) {}
        /// n samples came at `now`, and whether the flag was up. Returns how many were lost before them.
        uint64_t before(size_t n, double now, bool flag)
        {
            const double lag = now - double(count_ += n) / rate_;
            if (flag && !wait_) { wait_ = 2 * KernelBuffers; least_ = lag; }
            if (!wait_) { usual_ = std::min(lag, usual_ + 50e-6 * (now - last_)); last_ = now; return 0; }      // the clocks differ a little
            last_ = now;
            if (wait_ >= KernelBuffers) least_ = lag; else least_ = std::min(least_, lag);
            if (--wait_) return 0;
            const uint64_t lost = uint64_t(std::max(1.0, std::round((least_ - usual_) * rate_)));
            count_ += lost;
            return lost;
        }
    private:
        double rate_, usual_ = 1e18, least_ = 0, last_ = 0;
        uint64_t count_ = 0;
        unsigned wait_ = 0;
    };
    void read()
    {
        Losses losses(rate_);
        const float scale = rate_ < ChipMinRate ? 1 / 1024.0f : 1 / 2048.0f;     // keeping one in eight halves the numbers
        while (!stopping_) {
            const std::ptrdiff_t bytes = api_->refill(buffer_);
            if (bytes <= 0) break;
            const size_t n = size_t(bytes) / (2 * sizeof(int16_t));
            const bool lost = lostSome();
            const auto* raw = static_cast<const int16_t*>(api_->bufferStart(buffer_));
            batch_.resize(n);
            for (size_t k = 0; k < n; k++) batch_[k] = cfloat(float(raw[2 * k]) * scale, float(raw[2 * k + 1]) * scale);
            heard_ = true;
            const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            samples_(batch_.data(), n, losses.before(n, now, lost));
        }
        if (!stopping_) ended_ = true;                                // the radio is gone
    }

    std::string serial_;
    const IioApi* api_ = nullptr;
    IioContext* ctx_ = nullptr;
    IioDevice* adc_ = nullptr;
    IioChannel *lo_ = nullptr, *rx_ = nullptr, *i_ = nullptr, *q_ = nullptr;
    IioBuffer* buffer_ = nullptr;
    DeviceInfo info_;
    uint32_t rate_ = 0;
    double centre_ = 433e6;
    float att_ = 0;
    bool agc_ = true, gainSet_ = false;
    int gain_ = 0;
    Samples samples_;
    std::vector<cfloat> batch_;
    std::thread thread_;
    std::atomic<bool> stopping_{false}, ended_{false}, heard_{false};
};

} // namespace

std::unique_ptr<Device> makePlutoDevice(const std::string& serial) { return std::make_unique<Pluto>(serial); }

} // namespace oss
