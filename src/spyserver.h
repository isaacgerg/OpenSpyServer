// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Clean-room SpyServer wire protocol implementation derived from the observed
// wire format in docs/SPYSERVER_WIRE.md (little-endian TCP framing, control commands, IQ and FFT frames).
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <oss/codec.h>

namespace oss::spy {

constexpr uint32_t ProtocolId = (2u << 24) | 1922u;
constexpr size_t CommandHeaderSize = 8;
constexpr size_t MessageHeaderSize = 20;
constexpr size_t DeviceInfoBodySize = 48;
constexpr size_t ClientSyncBodySize = 40;
constexpr uint32_t MaxCommandBody = 4096;

enum CommandType : uint32_t {
    CmdHello      = 0,
    CmdGetSetting = 1,
    CmdSetSetting = 2,
    CmdPing       = 3,
};

enum MessageType : uint32_t {
    MsgDeviceInfo = 0,
    MsgClientSync = 1,
    MsgPong       = 2,
    MsgUint8Iq    = 100,
    MsgInt16Iq    = 101,
    MsgInt24Iq    = 102,
    MsgFloatIq    = 103,
    MsgUint8Fft   = 301,
};

enum StreamType : uint32_t {
    StreamStatus = 0,
    StreamIq     = 1,
    StreamFft    = 4,
};

enum StreamingMode : uint32_t {
    ModeIqOnly  = 1,
    ModeFftOnly = 4,
    ModeFftIq   = 5,
};

enum IqFormat : uint32_t {
    FormatUint8   = 1,
    FormatInt16   = 2,
    FormatInt24   = 3,
    FormatFloat32 = 4,
};

enum SettingType : uint32_t {
    SettingStreamingMode    = 0,
    SettingStreamingEnabled = 1,
    SettingGain             = 2,
    SettingIqFormat         = 100,
    SettingIqFrequency      = 101,
    SettingIqDecimation     = 102,
    SettingIqDigitalGain    = 103,
    SettingFftFormat        = 200,
    SettingFftFrequency     = 201,
    SettingFftDbOffset      = 203,
    SettingFftDbRange       = 204,
    SettingFftDisplayPixels = 205,
    SettingFftZoom          = 206,
    SettingDeviceCenterFreq = 207,
};

enum DeviceType : uint32_t {
    DeviceAirspyOne = 1,                // the Airspy R2 and Mini
    DeviceAirspyHf  = 2,
    DeviceRtlSdr    = 3,
};

struct DeviceInfoMsg {
    uint32_t deviceType = DeviceAirspyHf;
    uint32_t serial = 0;
    uint32_t maxSampleRate = 768000;
    uint32_t maxBandwidth = 660480;
    uint32_t decimationStages = 9;
    uint32_t gainStages = 9;
    uint32_t maxGainIndex = 8;
    uint32_t minFrequency = 500;
    uint32_t maxFrequency = 260000000;
    uint32_t resolution = 24;
    uint32_t minIqDecimation = 0;
    uint32_t forcedIqFormat = 0;
};

struct ClientSyncMsg {
    uint32_t canControl = 0;
    uint32_t gain = 0;
    uint32_t deviceCentre = 0;
    uint32_t iqCentre = 0;
    uint32_t fftCentre = 0;
    uint32_t minIqCentre = 0;
    uint32_t maxIqCentre = 0;
    uint32_t minFftCentre = 0;
    uint32_t maxFftCentre = 0;
    uint32_t flags = 1;
    bool operator==(const ClientSyncMsg&) const = default;
};

struct Command {
    uint32_t cmd = 0;
    std::vector<uint8_t> body;
};

enum class ParseResult { Ok, NeedMore, Bad };

/// Parses one SpyServer command from buf[0..n). Advances consumed on Ok.
ParseResult parseCommand(const uint8_t* buf, size_t n, Command& out, size_t& consumed);

/// Decodes CmdHello body. Returns false if malformed or protocol major != 2.
bool decodeHello(const std::vector<uint8_t>& body, uint32_t& protocolVersion, std::string& clientName);

/// Decodes CmdGetSetting body (4 bytes: u32 setting).
bool decodeGetSetting(const std::vector<uint8_t>& body, uint32_t& setting);

/// Decodes CmdSetSetting body (8 bytes: u32 setting, u32 value).
bool decodeSetSetting(const std::vector<uint8_t>& body, uint32_t& setting, uint32_t& value);

/// Encodes a generic SpyServer server->client message with 20-byte header.
std::vector<uint8_t> encodeMessage(uint32_t messageType, uint32_t streamType, uint32_t seq,
                                   const void* body, size_t bodySize, uint16_t gainOrFlags = 0);

std::vector<uint8_t> encodeDeviceInfo(const DeviceInfoMsg& info, uint32_t seq);
std::vector<uint8_t> encodeClientSync(const ClientSyncMsg& sync, uint32_t seq);
std::vector<uint8_t> encodePong(const void* payload, size_t len, uint32_t seq);

/// Per-client SpyServer session state (settings, sequence counters, DDC/FFT state).
struct SessionState {
    bool helloReceived = false;
    uint32_t clientProtocolVersion = 0;
    uint32_t streamingMode = ModeIqOnly;
    bool streamingEnabled = false;
    uint32_t iqFormat = FormatInt16;
    uint32_t iqFrequency = 0;
    uint32_t iqDecimation = 0;
    int32_t iqDigitalGainDb = -1; // -1 = auto digital gain for integer IQ formats
    int32_t autoGainDb = 0;
    uint32_t fftFormat = 1; // Uint8
    uint32_t fftFrequency = 0;
    uint32_t fftDecimation = 0;
    int32_t fftDbOffset = 0;
    uint32_t fftDbRange = 120;
    uint32_t fftDisplayPixels = 1024;

    uint32_t statusSeq = 0;
    uint32_t iqSeq = 0;
    uint32_t fftSeq = 0;
    double lastFftTime = 0;

    // Lightweight per-client DDC/decimation state
    double ncoPhase = 0;
    cfloat decAccum{0.0f, 0.0f};
    uint32_t decCount = 0;

    bool wantsIq() const { return streamingEnabled && (streamingMode == ModeIqOnly || streamingMode == ModeFftIq); }
    bool wantsFft() const { return streamingEnabled && (streamingMode == ModeFftOnly || streamingMode == ModeFftIq); }
};

/// Encodes IQ samples into a SpyServer IQ frame (Uint8/Int16/Int24/Float32),
/// applying optional frequency shift, power-of-2 decimation, and digital gain.
/// Returns empty vector if decimation did not yet produce any output samples.
std::vector<uint8_t> encodeIqFrame(SessionState& st, const cfloat* samples, size_t count,
                                   double deviceCentreHz, uint32_t deviceRate);

/// Encodes a Uint8Fft spectrum frame from raw complex samples using oss::Fft.
/// Supports power-of-2 targetFftSize from 256 up to 65536 (clamped to count).
std::vector<uint8_t> encodeFftFrame(SessionState& st, const cfloat* samples, size_t count,
                                    size_t targetFftSize = 1024);

} // namespace oss::spy
