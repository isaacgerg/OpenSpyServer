// SPDX-License-Identifier: AGPL-3.0-only
#include "spyserver.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstring>
#include <map>
#include <memory>

namespace oss::spy {

namespace {

inline void put32(uint8_t* p, uint32_t v)
{
    p[0] = uint8_t(v & 0xff);
    p[1] = uint8_t((v >> 8) & 0xff);
    p[2] = uint8_t((v >> 16) & 0xff);
    p[3] = uint8_t((v >> 24) & 0xff);
}

inline uint32_t get32(const uint8_t* p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline void put16(uint8_t* p, uint16_t v)
{
    p[0] = uint8_t(v & 0xff);
    p[1] = uint8_t((v >> 8) & 0xff);
}

inline float clampUnit(float v)
{
    if (!std::isfinite(v)) return 0.0f;
    return std::clamp(v, -1.0f, 1.0f);
}

const Fft& spyFftFor(size_t n)
{
    thread_local std::map<size_t, std::unique_ptr<Fft>> cache;
    auto& f = cache[n];
    if (!f) f = std::make_unique<Fft>(n);
    return *f;
}

} // namespace

ParseResult parseCommand(const uint8_t* buf, size_t n, Command& out, size_t& consumed)
{
    consumed = 0;
    if (n < CommandHeaderSize) return ParseResult::NeedMore;
    const uint32_t cmd = get32(buf);
    const uint32_t bodySize = get32(buf + 4);
    if (cmd > CmdPing || bodySize > MaxCommandBody) return ParseResult::Bad;
    if (n < CommandHeaderSize + bodySize) return ParseResult::NeedMore;
    out.cmd = cmd;
    out.body.assign(buf + CommandHeaderSize, buf + CommandHeaderSize + bodySize);
    consumed = CommandHeaderSize + bodySize;
    return ParseResult::Ok;
}

bool decodeHello(const std::vector<uint8_t>& body, uint32_t& protocolVersion, std::string& clientName)
{
    if (body.size() < 4) return false;
    protocolVersion = get32(body.data());
    if ((protocolVersion >> 24) != 2u) return false;
    clientName.clear();
    if (body.size() > 4) {
        size_t len = body.size() - 4;
        while (len > 0 && body[4 + len - 1] == 0) len--;
        clientName.assign(reinterpret_cast<const char*>(body.data() + 4), len);
    }
    if (clientName.empty()) clientName = "spyserver-client";
    return true;
}

bool decodeGetSetting(const std::vector<uint8_t>& body, uint32_t& setting)
{
    if (body.size() < 4) return false;
    setting = get32(body.data());
    return true;
}

bool decodeSetSetting(const std::vector<uint8_t>& body, uint32_t& setting, uint32_t& value)
{
    if (body.size() < 8) return false;
    setting = get32(body.data());
    value = get32(body.data() + 4);
    return true;
}

std::vector<uint8_t> encodeMessage(uint32_t messageType, uint32_t streamType, uint32_t seq,
                                   const void* body, size_t bodySize, uint16_t gainOrFlags)
{
    std::vector<uint8_t> out(MessageHeaderSize + bodySize);
    const uint32_t packedType = (messageType & 0xFFFFu) | (uint32_t(gainOrFlags) << 16);
    put32(out.data() + 0, ProtocolId);
    put32(out.data() + 4, packedType);
    put32(out.data() + 8, streamType);
    put32(out.data() + 12, seq);
    put32(out.data() + 16, uint32_t(bodySize));
    if (bodySize && body) std::memcpy(out.data() + MessageHeaderSize, body, bodySize);
    return out;
}

std::vector<uint8_t> encodeDeviceInfo(const DeviceInfoMsg& info, uint32_t seq)
{
    uint8_t body[DeviceInfoBodySize];
    put32(body + 0, info.deviceType);
    put32(body + 4, info.serial);
    put32(body + 8, info.maxSampleRate);
    put32(body + 12, info.maxBandwidth);
    put32(body + 16, info.decimationStages);
    put32(body + 20, info.gainStages);
    put32(body + 24, info.maxGainIndex);
    put32(body + 28, info.minFrequency);
    put32(body + 32, info.maxFrequency);
    put32(body + 36, info.resolution);
    put32(body + 40, info.minIqDecimation);
    put32(body + 44, info.forcedIqFormat);
    return encodeMessage(MsgDeviceInfo, StreamStatus, seq, body, sizeof body);
}

std::vector<uint8_t> encodeClientSync(const ClientSyncMsg& sync, uint32_t seq)
{
    uint8_t body[ClientSyncBodySize];
    put32(body + 0, sync.canControl);
    put32(body + 4, sync.gain);
    put32(body + 8, sync.deviceCentre);
    put32(body + 12, sync.iqCentre);
    put32(body + 16, sync.fftCentre);
    put32(body + 20, sync.minIqCentre);
    put32(body + 24, sync.maxIqCentre);
    put32(body + 28, sync.minFftCentre);
    put32(body + 32, sync.maxFftCentre);
    put32(body + 36, sync.flags);
    return encodeMessage(MsgClientSync, StreamStatus, seq, body, sizeof body);
}

std::vector<uint8_t> encodePong(const void* payload, size_t len, uint32_t seq)
{
    return encodeMessage(MsgPong, StreamStatus, seq, payload, len);
}

std::vector<uint8_t> encodeIqFrame(SessionState& st, const cfloat* samples, size_t count,
                                   double deviceCentreHz, uint32_t deviceRate)
{
    if (!samples || count == 0) return {};

    const uint32_t stage = std::min<uint32_t>(st.iqDecimation, 9u);
    const uint32_t factor = 1u << stage;
    const double shiftHz = (st.iqFrequency > 0) ? (double(st.iqFrequency) - deviceCentreHz) : 0.0;
    const bool needShift = (stage > 0 || st.streamingMode != ModeIqOnly) && std::abs(shiftHz) > 0.5 && deviceRate > 0;

    std::vector<cfloat> work;
    const cfloat* src = samples;
    size_t outCount = count;

    if (factor > 1 || needShift) {
        work.reserve(count / factor + 1);
        const double dPhase = needShift ? (-2.0 * M_PI * shiftHz / double(deviceRate)) : 0.0;
        const float invFactor = 1.0f / float(factor);
        for (size_t i = 0; i < count; i++) {
            cfloat s = samples[i];
            if (needShift) {
                const float c = float(std::cos(st.ncoPhase));
                const float sn = float(std::sin(st.ncoPhase));
                s = cfloat(s.real() * c - s.imag() * sn, s.real() * sn + s.imag() * c);
                st.ncoPhase += dPhase;
                if (st.ncoPhase > M_PI) st.ncoPhase -= 2.0 * M_PI;
                else if (st.ncoPhase < -M_PI) st.ncoPhase += 2.0 * M_PI;
            }
            if (factor == 1) {
                work.push_back(s);
            } else {
                st.decAccum += s;
                st.decCount++;
                if (st.decCount == factor) {
                    work.push_back(st.decAccum * invFactor);
                    st.decAccum = {0.0f, 0.0f};
                    st.decCount = 0;
                }
            }
        }
        src = work.data();
        outCount = work.size();
    }

    if (outCount == 0) return {};

    uint32_t msgType = MsgInt16Iq;
    size_t bytesPerSample = 4;
    switch (st.iqFormat) {
    case FormatUint8:   msgType = MsgUint8Iq;  bytesPerSample = 2; break;
    case FormatInt16:   msgType = MsgInt16Iq;  bytesPerSample = 4; break;
    case FormatInt24:   msgType = MsgInt24Iq;  bytesPerSample = 6; break;
    case FormatFloat32: msgType = MsgFloatIq;  bytesPerSample = 8; break;
    default:            msgType = MsgInt16Iq;  bytesPerSample = 4; break;
    }

    // Apply manual or automatic digital gain for integer IQ formats (reported in hi16 of messageType)
    int32_t appliedGainDb = 0;
    if (msgType != MsgFloatIq) {
        if (st.iqDigitalGainDb >= 0) {
            appliedGainDb = std::clamp(st.iqDigitalGainDb, 0, 96);
        } else {
            float peak = 1e-6f;
            for (size_t i = 0; i < outCount; i++) {
                peak = std::max(peak, std::max(std::abs(src[i].real()), std::abs(src[i].imag())));
            }
            const int32_t targetDb = std::clamp(int32_t(std::floor(20.0 * std::log10(0.5 / double(peak)))), 0, 96);
            // Smooth upward gain slowly, drop immediately on strong signals to avoid clipping
            if (targetDb < st.autoGainDb) st.autoGainDb = targetDb;
            else if (targetDb > st.autoGainDb) st.autoGainDb += std::min<int32_t>(2, targetDb - st.autoGainDb);
            appliedGainDb = st.autoGainDb;
        }
    }
    const float gainScale = appliedGainDb > 0 ? std::pow(10.0f, float(appliedGainDb) / 20.0f) : 1.0f;

    const size_t bodySize = outCount * bytesPerSample;
    std::vector<uint8_t> frame(MessageHeaderSize + bodySize);
    const uint16_t gainField = uint16_t(std::clamp(appliedGainDb, 0, 65535));
    const uint32_t packedType = (msgType & 0xFFFFu) | (uint32_t(gainField) << 16);
    put32(frame.data() + 0, ProtocolId);
    put32(frame.data() + 4, packedType);
    put32(frame.data() + 8, StreamIq);
    put32(frame.data() + 12, st.iqSeq++);
    put32(frame.data() + 16, uint32_t(bodySize));

    uint8_t* dst = frame.data() + MessageHeaderSize;
    switch (msgType) {
    case MsgUint8Iq:
        for (size_t i = 0; i < outCount; i++) {
            const float re = clampUnit(src[i].real() * gainScale);
            const float im = clampUnit(src[i].imag() * gainScale);
            dst[2 * i + 0] = uint8_t(std::clamp(int(std::lround(re * 127.0f)) + 128, 0, 255));
            dst[2 * i + 1] = uint8_t(std::clamp(int(std::lround(im * 127.0f)) + 128, 0, 255));
        }
        break;
    case MsgInt16Iq:
        for (size_t i = 0; i < outCount; i++) {
            const int16_t re = int16_t(std::clamp(int(std::lround(clampUnit(src[i].real() * gainScale) * 32767.0f)), -32768, 32767));
            const int16_t im = int16_t(std::clamp(int(std::lround(clampUnit(src[i].imag() * gainScale) * 32767.0f)), -32768, 32767));
            put16(dst + 4 * i + 0, uint16_t(re));
            put16(dst + 4 * i + 2, uint16_t(im));
        }
        break;
    case MsgInt24Iq:
        for (size_t i = 0; i < outCount; i++) {
            const int32_t re = int32_t(std::clamp(long(std::lround(clampUnit(src[i].real() * gainScale) * 8388607.0f)), -8388608l, 8388607l));
            const int32_t im = int32_t(std::clamp(long(std::lround(clampUnit(src[i].imag() * gainScale) * 8388607.0f)), -8388608l, 8388607l));
            dst[6 * i + 0] = uint8_t(re & 0xff);
            dst[6 * i + 1] = uint8_t((re >> 8) & 0xff);
            dst[6 * i + 2] = uint8_t((re >> 16) & 0xff);
            dst[6 * i + 3] = uint8_t(im & 0xff);
            dst[6 * i + 4] = uint8_t((im >> 8) & 0xff);
            dst[6 * i + 5] = uint8_t((im >> 16) & 0xff);
        }
        break;
    case MsgFloatIq:
        for (size_t i = 0; i < outCount; i++) {
            const float re = src[i].real();
            const float im = src[i].imag();
            uint32_t ure = 0, uim = 0;
            std::memcpy(&ure, &re, 4);
            std::memcpy(&uim, &im, 4);
            put32(dst + 8 * i + 0, ure);
            put32(dst + 8 * i + 4, uim);
        }
        break;
    default:
        break;
    }

    return frame;
}

std::vector<uint8_t> encodeFftFrame(SessionState& st, const cfloat* samples, size_t count, size_t targetFftSize)
{
    if (!samples || count < 256) return {};
    size_t fftSize = 256;
    const size_t cap = std::min<size_t>(std::clamp<size_t>(targetFftSize, 256u, 65536u), count);
    while ((fftSize << 1) <= cap) fftSize <<= 1;
    const cfloat* tail = samples + (count - fftSize);
    const uint32_t pixels = std::clamp<uint32_t>(st.fftDisplayPixels ? st.fftDisplayPixels : 1024u, 64u, 8192u);

    std::vector<std::complex<double>> buf(fftSize);
    const double invN = 1.0 / double(fftSize);
    for (size_t i = 0; i < fftSize; i++) {
        const double win = 0.5 * (1.0 - std::cos(2.0 * M_PI * double(i) / double(fftSize - 1)));
        buf[i] = std::complex<double>(tail[i].real(), tail[i].imag()) * win;
    }
    spyFftFor(fftSize).forward(buf.data());

    // Shift DC to center and convert to dBFS
    std::vector<double> db(fftSize);
    const double norm = invN * invN * 4.0; // coherent gain of Hann window = 0.5 -> 0.25 power
    for (size_t i = 0; i < fftSize; i++) {
        const size_t srcIdx = (i + fftSize / 2) % fftSize;
        const double pwr = std::norm(buf[srcIdx]) * norm;
        db[i] = 10.0 * std::log10(std::max(pwr, 1e-20));
    }

    const double topDb = double(st.fftDbOffset);
    const double rangeDb = double(std::clamp<uint32_t>(st.fftDbRange ? st.fftDbRange : 120u, 10u, 200u));
    const double floorDb = topDb - rangeDb;

    std::vector<uint8_t> body(pixels);
    for (uint32_t px = 0; px < pixels; px++) {
        const size_t b0 = size_t(double(px) * double(fftSize) / double(pixels));
        const size_t b1 = std::max(b0 + 1, size_t(double(px + 1) * double(fftSize) / double(pixels)));
        double peak = -200.0;
        for (size_t b = b0; b < b1 && b < fftSize; b++) peak = std::max(peak, db[b]);
        const double normVal = (peak - floorDb) / rangeDb;
        body[px] = uint8_t(std::clamp(int(std::lround(normVal * 255.0)), 0, 255));
    }

    return encodeMessage(MsgUint8Fft, StreamFft, st.fftSeq++, body.data(), body.size());
}

} // namespace oss::spy
