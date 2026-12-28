// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// RFC 6455 WebSocket: the opening handshake's answer key, and the frames. Browser clients (WebAssembly ones) carry the
// OpenShannon messages in binary frames, one message a frame.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace oss::ws {

enum Opcode : uint8_t { Continuation = 0x0, Text = 0x1, Binary = 0x2, Close = 0x8, Ping = 0x9, Pong = 0xA };

enum CloseCode : uint16_t { Normal = 1000, ProtocolError = 1002, Unsupported = 1003, TooBig = 1009 };

/// The SHA-1 of the bytes (20 of them).
std::vector<uint8_t> sha1(const std::string& data);
std::string base64(const std::vector<uint8_t>& data);
/// Sec-WebSocket-Accept for the client's Sec-WebSocket-Key.
std::string acceptKey(const std::string& clientKey);

/// The header of a frame from the server (never masked) with this payload length.
std::vector<uint8_t> frameHeader(uint8_t opcode, uint64_t length, bool fin = true);
/// A whole frame from the server.
std::vector<uint8_t> frame(uint8_t opcode, const uint8_t* payload, size_t length);
/// A Close frame with this code.
std::vector<uint8_t> closeFrame(uint16_t code);

struct Frame {
    uint8_t opcode = 0;
    bool fin = false;
    std::vector<uint8_t> payload;        // unmasked
};

enum class Parse { NeedMore, Frame, Bad };

/// Reads one frame from a client. Bad sets the close code to answer with: frames from a client must be masked, with no
/// reserved bits, control frames whole and short, and none longer than maxPayload.
Parse parseFrame(const uint8_t* data, size_t n, size_t maxPayload, Frame& out, size_t& used, uint16_t& closeCode);

} // namespace oss::ws
