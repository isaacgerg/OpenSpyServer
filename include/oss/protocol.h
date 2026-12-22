// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// OpenShannon protocol (versions 1 and 2): message framing, the IQ block header, and the key=value text used by every
// other message. docs/PROTOCOL.md is the specification and this is the reference implementation.
#include <cstddef>
#include <cstdint>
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
    CapCodecV2  = 1ull << 4, ///< future IQ compression codecs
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
constexpr uint8_t CodecRice = 1;            ///< samples rounded to the step, then Rice coded
constexpr uint8_t CodecTransformRice = 2;   ///< the block's DFT rounded to the step, then Rice coded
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
    uint8_t subCodec = 0;       ///< byte 45 (CapCodecV2; 0 in v1)
};
constexpr size_t IqHeaderSize = 48;
void writeIqHeader(uint8_t* p, const IqHeader& h);
bool readIqHeader(const uint8_t* p, size_t n, IqHeader& h);

/// Builds a complete Iq message from x[0..h.count), rounded to h.step. Sets h.codec and h.transformLog2 itself.
/// A block that can't be split into whole pieces of at least 256 samples is always coded as samples.
std::vector<uint8_t> encodeIq(const IqHeader& h, const cfloat* x, Coding coding = Coding::Auto);
/// Decodes an Iq message payload. Returns false if it is malformed. Never reads outside payload[0..n).
bool decodeIq(const uint8_t* payload, size_t n, IqHeader& h, std::vector<cfloat>& samples);
/// Maximum number of samples in a block.
constexpr uint32_t MaxBlockSamples = 1u << 18;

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
