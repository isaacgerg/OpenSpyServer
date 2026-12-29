# IQ Packing Layers Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** OpenShannon Iq blocks name their representation, integer coder and wrapper, so that Rice, a new arithmetic coder, zstd and xz can be negotiated per client without changing anything for existing clients.

**Architecture:** The reference library `oss` (standard C++ only) splits encoding into "round once" (`quantiseIq`) and "pack many" (`packIq`), gains the arithmetic coder, and calls wrappers through a small `Packing` interface. A new `oss_packing` library implements zstd and xz on it with the system's shared libraries. The server's coding thread rounds each block once and packs only the (coder, wrapper) pairs that streaming clients chose.

**Tech Stack:** C++20, CMake with pkg-config, libzstd and liblzma (system shared libraries), the repo's own `tests/check.h` harness.

**Spec:** `docs/superpowers/specs/2026-12-28-iq-packing-design.md`

## Global Constraints

- `include/oss` and the `oss` library stay standard C++ only. Only `oss_packing` links libzstd or liblzma.
- Header bytes: 40 representation (1 samples, 2 transform; 64 and up reserved for lossy), 45 coder (0 Rice, 1 arithmetic), 46 wrapper (0 none, 1 zstd, 2 xz), 47 reserved 0.
- Wire names: coders `rice`, `arith`; wrappers `none`, `zstd`, `xz`. Keys: Info and Hello `iq_coders`, `iq_wraps`; Set and State `iq_coder`, `iq_wrap`.
- A block made by today's code must be byte-for-byte what it is today. Rice with no wrapper stays the default.
- Rice and none are always acceptable to every client. The server sends any other method only to a client that listed it.
- Each block decodes on its own; nothing carries from one block to the next.
- Largest coder output for count samples: `2 * count * 7 + count / 128 + 64` bytes (`maxCoderBytes`). It must fit `MaxPayload` with the 48-byte header at count 262144.
- Wrapped payload: u32 LE length of the coder output, then one zstd frame or one .xz stream. Reject a length of 0, a length above `maxCoderBytes(count)`, or a decompressed size that differs from it.
- Protocol version stays 2. The server adds `CapCodecV2` to its caps, as information only.
- zstd default level 3, xz default preset 1 (server options `--zstd-level`, `--xz-preset`). The Pi benchmark that tunes them waits for the user's plot list and go-ahead: not part of this plan.
- CMake `OSS_WITH_ZSTD` and `OSS_WITH_XZ` default AUTO (on when pkg-config finds `libzstd` / `liblzma`).
- `docs/PROTOCOL.md` is part of each task that changes the wire: a task isn't done until the spec says what it does.

## Review Focus

1. A client changes `iq_coder` or `iq_wrap` while streaming: every block it receives still decodes, including those already queued in the old packing (test in Task 5).
2. The set of packings in use changes while the coding thread is mid-block, so a client's pair is missing for one block: that block goes out as Rice with no wrapper, never as nothing (test in Task 5).
3. A wrapped payload whose length field is 0, larger than `maxCoderBytes`, or doesn't match what decompression gives: rejected without reading outside the input (test in Task 3).
4. A client asks for a wrapper this server doesn't offer, or one it didn't list itself: a warning Notice, and the packing stays as it was (test in Task 4).
5. `quality=bits:N` forces the samples representation; the arithmetic coder must handle that representation as well as transform blocks (round trip in Task 2, streamed in Task 5).

---

### Task 1: Three layers in the block header; round once, pack many

**Files:**
- Modify: `include/oss/protocol.h` (IqHeader, constants, new functions)
- Modify: `src/protocol.cpp:220-255` (header read/write), `src/protocol.cpp:295-347` (encodeIq, decodeIq)
- Modify: `docs/PROTOCOL.md` ("Iq (server to client)")
- Test: `tests/test_protocol.cpp`

**Interfaces:**
- Produces, in `namespace oss`:
  - `constexpr uint8_t CoderRice = 0, CoderArith = 1; constexpr uint8_t WrapNone = 0, WrapZstd = 1, WrapXz = 2;`
  - `IqHeader`: rename `subCodec` to `coder` (byte 45), add `uint8_t wrap = 0` (byte 46).
  - `size_t maxCoderBytes(uint32_t count)` returns `2 * count * 7 + count / 128 + 64`.
  - `struct Wrapper { uint8_t id; const char* name; bool (*compress)(const uint8_t* in, size_t n, std::vector<uint8_t>& out); bool (*decompress)(const uint8_t* in, size_t n, uint8_t* out, size_t outLen); };`
  - `struct Packing { std::vector<Wrapper> wrappers; const Wrapper* find(uint8_t id) const; };`
  - `struct QuantisedBlock { IqHeader header; std::vector<int32_t> ints; };` (header has codec and transformLog2 chosen; coder and wrap 0)
  - `QuantisedBlock quantiseIq(const IqHeader& h, const cfloat* x, Coding coding = Coding::Auto);`
  - `std::vector<uint8_t> packIq(const QuantisedBlock& q, uint8_t coder = CoderRice, uint8_t wrap = WrapNone, const Packing* packing = nullptr);` returns a complete Iq message. A coder it can't apply, or output over `maxCoderBytes`, falls back to Rice; a wrapper it doesn't have, or one that doesn't make the payload smaller, falls back to none.
  - `bool decodeIqInts(const uint8_t* payload, size_t n, IqHeader& h, std::vector<int32_t>& ints, const Packing* packing = nullptr);`
  - `bool decodeIq(const uint8_t* payload, size_t n, IqHeader& h, std::vector<cfloat>& samples, const Packing* packing = nullptr);`
  - `encodeIq(h, x, coding)` stays and equals `packIq(quantiseIq(h, x, coding))`.

- [ ] **Step 1: Record today's output.** Before changing code, add `TEST(todaysBlocksAreUnchanged)` to `tests/test_protocol.cpp`: for a seeded block (mt19937 seed 7, complex Gaussian sigma 0.01, 8192 samples, step 1/1024) under Auto, Samples and Transform, print the message size and an FNV-1a 64 hash of the bytes; run it on the old code and paste the three pairs into the test as expected values.
- [ ] **Step 2: Write the failing tests:**
  - `todaysBlocksAreUnchanged` also checks `encodeIq` equals `packIq(quantiseIq(...))` and Iq header bytes 45, 46, 47 are 0.
  - `TEST(headerCarriesCoderAndWrap)`: write/read an IqHeader with coder 1, wrap 2: both come back, byte 46 is 2.
  - `TEST(unknownCoderOrWrapIsRejected)`: byte 45 set to 7 → decodeIq false; byte 46 set to 9 → false; byte 46 set to 1 with `packing == nullptr` → false.
  - `TEST(decodeIqIntsGivesTheRoundedNumbers)`: `decodeIqInts(packIq(q))` equals `q.ints`.
- [ ] **Step 3: Run** `cmake --build build -j8 --target test_protocol && ./build/test_protocol`. Expected: compile errors for the new names.
- [ ] **Step 4: Implement** the interfaces in `src/protocol.cpp`. `decodeIq` is `decodeIqInts` followed by the existing dequantise and inverse transform. Unwrapping reads the u32 length L, rejects 0 or above `maxCoderBytes(count)`, and `decompress` must fill exactly L bytes.
- [ ] **Step 5: Run** `./build/test_protocol && ./build/test_codec`. Expected: all pass.
- [ ] **Step 6: Spec.** In `docs/PROTOCOL.md`, rename "Codec" to "Representation" in the Iq table. Document bytes 45 and 46 with a registry table per layer (id, name, exact or lossy, since), the decode order (unwrap, decode integers, make samples), the wrapped-payload layout and bounds, and the rule for adding a method (a new id, a new name in the lists, new test vectors).
- [ ] **Step 7: Commit:** `git commit -m "Iq blocks name their representation, integer coder and wrapper"`

### Task 2: The arithmetic coder

**Files:**
- Create: `include/oss/arith.h`, `src/arith.cpp` (add to the `oss` library in `CMakeLists.txt`)
- Modify: `src/protocol.cpp` (coder 1 in packIq and decodeIqInts)
- Modify: `docs/PROTOCOL.md` (new section "Coder 1: arithmetic")
- Test: `tests/test_codec.cpp`

**Interfaces:**
- Consumes: `maxCoderBytes`, `CoderArith` (Task 1).
- Produces: `void arithEncode(const int32_t* v, size_t n, uint32_t pieceLog2, std::vector<uint8_t>& out);` (appends) and `bool arithDecode(const uint8_t* data, size_t bytes, int32_t* out, size_t n, uint32_t pieceLog2);`. `pieceLog2` is the block's transformLog2 for transform blocks and 0 for samples blocks.

The coder (normative; it goes into the spec as written):

```
Integers are coded in order v[0..n). i = index, comp = i % 2 (0 = I or Re, 1 = Q or Im), j = i / 2.
Neighbours, always of the same comp, 0 when absent:
  samples (pieceLog2 = 0): a = sample j-1, b = sample j-2
  transform, N = 2^pieceLog2, p = j / N, k = j % N:
    a = bin k-1 of piece p
    b = bin k of piece p-1 if p > 0, else bin k-2 of piece p
class c = min(15, bit_width(|a| + |b|))            (the sum in 64 bits)
Probabilities: 11-bit, all start at 1024, reset at the start of every block.
  zero[2][16], prefix[2][16][21], mant[2][16][21], indexed [comp][c][...]
One integer v:
  bit (v != 0) with zero[comp][c]
  if v != 0:
    direct bit (v < 0)
    m = |v|; L = bit_width(m) - 1                    (0..29, as |v| <= 2^30 - 1)
    for t in 0..L-1: bit 1 with prefix[comp][c][min(t,20)];  then bit 0 with prefix[comp][c][min(L,20)]
    if L > 0: the bit just below m's top bit with mant[comp][c][min(L,20)]; the other L-1 low bits direct, high first
  A decoder that reads 30 prefix ones rejects the block.
Range coder (LZMA's). Encoder: low:u64 = 0, range:u32 = 0xFFFFFFFF, cache:u8 = 0, cacheSize = 1
  bit(prob, b): bound = (range >> 11) * prob
     b == 0: range = bound;                prob += (2048 - prob) >> 5
     b == 1: low += bound; range -= bound;  prob -= prob >> 5
     while range < 2^24: range <<= 8; shiftLow()
  direct(b): range >>= 1; if b: low += range;  while range < 2^24: range <<= 8; shiftLow()
  shiftLow(): if low < 0xFF000000 or low >= 2^32:
                 carry = low >> 32; out(cache + carry); repeat cacheSize-1 times: out(0xFF + carry)
                 cacheSize = 0; cache = (low >> 24) & 0xFF
              cacheSize += 1; low = (low & 0x00FFFFFF) << 8
  finish: shiftLow() five times.
Decoder: range = 0xFFFFFFFF; code:u32 from the first 5 bytes (the first must be 0, else reject).
  bit(prob): bound = (range >> 11) * prob
     code < bound: range = bound, adapt as for 0, result 0
     else: code -= bound, range -= bound, adapt as for 1, result 1
  direct(): range >>= 1; result = code >= range; if result: code -= range
  after each: while range < 2^24: range <<= 8; code = (code << 8) | next byte
  Needing a byte past the end rejects the block.
```

- [ ] **Step 1: Write the failing tests** in `tests/test_codec.cpp` (reuse `gaussianInts`):
  - `TEST(arithGivesBackNoiseOfEverySize)`: sigmas {0.3, 1, 2, 37, 900, 250000}, with pieceLog2 0 (n 10007) and 11 (n 8192).
  - `TEST(arithGivesBackTheExtremes)`: the vector from `riceGivesBackTheLargestAndSmallestNumbers`; an all-zero vector of 4096; n of 0, 1 and 2.
  - `TEST(arithNeverReadsOutsideItsInput)`: code 8192 values, then decode every truncation length 0..size-1 and 2000 random single-byte corruptions; each returns true or false and never crashes.
  - `TEST(arithBeatsRiceOnNoise)`: 200000 values at sigma 2: arith bytes < 0.99 × Rice bytes, and under 3.25 bits a value.
  - `TEST(arithBlocksDecodeThroughDecodeIq)`: `packIq(q, CoderArith)` for a samples block and a transform block has byte 45 = 1, and `decodeIqInts` gives `q.ints`.
  - `TEST(arithFallsBackToRiceWhenItWouldBeTooBig)`: a block alternating ±(2^30-1): the message decodes, and byte 45 is 0 whenever the arith output would exceed `maxCoderBytes`.
- [ ] **Step 2: Run** `./build/test_codec`. Expected: compile errors for arithEncode and arithDecode.
- [ ] **Step 3: Implement** `src/arith.cpp` exactly as above, and coder 1 in packIq and decodeIqInts.
- [ ] **Step 4: Run** `./build/test_codec && ./build/test_protocol`, then the same in a build configured with `-DOSS_SANITIZE=ON`. Expected: all pass, no sanitizer reports.
- [ ] **Step 5: Spec:** the block above, in words and pseudocode, as "Coder 1: arithmetic" in `docs/PROTOCOL.md`, with the bound and the Rice fallback.
- [ ] **Step 6: Commit:** `git commit -m "Arithmetic coder for Iq blocks (coder 1)"`

### Task 3: zstd and xz wrappers in oss_packing

**Files:**
- Create: `include/oss/packing.h`, `src/packing.cpp`
- Modify: `CMakeLists.txt` (pkg-config, options, the `oss_packing` library, `test_packing`)
- Modify: `README.md` (build requirements: `libzstd-dev` and `liblzma-dev`; Homebrew `zstd xz` on macOS; Windows builds without them)
- Test: `tests/test_packing.cpp`

**Interfaces:**
- Consumes: `Wrapper`, `Packing`, `packIq`, `decodeIqInts` (Task 1).
- Produces: `const Packing& systemPacking();`, the wrappers this build has. zstd uses `ZSTD_compress` at the set level, and `ZSTD_decompress` after checking `ZSTD_getFrameContentSize` equals outLen. xz uses `lzma_easy_buffer_encode` (`LZMA_CHECK_CRC32`) and `lzma_stream_buffer_decode` with a memlimit of 64 MiB. `void setPackingLevels(int zstdLevel, int xzPreset);` is for the server's options. PUBLIC compile definitions `OSS_HAVE_ZSTD` and `OSS_HAVE_XZ` on `oss_packing`.
- CMake: `find_package(PkgConfig)`, `pkg_check_modules(ZSTD IMPORTED_TARGET libzstd)`, `pkg_check_modules(LZMA IMPORTED_TARGET liblzma)`; `OSS_WITH_ZSTD` and `OSS_WITH_XZ` cache strings AUTO (default), ON (fail if missing) or OFF. Print which wrappers the build has.

- [ ] **Step 1: Write the failing tests** in `tests/test_packing.cpp`. Each prints "skipped" and returns when `systemPacking().find(id)` is null for the wrapper it needs.
  - `TEST(everyCoderAndWrapperGivesBackTheSameNumbers)`: codings Samples and Transform × coders {Rice, Arith} × wraps {None, Zstd, Xz}: `decodeIqInts(packIq(q, c, w, &systemPacking()))` equals `q.ints`, and `decodeIq` gives identical samples for all six pairs.
  - `TEST(aWrapperThatDoesNotHelpIsLeftOff)`: a block of uniform random 30-bit integers asked for zstd comes back with byte 46 = 0.
  - `TEST(wrappedLengthsThatLieAreRejected)`: in a zstd block set the u32 length to 0, `maxCoderBytes(count) + 1`, the true length − 1 and + 1: `decodeIqInts` false each time. The same for xz.
  - `TEST(brokenWrappedPayloadsAreRejected)`: every truncation of a wrapped payload and 500 random byte flips: false, or a decode equal to the original, never a crash.
- [ ] **Step 2: Run** `cmake -S . -B build && cmake --build build -j8 --target test_packing`. Expected: no `packing.h`.
- [ ] **Step 3: Implement** `src/packing.cpp` and the CMake changes.
- [ ] **Step 4: Run** `./build/test_packing`, then `cmake -S . -B build-nowrap -DOSS_WITH_ZSTD=OFF -DOSS_WITH_XZ=OFF && cmake --build build-nowrap -j8 --target test_packing && ./build-nowrap/test_packing`. Expected: all pass; the second build prints "skipped" for zstd and xz.
- [ ] **Step 5: Commit:** `git commit -m "zstd and xz wrappers for Iq blocks, from the system libraries"`

### Task 4: Negotiation

**Files:**
- Modify: `include/oss/protocol.h`, `src/protocol.cpp` (names and lists)
- Modify: `src/server.cpp`: `ServerCaps` (line 70), `Options` (129), `Conn` (263), `sendInfo` (725), `sendState` (752), Set handling (2368-2430), CLI parsing and help (2886-2970)
- Modify: `CMakeLists.txt` (openspyserver links `oss_packing`)
- Modify: `docs/PROTOCOL.md` (Info, Hello, Set and State tables; session flow; `CapCodecV2`)
- Test: `tests/test_server.cpp`, `tests/test_websocket.cpp`

**Interfaces:**
- Produces in `oss`: `const char* coderName(uint8_t)`, `std::optional<uint8_t> coderId(std::string_view)`, `const char* wrapName(uint8_t)`, `std::optional<uint8_t> wrapId(std::string_view)`, `std::vector<std::string> parseList(std::string_view)` (comma-separated, trimmed, empty items dropped).
- Server: `Conn` gains `std::vector<std::string> iqCoders, iqWraps;` (what the client listed) and `uint8_t coder = CoderRice, wrap = WrapNone;`. `Options` gains `std::vector<std::string> offerCoders = {"rice", "arith"}, offerWraps;` (default `none` plus each wrapper in `systemPacking()`), with CLI `--iq-coders LIST` and `--iq-wraps LIST` (restrict the offer; an unknown or unavailable name stops the server at start with an error), `--zstd-level N` and `--xz-preset N`.
- Behaviour:
  - Info adds `iq_coders` and `iq_wraps` (what's offered).
  - Hello or any Set may carry `iq_coders` / `iq_wraps`, replacing the client's lists. If the current choice is no longer listed, it goes back to rice / none.
  - Set `iq_coder` / `iq_wrap` is handled for every client, controlling or not, before the control check. It's accepted if the server offers it and the client listed it (`rice` and `none` always). Otherwise the client gets a warning Notice `iq_coder X is not offered by this server or not listed by this client` (the same wording for `iq_wrap`) and nothing changes.
  - A change sends State to that client. State always includes `iq_coder` and `iq_wrap`.
  - `ServerCaps` adds `CapCodecV2`.

- [ ] **Step 1: Write the failing tests** in `tests/test_server.cpp`, using a sim server started the way the existing tests start it:
  - `TEST(infoListsThePackingsOnOffer)`: Info has `iq_coders=rice,arith` and an `iq_wraps` starting with `none`; with `--iq-wraps none,xz` it is exactly `none,xz`.
  - `TEST(aClientThatAsksForNothingGetsTodaysBlocks)`: a v1 client (Set `name=old`, `streaming=1`): State has `iq_coder=rice` and `iq_wrap=none`, and 20 blocks all have bytes 45 and 46 = 0.
  - `TEST(aClientGetsThePackingItChose)`: Hello with `iq_coders=rice,arith` and `iq_wraps=none,zstd`, then Set `iq_coder=arith`, `iq_wrap=zstd`, `streaming=1`: State says arith and zstd; later blocks have byte 45 in {0,1} and byte 46 in {0,1}, at least one with byte 45 = 1, and all decode with `systemPacking()`.
  - `TEST(aPackingNotListedOrNotOfferedIsRefused)`: a client listing only `rice` asks for `iq_coder=arith` → warning Notice, State unchanged. A server with `--iq-wraps none` and a client listing and asking `iq_wrap=zstd` → warning Notice, unchanged.
  - In `tests/test_websocket.cpp`, `TEST(aListenOnlyBrowserClientChoosesItsOwnPacking)`: a WebSocket client with `control=0` sends Set `iq_coders=rice,arith` and `iq_coder=arith`: no warning about changing the radio, and State says `iq_coder=arith`.
- [ ] **Step 2: Run** `./build/test_server infoLists && ./build/test_websocket ListenOnly`. Expected: FAIL (the keys are missing).
- [ ] **Step 3: Implement** the behaviour above. `distribute` is unchanged in this task, so mark the "at least one with byte 45 = 1" check in `aClientGetsThePackingItChose` with `// needs Task 5` and leave it out for now.
- [ ] **Step 4: Run** `./build/test_server && ./build/test_websocket && ./build/test_protocol`. Expected: all pass.
- [ ] **Step 5: Spec:** the tables and session flow in `docs/PROTOCOL.md`, including "rice and none are always acceptable", "any block may use any method the client listed", and the future `iq_lossy` list ("a lossy representation is never sent to a client that didn't list it").
- [ ] **Step 6: Commit:** `git commit -m "Clients and the server agree on how Iq blocks are packed"`

### Task 5: The server packs each block for the clients that asked

**Files:**
- Modify: `src/server.cpp`: `Encoded` (166), `Pipeline` (175-260), `distribute` (2626-2665), the /api/state snapshot, the per-client format string (1724)
- Modify: `src/webui.h` (client snapshot gains `std::string packing`), `src/webui.cpp` (JSON field `packing`; the Format column shows it unless it's `rice`)
- Test: `tests/test_server.cpp`

**Interfaces:**
- Consumes: `quantiseIq` and `packIq` (Task 1), `CoderArith` (Task 2), `systemPacking` (Task 3), `Conn::coder` and `Conn::wrap` (Task 4).
- Produces: `Encoded::packed`, a `std::map<uint16_t, Bytes>` keyed `coder << 8 | wrap` that never holds the rice/none pair (that stays in `Encoded::bytes`, so the bitrate and bits-per-sample figures keep their meaning). `Pipeline::setPackings(std::vector<uint16_t>)`, called whenever a streaming OSS client's pair changes or a client starts or stops streaming.
- `distribute` queues `packed[key]` for a client whose pair is in the map, and `e.bytes` otherwise. /api/state gives each client `"packing":"arith+zstd"` (`rice` for Rice with no wrapper); the Format column appends `· arith + zstd`.

- [ ] **Step 1: Write the failing tests** in `tests/test_server.cpp`:
  - Remove the `// needs Task 5` marker in `aClientGetsThePackingItChose`.
  - `TEST(twoClientsWithDifferentPackingsGetTheSameSamples)`: client A on rice/none and client B on arith/xz, both streaming; matched by sample index, 20 common blocks decode to identical samples.
  - `TEST(changingPackingWhileStreamingLosesNoBlock)`: a client switches rice → arith+zstd → rice+xz → rice every 300 ms over 2 s of streaming; every Iq block decodes, and every gap in the sample index is explained by a Dropped message.
  - `TEST(arithWorksForFixedBitSamples)`: `quality=bits:16` with `iq_coder=arith`: blocks have byte 40 = 1 and byte 45 = 1, and decode.
  - `TEST(statusShowsEachClientsPacking)`: the client's entry in /api/state has `"packing":"arith+zstd"`.
- [ ] **Step 2: Run** `./build/test_server`. Expected: the new tests FAIL.
- [ ] **Step 3: Implement.** In `Pipeline::run`: `quantiseIq` once, `e.bytes = packIq(q)`, then `packIq(q, key >> 8, key & 255, &systemPacking())` for each key in a copy of the packings taken under `mu_`. `encodeMs` covers all of it.
- [ ] **Step 4: Run** the whole suite, `ctest --test-dir build -j4 --output-on-failure`. Expected: all pass. (`test_security` `repliesThatAreNeverReadDoNotFillTheMemory` is known to fail sometimes when tests run in parallel; if it does, rerun it alone.)
- [ ] **Step 5: Commit:** `git commit -m "The server packs each block the way each client asked"`

### Task 6: oss-cli chooses a packing

**Files:**
- Modify: `tools/oss-cli.cpp` (usage, options, Hello, decoding with systemPacking, the summary), `CMakeLists.txt` (oss-cli links `oss_packing`)
- Test: `tests/test_server.cpp`

**Interfaces:**
- Consumes: `systemPacking`, `coderName`, `wrapName`.
- Behaviour: `--coder rice|arith` and `--wrap none|zstd|xz`. oss-cli always lists every coder and the wrappers its build has, then Sets the chosen pair. The summary line gains `packing=<coder>+<wrap>` as State confirmed it, and `decode_ms=` (mean per block). `bits_per_sample` is already there.

- [ ] **Step 1: Write the failing test** `TEST(ossCliReportsThePackingTheServerConfirmed)`: run oss-cli against the sim server with `--coder arith --wrap zstd --seconds 2 --quiet`; the summary contains `packing=arith+zstd` and `blocks=` above 0. Add `OSS_CLI_PATH="$<TARGET_FILE:oss-cli>"` to test_server's compile definitions and a dependency on oss-cli.
- [ ] **Step 2: Run** `./build/test_server ossCli`. Expected: FAIL (unknown option).
- [ ] **Step 3: Implement** the options and the summary fields.
- [ ] **Step 4: Run** `./build/test_server ossCli`. Expected: PASS.
- [ ] **Step 5: Commit:** `git commit -m "oss-cli: --coder and --wrap"`

### Task 7: Test vectors, the 40 m excerpt and the arithmetic coder's target

**Files:**
- Create: `tools/oss-vectors.cpp` (built, not installed), `tests/test_vectors.cpp`, `tests/vectors/README.md`, the generated `tests/vectors/*`, `tests/vectors/capture-40m.oss`
- Create: `tests/wasm/run.sh` (an optional Emscripten check)
- Modify: `CMakeLists.txt`, `docs/PROTOCOL.md` (point to the vectors)

**Interfaces:**
- Consumes: everything above.
- Vector files, for representation `samples|transform` × coder `rice|arith` × wrap `none|zstd|xz` (12 files):
  - `<rep>-<coder>-<wrap>.oss`: 3 complete Iq messages (8-byte message header plus payload) of 4096 samples each, from a deterministic synthetic band. mt19937 seed 2026; complex Gaussian noise of sigma 2 steps, plus carriers 31 dB above, 12 dB above and 7 dB below the noise; the third block is all zeros.
  - `<rep>.ints` (int32 LE, every block's integers in order) and `<rep>.cf32` (float32 I/Q): what every coder and wrapper of that representation must give.
  - README: the layout; the rule "integers exactly, samples within step × 1e-4 per component"; how to regenerate (`oss-vectors tests/vectors`).
- `capture-40m.oss`: 32 consecutive Rice Iq messages rebuilt from the 8-second capture of 2026-12-28 (650 kS/s, floor:6, coding=auto, 7.295 MHz, blocks of 8192). The capture is `/tmp/claude-1000/s/643617910568/scratchpad/iqlab/cap1.bin`: records of eight u32 (count, codec, log2, step bits, floor bits, payload bytes, flags, epoch), then 2·count int32, then the payload. Rebuild each message with `writeIqHeader` (sampleIndex = 8192 × block number, timeNs = 0) followed by the stored payload. If the file is gone, capture again from the Pi with oss-cli while another client streams, and put the new settings in the README.

- [ ] **Step 1: Write the failing tests** in `tests/test_vectors.cpp`, finding the files through a compile definition `OSS_VECTORS_DIR`:
  - `TEST(everyVectorDecodesToItsNumbers)`: for all 12 files, `decodeIqInts` equals the `.ints` slice and `decodeIq` is within step × 1e-4 of `.cf32`. A wrapper this build lacks is skipped with a message.
  - `TEST(ourCodersStillMakeTheSameBytes)`: re-encoding the integers with Rice and with arith (no wrapper) gives exactly the committed bytes. zstd and xz are not compared byte for byte, because library versions differ.
  - `TEST(arithMeetsItsTargetOnThe40mCapture)`: over `capture-40m.oss`, Rice spends 3.22 ± 0.03 bits a value and arith at most 3.10.
    The 3.10 target is for the whole capture (arith: 3.0970); on the 32-block excerpt (arith 3.1034, Rice 3.2354) the test asks for at most 3.11 and at least 4% below Rice.
- [ ] **Step 2: Run** `./build/test_vectors`. Expected: FAIL (no vectors yet).
- [ ] **Step 3: Implement** `oss-vectors`, generate with `./build/oss-vectors tests/vectors`, and build `capture-40m.oss` from the capture. If arith misses 3.10, tune only the context rule of Task 2 (neighbours and class) and update the spec and Task 2's tests to match, before any vectors are committed.
- [ ] **Step 4: Run** `./build/test_vectors`. Expected: PASS. Then `tests/wasm/run.sh`: if `emcmake` is on PATH it builds `oss` and `test_vectors` with Emscripten (wrappers off) and runs it under node, expecting PASS with zstd and xz skipped; otherwise it prints "emcmake not found: skipped" and exits 0.
- [ ] **Step 5: Commit:** `git commit -m "Test vectors for every packing, and a 40 m capture excerpt"`
