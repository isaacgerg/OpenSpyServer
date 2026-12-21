// SPDX-License-Identifier: AGPL-3.0-only
#include "mux.h"

#include <cstring>
#include <oss/protocol.h>

namespace oss {

namespace {

inline uint32_t readU32Le(const uint8_t* p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool isHttpMethodPrefix(const uint8_t* p)
{
    static constexpr const char* Prefixes[] = {"GET ", "POST", "HEAD", "PUT ", "DELE", "OPTI", "PATC"};
    for (const char* m : Prefixes) {
        if (std::memcmp(p, m, 4) == 0) return true;
    }
    return false;
}

} // namespace

WireProtocol classifyPrefix(const uint8_t* data, size_t n)
{
    if (n < 4) return WireProtocol::Pending;

    // 1. SpyServer CmdHello: u32 cmd == 0, u32 bodyLen in [4, 4096], u32 protoVer with major == 2 (byte 11 == 0x02)
    if (data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x00 && data[3] == 0x00) {
        if (n < 12) return WireProtocol::Pending;
        const uint32_t bodyLen = readU32Le(data + 4);
        if (bodyLen < 4 || bodyLen > 4096) return WireProtocol::Invalid;
        if (data[11] != 0x02) return WireProtocol::Invalid;
        return WireProtocol::SpyServer;
    }

    // 2. OpenSpyServer: 'O' 'S' (Set=0x10 | Hello=0x11) 0x00, followed by u32 LE length <= MaxPayload
    if (data[0] == 0x4F && data[1] == 0x53 &&
        (data[2] == uint8_t(Msg::Set) || data[2] == uint8_t(Msg::Hello)) &&
        data[3] == 0x00) {
        if (n < MsgHeaderSize) return WireProtocol::Pending;
        const uint32_t length = readU32Le(data + 4);
        if (length > MaxPayload) return WireProtocol::Invalid;
        return WireProtocol::Oss;
    }

    // 3. HTTP / WebSocket (upgrade always starts with HTTP GET)
    if (isHttpMethodPrefix(data)) {
        return WireProtocol::Http;
    }

    return WireProtocol::Invalid;
}

} // namespace oss
