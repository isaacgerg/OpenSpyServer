// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// OpenShannon protocol (versions 1 and 2): message framing, the IQ block header, and the key=value text used by every
// other message. docs/PROTOCOL.md is the specification and this is the reference implementation.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <oss/codec.h>

namespace oss {

constexpr int ProtocolVersion = 2;
constexpr int ProtocolVersionMin = 1;
constexpr int ProtocolVersionMax = 2;
constexpr uint16_t DefaultPort = 5555;

enum class Msg : uint8_t {
    Info = 1,      ///< server: describes the server and the radio (text)
    State = 2,     ///< server: the radio settings for one epoch (text)
    Iq = 3,        ///< server: a block of samples (IqHeader, then the coded samples)
    Status = 4,    ///< server: stream and machine health, once a second (text)
    Notice = 5,    ///< server: a message to show to the user (text: level, text)
    Dropped = 6,   ///< server: which samples were skipped for this client (DropNotice)
    Pong = 7,      ///< server: echoes Ping payload (CapPing)
    Set = 16,      ///< client: settings to change (text)
    Hello = 17,    ///< client: opening handshake & version/capability negotiation (text)
    Ping = 18,     ///< client: RTT/keepalive probe (CapPing)
};

enum Cap : uint64_t {
    CapTlv      = 1ull << 0, ///< header byte 3 flags + TLV extension support
    CapFft      = 1ull << 1, ///< server-side spectrum stream
    CapMultiDdc = 1ull << 2, ///< per-client independent virtual channel (channelId)
    CapPing     = 1ull << 3, ///< explicit RTT/keepalive probe
    CapCodecV2  = 1ull << 4, ///< Iq blocks can be packed in more than one way (information only: iq_coders, iq_wraps)
};

constexpr uint8_t MsgFlagHasTlv = 0x01;
constexpr uint16_t TlvTagCritical = 0x8000;

constexpr size_t MsgHeaderSize = 8;
constexpr uint32_t MaxPayload = 4u << 20;      ///< a header claiming more than this is not this protocol

struct MsgHeader { Msg type; uint32_t length; uint8_t flags = 0; };
enum class Parse { Ok, NeedMore, Bad };

/// 'O' 'S' type flags length(u32, little-endian)
void writeMsgHeader(uint8_t* p, Msg type, uint32_t length, uint8_t flags = 0);
Parse readMsgHeader(const uint8_t* p, size_t n, MsgHeader& h);
/// Builds a complete message: header followed by payload.
std::vector<uint8_t> message(Msg type, const void* payload, size_t n, uint8_t flags = 0);

// ---- TLV extensions (gated on CapTlv) ----
struct Tlv {
    uint16_t tag = 0;
    std::vector<uint8_t> value;
};
/// Encodes u16 LE extLen followed by (u16 tag, u16 len, bytes[len]) records.
std::vector<uint8_t> encodeTlvBlock(const std::vector<Tlv>& tlvs);
/// Decodes a TLV prefix from payload[0..n). Sets consumed = 2 + extLen on success.
bool decodeTlvBlock(const uint8_t* payload, size_t n, std::vector<Tlv>& tlvs, size_t& consumed);
/// Builds a complete message with optional TLV prefix (sets MsgFlagHasTlv when tlvs is non-empty).
std::vector<uint8_t> messageWithTlv(Msg type, const std::vector<Tlv>& tlvs, const void* payload, size_t n);

// ---- text messages ----
using Fields = std::vector<std::pair<std::string, std::string>>;
/// "key=value\n" for each field. A line break inside a value is sent as a space.
std::string encodeFields(const Fields& f);
/// Lines without '=' and empty lines are skipped; the value is everything after the first '='.
Fields parseFields(std::string_view text);
/// Returns the value of the last field with this key, or nullptr if there isn't one.
const std::string* find(const Fields& f, std::string_view key);
std::vector<uint8_t> textMessage(Msg type, const Fields& f);

// ---- protocol version & capability negotiation ----
struct Negotiation {
    bool ok = true;
    int proto = 1;
    uint64_t caps = 0;
    std::string error;
};
Negotiation negotiateProtocol(const Fields& clientFields, int serverMin, int serverMax, uint64_t serverCaps);
std::string formatHexCaps(uint64_t caps);
bool parseHexCaps(std::string_view text, uint64_t& out);

// ---- IQ blocks ----
// A block names how it is packed in three layers: the representation (IqHeader::codec, how the integers become
// samples), the integer coder (IqHeader::coder) and the wrapper around the coder's output (IqHeader::wrap).
constexpr uint8_t CoderRice = 0, CoderArith = 1, CoderArith2 = 2;
constexpr uint8_t WrapNone = 0, WrapZstd = 1, WrapXz = 2;
/// The names of the coders, wrappers, and lossy representations in text messages.
const char* coderName(uint8_t id);
const char* wrapName(uint8_t id);
const char* lossyName(uint8_t id);
std::optional<uint8_t> coderId(std::string_view name);
std::optional<uint8_t> wrapId(std::string_view name);
std::optional<uint8_t> lossyId(std::string_view name);
/// The items of a comma-separated list, without the space around them; empty ones are left out.
std::vector<std::string> parseList(std::string_view text);
constexpr uint8_t CodecRice = 1;            ///< samples rounded to the step, then coded
constexpr uint8_t CodecTransformRice = 2;   ///< the block's DFT rounded to the step, then coded
constexpr uint8_t CodecPns = 64;            ///< lossy: active DFT bins + 64-band parametric noise substitution
/// A block is transformed in consecutive pieces of 2^transformLog2 samples (see IqHeader).
constexpr uint8_t MinTransformLog2 = 8, MaxTransformLog2 = 16, PreferredTransformLog2 = 11;
/// Which codec encodeIq uses. Auto picks whichever gives the smaller block: usually the transform when carriers
/// and narrowband signals dominate, and samples when the band is full of sharp impulses.
enum class Coding { Auto, Samples, Transform };
enum IqFlags : uint8_t {
    IqGap = 1,             ///< there is a gap before this block (lost samples, a retune or a restart)
    IqDeviceOverrun = 2,   ///< the radio lost samples just before this block (lostBefore has the count)
};

struct IqHeader {
    uint64_t sampleIndex = 0;   ///< index of the first sample, counted from the start of the stream at this rate (lost samples included)
    int64_t timeNs = 0;         ///< time the first sample was received: ns since 1970 UTC, server clock
    uint32_t epoch = 0;         ///< epoch number of the State message these samples belong to
    uint32_t count = 0;         ///< number of samples in the block
    float step = 0;             ///< a decoded sample is (I + jQ) * step; full scale is 1.0
    float floorDb = 0;          ///< noise floor of the band: power of one complex noise sample, dB relative to full scale
    uint32_t clipped = 0;       ///< number of samples at or above full scale
    uint32_t lostBefore = 0;    ///< number of samples the radio lost just before this block
    uint8_t codec = CodecRice;
    uint8_t flags = 0;
    uint8_t transformLog2 = 0;  ///< CodecTransformRice only: log2 of the transform size
    uint16_t channelId = 0;     ///< bytes 43..44 (CapMultiDdc; 0 in v1)
    uint8_t coder = CoderRice;  ///< byte 45: the integer coder
    uint8_t wrap = WrapNone;    ///< byte 46: the wrapper
};
constexpr size_t IqHeaderSize = 48;
void writeIqHeader(uint8_t* p, const IqHeader& h);
bool readIqHeader(const uint8_t* p, size_t n, IqHeader& h);

/// Maximum number of samples in a block.
constexpr uint32_t MaxBlockSamples = 1u << 18;

/// The most bytes any integer coder produces for a block of count samples. A wrapped payload claiming more is refused.
constexpr size_t maxCoderBytes(uint32_t count) { return 2 * size_t(count) * 7 + count / 128 + 64; }
static_assert(IqHeaderSize + maxCoderBytes(MaxBlockSamples) <= MaxPayload);

/// A compressor put around the coder's output. This library has none of its own; the caller supplies them.
struct Wrapper {
    uint8_t id;             ///< byte 46 of the blocks it packs
    const char* name;
    /// Replaces out with in[0..n) compressed. False if it can't.
    bool (*compress)(const uint8_t* in, size_t n, std::vector<uint8_t>& out);
    /// Fills out with exactly outLen bytes. False if the input is bad or holds any other number of bytes.
    bool (*decompress)(const uint8_t* in, size_t n, uint8_t* out, size_t outLen);
};
/// The wrappers a program has.
struct Packing {
    std::vector<Wrapper> wrappers;
    const Wrapper* find(uint8_t id) const;      ///< nullptr if it isn't there
};

/// A pre-transformed block (1/sqrt(N) scaled DFT pieces), reusable across multiple per-client qualities and PNS.
struct TransformedBlock {
    uint8_t transformLog2 = 0;                  ///< 0 if the block could not be transformed
    std::vector<std::complex<double>> bins;     ///< n complex DFT bins (count / N pieces of N)
};
TransformedBlock transformIq(const cfloat* x, size_t n);

/// A block rounded to its step and not yet packed, so it can be rounded once and packed several ways.
struct QuantisedBlock {
    IqHeader header;                ///< codec and transformLog2 are chosen; coder and wrap are 0
    std::vector<int32_t> ints;      ///< 2 * header.count numbers
};
/// Rounds x[0..h.count) to h.step. Sets codec and transformLog2 itself.
/// A block that can't be split into whole pieces of at least 256 samples is always coded as samples.
QuantisedBlock quantiseIq(const IqHeader& h, const cfloat* x, Coding coding = Coding::Auto);
/// Same as quantiseIq, reusing a precomputed TransformedBlock.
QuantisedBlock quantiseIqFromTransform(const IqHeader& h, const cfloat* x, const TransformedBlock& tb, Coding coding = Coding::Auto);
/// Builds a lossy PNS (representation 64) Iq message from a precomputed TransformedBlock.
/// Active bins with power > floor * 10^(threshDb/10) (plus 1-bin neighbor dilation) are coded at h.step;
/// remaining bins are replaced by a quantized 64-band noise-floor profile synthesized by the decoder.
/// Falls back to exact transform coding if tb.transformLog2 == 0 or floorDb is invalid.
std::vector<uint8_t> packPnsIq(const IqHeader& h, const TransformedBlock& tb, float threshDb = 5.0f,
                               uint8_t coder = CoderArith2, uint8_t wrap = WrapNone, const Packing* packing = nullptr);
/// Builds a complete Iq message. A coder that can't be applied, or whose output is over maxCoderBytes, is replaced by
/// Rice; a wrapper that isn't in packing, or doesn't make the payload smaller, is left out. The header says what was used.
std::vector<uint8_t> packIq(const QuantisedBlock& q, uint8_t coder = CoderRice, uint8_t wrap = WrapNone,
                            const Packing* packing = nullptr);
/// The second half of packIq, for a caller that wants one coded block under several wrappers: coded, a message from
/// packIq without a wrapper, put in wrapper wrap. It is returned as it is where packIq would leave the wrapper off,
/// and if it is not such a message.
std::vector<uint8_t> wrapIq(const std::vector<uint8_t>& coded, uint8_t wrap, const Packing* packing);
namespace detail {
/// packIq with the most bytes the arithmetic coder may produce given by the caller. It exists for tests: no known input
/// reaches maxCoderBytes, so the fallback to Rice can only be run with a lower limit.
std::vector<uint8_t> packIqLimited(const QuantisedBlock& q, uint8_t coder, uint8_t wrap, const Packing* packing, size_t coderLimit);
}
/// packIq(quantiseIq(h, x, coding)): Rice, no wrapper.
std::vector<uint8_t> encodeIq(const IqHeader& h, const cfloat* x, Coding coding = Coding::Auto);

/// Unwraps and decodes an Iq message payload to its 2 * count numbers. Returns false if it is malformed or uses a
/// coder or wrapper that isn't available. Never reads outside payload[0..n).
bool decodeIqInts(const uint8_t* payload, size_t n, IqHeader& h, std::vector<int32_t>& ints, const Packing* packing = nullptr);
/// decodeIqInts, then the numbers turned into samples.
bool decodeIq(const uint8_t* payload, size_t n, IqHeader& h, std::vector<cfloat>& samples, const Packing* packing = nullptr);

// ---- dropped samples ----
enum DropCause : uint8_t { DropQueue = 1 };   ///< this client's queue filled up
struct DropNotice {
    uint64_t firstIndex = 0;    ///< index of the first skipped sample
    uint64_t count = 0;         ///< number of samples skipped
    uint32_t epoch = 0;
    uint8_t cause = DropQueue;
};
constexpr size_t DropNoticeSize = 24;
void writeDropNotice(uint8_t* p, const DropNotice& d);
bool readDropNotice(const uint8_t* p, size_t n, DropNotice& d);

} // namespace oss
