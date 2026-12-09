#pragma once
// The OpenSpyServer protocol, version 1: message framing, the IQ block header, and the key=value text that every
// other message carries. docs/PROTOCOL.md is the description; this is the reference implementation of it.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <oss/codec.h>

namespace oss {

constexpr int ProtocolVersion = 1;
constexpr uint16_t DefaultPort = 5556;

enum class Msg : uint8_t {
    Info = 1,      ///< server: what the server and its radio are (text)
    State = 2,     ///< server: the settings a numbered epoch of blocks was received with (text)
    Iq = 3,        ///< server: a block of samples (IqHeader, then the coded samples)
    Status = 4,    ///< server: once a second, how the stream and the machine are doing (text)
    Notice = 5,    ///< server: something the user should read (text: level, text)
    Dropped = 6,   ///< server: samples that were left out for this client (DropNotice)
    Set = 16,      ///< client: settings to change (text)
};

constexpr size_t MsgHeaderSize = 8;
constexpr uint32_t MaxPayload = 4u << 20;      ///< no message is larger; a header that claims more is not ours

struct MsgHeader { Msg type; uint32_t length; };
enum class Parse { Ok, NeedMore, Bad };

/// 'O' 'S' type 0 length(u32, little-endian)
void writeMsgHeader(uint8_t* p, Msg type, uint32_t length);
Parse readMsgHeader(const uint8_t* p, size_t n, MsgHeader& h);
/// A whole message: the header and then the payload.
std::vector<uint8_t> message(Msg type, const void* payload, size_t n);

// ---- text messages ----
using Fields = std::vector<std::pair<std::string, std::string>>;
/// "key=value\n" for each field. A line break inside a value is sent as a space.
std::string encodeFields(const Fields& f);
/// Lines without '=' and empty lines are skipped; the value is everything after the first '='.
Fields parseFields(std::string_view text);
/// The value of the last field with this key; nullptr when there is none.
const std::string* find(const Fields& f, std::string_view key);
std::vector<uint8_t> textMessage(Msg type, const Fields& f);

// ---- IQ blocks ----
constexpr uint8_t CodecRice = 1;            ///< the samples themselves, rounded to the step and Rice coded
constexpr uint8_t CodecTransformRice = 2;   ///< Fourier transforms of the block's samples, rounded to the step and Rice coded
/// The block is transformed in consecutive pieces of 2^transformLog2 samples (IqHeader), a whole number of them.
constexpr uint8_t MinTransformLog2 = 8, MaxTransformLog2 = 16, PreferredTransformLog2 = 11;
/// How encodeIq codes a block. Auto: whichever of the two comes out smaller (the transform where carriers and
/// narrow signals stand over the noise, the samples where there are sharp pulses), judged before coding.
enum class Coding { Auto, Samples, Transform };
enum IqFlags : uint8_t {
    IqGap = 1,             ///< this block does not follow on from the one before it (samples lost, a retune, a restart)
    IqDeviceOverrun = 2,   ///< the radio itself lost samples just before this block (lostBefore says how many)
};

struct IqHeader {
    uint64_t sampleIndex = 0;   ///< index of the first sample since the stream started at this rate; lost samples are counted
    int64_t timeNs = 0;         ///< when the first sample was received: nanoseconds since 1970 UTC by the server's clock
    uint32_t epoch = 0;         ///< which State message's settings these samples were received with
    uint32_t count = 0;         ///< samples in the block
    float step = 0;             ///< a sample is (I + jQ) * step, full scale being 1.0
    float floorDb = 0;          ///< the band's noise floor: power of one sample of it, dB below full scale
    uint32_t clipped = 0;       ///< samples in the block at or beyond full scale
    uint32_t lostBefore = 0;    ///< samples the radio lost immediately before this block
    uint8_t codec = CodecRice;
    uint8_t flags = 0;
    uint8_t transformLog2 = 0;  ///< CodecTransformRice: each transform is of 2^this samples
};
constexpr size_t IqHeaderSize = 48;
void writeIqHeader(uint8_t* p, const IqHeader& h);
bool readIqHeader(const uint8_t* p, size_t n, IqHeader& h);

/// A whole Iq message for x[0..h.count), rounded to h.step and coded (h.codec and h.transformLog2 are set by this).
/// A block that cannot be transformed (not a whole number of pieces of 256 samples or more) is coded as samples.
std::vector<uint8_t> encodeIq(const IqHeader& h, const cfloat* x, Coding coding = Coding::Auto);
/// From an Iq message's payload. false when it is malformed. Never reads outside payload[0..n).
bool decodeIq(const uint8_t* payload, size_t n, IqHeader& h, std::vector<cfloat>& samples);
/// The most samples a block may hold.
constexpr uint32_t MaxBlockSamples = 1u << 18;

// ---- samples left out ----
enum DropCause : uint8_t { DropQueue = 1 };   ///< this client did not take the stream as fast as it was produced
struct DropNotice {
    uint64_t firstIndex = 0;    ///< the first sample left out
    uint64_t count = 0;         ///< how many
    uint32_t epoch = 0;
    uint8_t cause = DropQueue;
};
constexpr size_t DropNoticeSize = 24;
void writeDropNotice(uint8_t* p, const DropNotice& d);
bool readDropNotice(const uint8_t* p, size_t n, DropNotice& d);

} // namespace oss
