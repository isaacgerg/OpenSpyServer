// SPDX-License-Identifier: AGPL-3.0-only
#include "websocket.h"

namespace oss::ws {

namespace {
uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
} // namespace

std::vector<uint8_t> sha1(const std::string& data)
{
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::vector<uint8_t> m(data.begin(), data.end());
    const uint64_t bits = uint64_t(data.size()) * 8;
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; i--) m.push_back(uint8_t(bits >> (8 * i)));
    for (size_t at = 0; at < m.size(); at += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = uint32_t(m[at + 4 * i]) << 24 | uint32_t(m[at + 4 * i + 1]) << 16 | uint32_t(m[at + 4 * i + 2]) << 8 | m[at + 4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::vector<uint8_t> out;
    for (uint32_t v : h) for (int i = 3; i >= 0; i--) out.push_back(uint8_t(v >> (8 * i)));
    return out;
}

std::string base64(const std::vector<uint8_t>& d)
{
    static const char* abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < d.size(); i += 3) {
        const uint32_t v = uint32_t(d[i]) << 16 | (i + 1 < d.size() ? uint32_t(d[i + 1]) << 8 : 0) | (i + 2 < d.size() ? d[i + 2] : 0);
        out += abc[v >> 18 & 63];
        out += abc[v >> 12 & 63];
        out += i + 1 < d.size() ? abc[v >> 6 & 63] : '=';
        out += i + 2 < d.size() ? abc[v & 63] : '=';
    }
    return out;
}

std::string acceptKey(const std::string& clientKey)
{
    return base64(sha1(clientKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
}

std::vector<uint8_t> frameHeader(uint8_t opcode, uint64_t length, bool fin)
{
    std::vector<uint8_t> h{uint8_t((fin ? 0x80 : 0) | (opcode & 0x0F))};
    if (length < 126) {
        h.push_back(uint8_t(length));
    } else if (length <= 0xFFFF) {
        h.push_back(126);
        h.push_back(uint8_t(length >> 8));
        h.push_back(uint8_t(length));
    } else {
        h.push_back(127);
        for (int i = 7; i >= 0; i--) h.push_back(uint8_t(length >> (8 * i)));
    }
    return h;
}

std::vector<uint8_t> frame(uint8_t opcode, const uint8_t* payload, size_t length)
{
    std::vector<uint8_t> f = frameHeader(opcode, length);
    if (length) f.insert(f.end(), payload, payload + length);
    return f;
}

std::vector<uint8_t> closeFrame(uint16_t code)
{
    const uint8_t body[2] = {uint8_t(code >> 8), uint8_t(code)};
    return frame(Close, body, sizeof body);
}

Parse parseFrame(const uint8_t* d, size_t n, size_t maxPayload, Frame& out, size_t& used, uint16_t& closeCode)
{
    if (n < 2) return Parse::NeedMore;
    const bool fin = d[0] & 0x80, masked = d[1] & 0x80;
    const uint8_t opcode = d[0] & 0x0F;
    closeCode = ProtocolError;
    if (d[0] & 0x70) return Parse::Bad;                                       // no extension was agreed
    if (!masked) return Parse::Bad;                                           // a client must mask every frame
    const bool control = opcode & 0x08;
    if (opcode != Continuation && opcode != Text && opcode != Binary && opcode != Close && opcode != Ping && opcode != Pong) return Parse::Bad;
    uint64_t length = d[1] & 0x7F;
    size_t at = 2;
    if (length == 126) {
        if (n < 4) return Parse::NeedMore;
        length = uint64_t(d[2]) << 8 | d[3];
        at = 4;
    } else if (length == 127) {
        if (n < 10) return Parse::NeedMore;
        length = 0;
        for (int i = 0; i < 8; i++) length = length << 8 | d[2 + i];
        at = 10;
        if (length >> 63) return Parse::Bad;
    }
    if (control && (!fin || length > 125)) return Parse::Bad;
    if (length > maxPayload) { closeCode = TooBig; return Parse::Bad; }
    if (n < at + 4 + length) return Parse::NeedMore;
    const uint8_t* mask = d + at;
    at += 4;
    out.opcode = opcode;
    out.fin = fin;
    out.payload.resize(size_t(length));
    for (size_t i = 0; i < length; i++) out.payload[i] = d[at + i] ^ mask[i & 3];
    used = at + size_t(length);
    return Parse::Frame;
}

} // namespace oss::ws
