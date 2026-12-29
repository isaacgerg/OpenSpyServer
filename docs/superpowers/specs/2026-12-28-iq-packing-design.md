# OpenShannon IQ packing: more than one way to code a block

Date: 2026-12-28. Status: approved and implemented.

## Intent

OpenShannon should be able to pack IQ blocks in more than one way, and the spec should prove that new packing methods
can be added without breaking anyone. This round adds three methods beside today's Rice code:

* an adaptive arithmetic coder for the rounded integers (lossless, about 5% smaller than Rice on a live 40 m capture);
* zstd, applied on top of the integer coder's output (lossless, about 3% smaller);
* xz, the same way (lossless, about 2% smaller).

Bandwidth is the secondary goal. The primary goal is that the spec, the reference library, the server, `oss-cli`,
the tests and published test vectors together show that a block can name how it was packed, that a client and
server agree on it, and that an old client never sees anything it can't decode. SignalAssassin in the browser must
be able to decode every method (the user decided this): the arithmetic coder compiles to WASM with the reference
library, and zstd and xz use browser decoders checked against the test vectors.

Later, people will want lossy schemes (noise shaping, sending only the noise level of noise-only bins, better
quantisers). The layering must leave a clean place for those, and a client must never receive a lossy scheme it
didn't ask for.

## Goals

* Three layers in every Iq block, each named in the block header: representation, integer coder, wrapper.
* Negotiation through Hello, Info, Set and State, backward compatible with every existing v1 and v2 client.
* Each client chooses its own coder and wrapper; clients with different choices stream at the same time.
* A bit-exact, integer-only spec of the arithmetic coder that a JavaScript or Rust author can implement from the
  text alone.
* Test vectors in the repo (coded messages and the exact integers and samples they decode to) for every combination.
* zstd and xz from the system's shared libraries for the server and `oss-cli`. The browser uses its own decoders, checked
  against the test vectors.

## Non-goals

* Implementing any lossy scheme now. Only the place for them, and the rules for when they may be sent.
* State carried from one block to the next (shared dictionaries, adaptive models that persist). Each block decodes
  on its own, because the server drops blocks for slow clients and clients join mid-stream.
* Changing the SpyServer protocol, or the default packing. Rice without a wrapper stays the default.
* Changes inside SignalAssassin itself. That is the user's other project; this work gives it the spec, the C++
  reference that compiles to WASM, and the test vectors.

## Anti-goals (a failure even if it works)

* An existing client (SDR# through SpyServer, today's SignalAssassin, `oss-cli` 0.2.x) behaves differently.
* A block that can't be decoded without an earlier block.
* The Pi 3 can't keep up: coding every variant in use must stay well under the block's own duration.
* A decoder that can be made to read past its input or allocate without bound (decompression bombs).

## Approaches considered

1. **Three layers named in the header (chosen).** Byte 40 stays the representation (how the integers become
   samples), byte 45 names the integer coder, byte 46 the wrapper. Each layer grows on its own: a new lossy
   representation doesn't touch the coders, a new wrapper doesn't touch either. Costs two header bytes that were
   reserved anyway.
2. **One codec number per combination.** Simple to decode, but the numbers multiply (representations × coders ×
   wrappers) and a lossy scheme would have to be registered once per coder. Rejected.
3. **Wrap the whole TCP stream (zstd streaming over the connection).** Saves header bytes but carries state across
   blocks, so a dropped block or a late join breaks it, and it doesn't fit the per-block drop logic. Rejected.

For zstd and xz in the build, the user chose linking the system's shared libraries over copying their sources into
the repo. The browser gets its own decoders for those two.

## The design

### Block header

| Byte | Today                     | New meaning                                                        |
|-----:|---------------------------|--------------------------------------------------------------------|
| 40   | Codec: 1 samples, 2 transform | Unchanged, now called the **representation**. Ids 1 and 2 are exact (they give back what the server rounded). Ids from 64 up are reserved for lossy representations. |
| 45   | Reserved (`subCodec`)    | **Integer coder**: 0 Rice (today), 1 arithmetic                    |
| 46   | Reserved                  | **Wrapper**: 0 none, 1 zstd, 2 xz                                  |
| 47   | Reserved                  | Still reserved, 0                                                  |

A block from today's server has 45 and 46 set to 0, so it means exactly what it means now.

Decoding goes outside in: unwrap the payload (byte 46), decode 2 × count integers (byte 45), turn them into samples
(byte 40). A decoder rejects a block with any id it doesn't know.

**Wrapped payload.** For wrapper 1 or 2 the payload after the 48-byte header is: u32 little-endian, the length of
the coder output, then one complete zstd frame or one complete .xz stream holding it. A decoder rejects the block
if that length exceeds the largest possible coder output for the block's count, or if the decompressed size
differs from it. That bounds memory whatever the input is. The largest coder output is one bound for
both coders: 2 × count × 7 + count / 128 + 64 bytes.

### Negotiation

* **Info** (server to client) gains `iq_coders=rice,arith` and `iq_wraps=none,zstd,xz`: what this server can
  send. A server built without zstd or xz leaves them out.
* **Hello** (client to server) gains the same two keys: what this client can decode. A v1 client that opens with
  Set can send them in its first Set instead.
* **Set** gains `iq_coder` and `iq_wrap`. Any client may set these for itself, including a listen-only browser
  client, because they change only its own packing, not the radio. A value the server can't send, or that the
  client didn't list, gets a warning Notice and leaves the setting as it was.
* **State** gains `iq_coder` and `iq_wrap`: what this client's blocks use from now on. A client trusts State, not
  its own request. A State without them means rice and none, which is how a client recognises an older server.
* Listing a coder or wrapper is what lets the server use it. A v1 client (which has no caps) and a browser client
  (which gets Info before it speaks) qualify the same way, by listing them in their first Hello or Set. The server
  never sends a nonzero byte 45 or 46 for a method the client didn't list. The server announces `CapCodecV2` in its
  caps as information only. *(Builder's call, from the review.)*
* **Any block may use any method the client listed.** State says what the client chose, but a single block may
  fall back: the arithmetic coder to Rice, a wrapper to none when it would make the block bigger. A client must
  accept every method it listed, on any block. *(Builder's call.)*
* **Lossy representations** will be named in a future `iq_lossy` list in Hello. The server never sends a lossy
  representation to a client that didn't list it. Nothing in this round sends one.

The protocol version stays 2. Every addition is a new key or a reserved byte, and both sides already ignore keys they
don't know.

### The arithmetic coder (coder 1)

Integer-only and bit-exact, so any language gets identical output. Each block is coded on its own: every
probability starts at its initial value at the start of the block.

* **Range coder:** the binary range coder of LZMA, written out in full in the spec: a 32-bit range, 11-bit
  probabilities starting at 1024, adaptation shift 5, and a 64-bit low with carry propagation. Also direct
  (equal-probability) bits. The spec includes pseudocode for both the encoder and the decoder.
* **Each integer v** becomes: a zero flag; if nonzero, a sign bit; then |v| − 1 as an Exp-Golomb code. The prefix
  bits (how many bits the value has) and the first mantissa bit are coded with adaptive probabilities; the rest of
  the mantissa is direct bits.
* **Context:** each adaptive bit picks its probability by the magnitude class of nearby integers that are already
  decoded. In a transform block those are the same component of the previous bin and of the same bin in the
  previous piece. In a samples block they are the previous two values of the same component. The class is
  min(15, bit length of their sum). Re and Im use separate tables. The exact neighbour rules (edges, the first
  piece) are spelled out in the spec.
* **Largest output:** the coder never produces more than 2 × count × 7 + count / 128 + 64 bytes, which also covers
  Rice's worst case (56 bits a value plus 5 bits a chunk),
  so a block at the largest count (262144) still fits the 4 MiB message limit. The encoder falls back to Rice for a
  block that would exceed it, which can't happen for real data but bounds the decoder. *(Builder's call.)*

Target: on the 40 m capture taken today (650 kS/s, floor:6, coding=auto, 7.295 MHz), at most 3.10 bits per value
against Rice's 3.22. That is the whole capture's target (arith measured 3.0970 there). An excerpt of 32 blocks of it
is committed as `tests/vectors/capture-40m.oss` (complete Rice Iq messages, about 200 KB); on that excerpt (arith
3.1034, Rice 3.2354) the test asks for at most 3.11 and at least 4% below Rice. *(Builder's call.)* The builder may
change the details of the context to do better before the spec is frozen. Once test vectors are published, the coder
can't change without a new coder id.

### Server

* The coding thread still rounds each block once, and still picks the representation once (`coding=auto` decides
  samples or transform), shared by every client.
* It then produces each (coder, wrapper) pair that at least one streaming client uses, and only those. Rice
  without a wrapper is produced as now. Encoded gains one shared buffer for each pair. The queue, drop logic and
  WebSocket path are unchanged; each client queues its own pair's buffer.
* zstd runs at level 3 and xz at preset 1 by default, tuned on the Pi 3 so that coding all six pairs at 768 kS/s
  stays under half of each block's duration. This is measured with a standalone benchmark program run on the Pi
beside the live service; it doesn't restart or reconfigure the service. *(Pending the user's yes.)* The levels are server settings, not part of the spec.
* *Amendment:* the server does not offer xz unless its operator asks for it (`--iq-wraps none,zstd,xz`); by default it
  offers none and zstd. xz takes several milliseconds per block on a desktop and can exceed the block's own
  duration. It is still built, decoded,
  tested and listed in the spec.
* The status page's Format column shows a client's packing (e.g. `floor:6 (auto) · arith + zstd`). /api/state
  reports each client's `packing`. Bits per sample per client in /api/state is not built in this change.

### Reference library and build

* The `oss` library (`include/oss`) stays standard C++ only. It gains the arithmetic coder and unwrapping through
  a small interface. A new `oss_packing` library implements zstd and xz on that interface and is the only thing
  linking them.
* zstd and xz come from the system's shared libraries (libzstd and liblzma), found by CMake with pkg-config. On
  Linux that is the `libzstd-dev` and `liblzma-dev` packages at build time and `libzstd1` and `liblzma5` at run
  time, which nearly every distribution already has. On macOS they come from Homebrew. Nothing is copied into the
  repo. *(The user chose this over copying sources in.)*
* CMake options `OSS_WITH_ZSTD` and `OSS_WITH_XZ` default to AUTO: on when the library is found, off otherwise. With
  one off, the server doesn't offer that wrapper, which is also how the fallback path gets tested. The release builds
  for Linux x64 and arm64 and macOS link both. The Windows build leaves them out unless the two DLLs are shipped
  with it (left to the builder; leaving them out is acceptable).
* **Browser:** SignalAssassin decodes zstd and xz with browser libraries of its own choosing (for example `fzstd`, and
  an `xz-embedded` build). This repo's part is the spec and the test vectors that prove such a decoder right. The
  arithmetic coder is plain C++ in `oss`, so it compiles to WASM with the rest of the decoder; a test built with
  Emscripten checks that, if Emscripten is installed (otherwise it is skipped). *(Builder's call.)*

### oss-cli

`--coder rice|arith` and `--wrap none|zstd|xz`. The summary line reports the packing State confirmed, bits per
sample, and decode time.

### Tests and test vectors

* `tests/vectors/`: for each of the 12 combinations (2 representations × 2 coders × 3 wrappers), a few blocks as
  complete Iq messages and the exact integers they decode to. The integers must match exactly. The samples must
  match within a tolerance the README gives, because the inverse DFT of a transform block is floating point and
  other languages won't match it bit for bit. *(Builder's call.)* Built from a simulated band
  and from a short real capture. A README explains how another implementation checks itself against them.
* Round trips of every combination, including the edge cases: empty and maximum counts, the largest magnitudes, a
  block that is all zeros.
* Malformed input for every coder and wrapper: truncated, flipped bits, a lying length, an oversized decompressed
  size. Each must be rejected without reading outside the input. Run under the sanitisers.
* Negotiation: an old client gets bytes 45 and 46 as 0; a client asking for arith + zstd gets them; an unlisted or
  unsupported choice gets a Notice and nothing changes; a server built without zstd doesn't offer it; a listen-only
  WebSocket client may change its own packing.
* Two clients with different packings at once decode identical samples.

### Spec

`docs/PROTOCOL.md` gets the three layers with a registry table for each (id, name, exact or lossy), the negotiation
keys, the wrapped-payload rules, the full arithmetic coder, and the rule for adding a new method: a new id in its
table, a new name in the Info and Hello lists, and test vectors.

## Left to the builder

* The arithmetic coder's exact context rules, within the design above, tuned on today's capture.
* zstd and xz levels on the Pi.
* Names of the new C++ types and functions.
* How many blocks each test vector holds, and its file format (documented in the vectors README).
