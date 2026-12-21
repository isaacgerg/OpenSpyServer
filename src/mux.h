// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Single-port multi-protocol auto-detection (client-speaks-first).
// Buffers incoming bytes without MSG_PEEK and classifies the connection as
// OpenSpyServer, SpyServer, HTTP/SSE, or Invalid.
#include <cstddef>
#include <cstdint>

namespace oss {

enum class WireProtocol {
    Pending,    ///< need more bytes before deciding
    Oss,        ///< OpenSpyServer ('O', 'S', Set|Hello, 0x00, len <= 4 MiB)
    SpyServer,  ///< SpyServer CmdHello (0, 0, 0, 0, bodyLen in [4, 4096], verMajor == 2)
    Http,       ///< HTTP/1.1 request (GET/POST/HEAD/PUT/DELETE/OPTIONS/PATCH)
    Invalid,    ///< unrecognized prefix or malformed framing
};

/// Classifies the initial bytes received from a client.
/// Never classifies on fewer than 4 bytes so HTTP "OPTIONS" cannot collide with OSS "OS".
WireProtocol classifyPrefix(const uint8_t* data, size_t n);

} // namespace oss
