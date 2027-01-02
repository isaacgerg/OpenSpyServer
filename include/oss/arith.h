// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Integer coder 1: an adaptive binary arithmetic coder for the rounded numbers of an Iq block. Integer arithmetic only,
// so every implementation makes the same bytes. docs/PROTOCOL.md ("Coder 1: arithmetic") is the specification.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace oss {

/// Codes v[0..n) and appends the bytes to out. v holds I and Q (or Re and Im) in turn, each of magnitude at most
/// MaxQuantised. pieceLog2 says which numbers are each other's neighbours: the block's transformLog2 if v holds
/// transforms, 0 if it holds samples.
void arithEncode(const int32_t* v, size_t n, uint32_t pieceLog2, std::vector<uint8_t>& out);

/// Decodes n integers coded with the same pieceLog2. Returns false if the data is truncated or invalid. Never reads
/// outside data[0..bytes), whatever the input contains.
bool arithDecode(const uint8_t* data, size_t bytes, int32_t* out, size_t n, uint32_t pieceLog2);

/// Integer coder 2: adaptive binary arithmetic coder with shared Re/Im tables and complex neighbor context.
void arith2Encode(const int32_t* v, size_t n, uint32_t pieceLog2, std::vector<uint8_t>& out);
bool arith2Decode(const uint8_t* data, size_t bytes, int32_t* out, size_t n, uint32_t pieceLog2);

/// Adaptive 2-bit-context binary arithmetic coder for boolean masks (used by representation 64: PNS).
void arithMaskEncode(const uint8_t* bits, size_t n, std::vector<uint8_t>& out);
bool arithMaskDecode(const uint8_t* data, size_t bytes, uint8_t* out, size_t n);

} // namespace oss
