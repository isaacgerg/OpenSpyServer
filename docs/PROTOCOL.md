# OpenShannon protocol (versions 1 and 2)

An OpenSpyServer server and its clients exchange all messages over a single TCP connection using the OpenShannon
protocol. The default port is 5555 (shared with the clean-room SpyServer interface via client-speaks-first prefix
detection). All integers and floats are little-endian.

`include/oss/protocol.h` and `include/oss/codec.h` are the reference implementation. They only need the C++ standard
library, so they can be dropped into a client as they are.

## Message format

Every message in either direction is an 8-byte header followed by a payload.

| Offset | Size | Field                                                                 |
|-------:|-----:|-----------------------------------------------------------------------|
| 0      | 1    | `'O'` (0x4F)                                                          |
| 1      | 1    | `'S'` (0x53)                                                          |
| 2      | 1    | Message type                                                          |
| 3      | 1    | Flags (`0` in v1; bit 0 = `MsgFlagHasTlv` when `CapTlv` is negotiated) |
| 4      | 4    | Payload length in bytes (max 4 MiB = 4194304)                         |

If a header does not start with `OS`, or its length is over the maximum, the other end is not speaking this protocol
and the connection must be closed.

| Type | Name    | Sent by | Payload                                             |
|-----:|---------|---------|-----------------------------------------------------|
| 1    | Info    | server  | Text. Describes the server and the radio            |
| 2    | State   | server  | Text. The radio settings for one epoch              |
| 3    | Iq      | server  | Binary. A block of samples                          |
| 4    | Status  | server  | Text. Stream and machine health, once a second      |
| 5    | Notice  | server  | Text. A message meant to be shown to the user       |
| 6    | Dropped | server  | Binary. Which samples were skipped for this client  |
| 7    | Pong    | server  | Binary. Echoes a client Ping payload (`CapPing`)    |
| 16   | Set     | client  | Text. Settings to change (also valid opening frame for v1 clients) |
| 17   | Hello   | client  | Text. Opening handshake with `proto_min`, `proto_max`, and `caps` (v2+) |
| 18   | Ping    | client  | Binary. Optional 8-byte timestamp probe (`CapPing`) |

A receiver must ignore message types it does not recognize and keys it does not recognize in text messages, because
that is how the protocol grows.

Text payloads are UTF-8, one `key=value` per line, each line ending in `\n`. Keys are lower-case letters, digits and
underscores. The value is everything after the first `=` up to the end of the line.

## Session flow

1. The client connects and speaks first: v2 clients send **Hello** (with `name`, `proto_min`, `proto_max`, and hex
   `caps` bitmask); v1 clients send **Set** (for example `name=client`).
2. The server resolves the negotiated version (`proto=1` if `proto_max` is omitted, otherwise `min(client_max,
   server_max)` and `active_caps = client_caps & server_caps`) and replies with **Info** and then **State**. If the
   client and server version ranges do not overlap, the server sends an error **Notice** and closes the connection.
3. The client sends **Set** whenever it wants to change something. `streaming=1` starts the samples. A client that
   wants its blocks packed otherwise than with the Rice code alone lists what it can decode and chooses, see
   [Choosing a packing](#choosing-a-packing).
4. While streaming, the client receives **Iq** blocks, a **State** before the first block of each new epoch,
   a **Status** every second, and **Dropped** or **Notice** when there is something to report.

### Capability bits (`caps`)

| Bit | Mask   | Name          | Meaning                                             |
|----:|--------|---------------|-----------------------------------------------------|
| 0   | `0x01` | `CapTlv`      | Header byte 3 `flags` and TLV extension prefix      |
| 1   | `0x02` | `CapFft`      | Server-side spectrum stream (reserved)              |
| 2   | `0x04` | `CapMultiDdc` | Per-client virtual channel ID in `IqHeader` bytes 43..44 |
| 3   | `0x08` | `CapPing`     | `Ping` (18) / `Pong` (7) keepalive and RTT probe    |
| 4   | `0x10` | `CapCodecV2`  | Iq blocks can be packed in more than one way. Information only: what allows a method is listing it in `iq_coders` or `iq_wraps` |

The first client to connect controls the radio (its State has `control=1`). Other clients receive the same blocks
but cannot change the radio; if they try, they get a warning Notice. When the controlling client disconnects,
control passes to the client that has been connected longest, and that client gets a new State saying so.

The server only opens the radio while at least one client is streaming.

## Set (client to server)

| Key         | Value                                                                |
|-------------|----------------------------------------------------------------------|
| `name`      | A name for this client, used in the server's log (up to 64 chars)    |
| `streaming` | `1` to start receiving samples, `0` to stop                          |
| `centre_hz` | Center frequency in Hz, between `min_hz` and `max_hz` from Info      |
| `rate`      | Sample rate in samples per second. Must be one of `rates` from Info  |
| `att_db`    | Attenuator setting in dB. Must be one of `att_db` from Info          |
| `agc`       | `1` or `0`: the radio's own AGC                                      |
| `lna`       | `1` or `0`: the radio's preamp                                       |
| `quality`   | `floor:N` or `bits:N`, see below                                     |
| `coding`    | `auto` (default), `samples` or `transform`, see below                |
| `iq_coders` | The integer coders this client can decode, comma-separated (also in Hello) |
| `iq_wraps`  | The wrappers this client can decode, comma-separated (also in Hello) |
| `iq_lossy`  | The lossy representations this client can decode, comma-separated (also in Hello) |
| `iq_coder`  | The integer coder for this client's blocks: `rice` (default), `arith`, or `arith2` |
| `iq_wrap`   | The wrapper for this client's blocks: `none` (default), `zstd` or `xz` |
| `iq_rep`    | Lossy representation for this client's blocks: `none` (default) or `pns` |
| `iq_pns_db` | PNS active-bin threshold above noise floor in dB (1 to 20, default 5) |
| `iq_quality`| Per-client quality override (`floor:-9..40`, `bits:4..24`, or `default`) |

The keys that start with `iq_` change only what the sender is sent, so every client may set them, whether or not it
controls the radio.

A message can carry any number of keys and they are applied together. If one value is invalid the server sends a
warning Notice for it and still applies the rest.

### Choosing a packing

The server says in Info what it can send (`iq_coders`, `iq_wraps`). The client says what it can decode, with the same
two keys in its **Hello**, or in any **Set** (a version 1 client, which opens with Set, and a browser client, which has
Info before it has said anything, do it this way). Then it chooses with `iq_coder` and `iq_wrap`, in that same message
or a later one. Spaces around the names are ignored, as are names the server does not know.

* Each list a message carries replaces the client's earlier one. A choice that is no longer listed goes back to
  `rice` or `none`.
* `rice` and `none` are always acceptable, listed or not.
* A server may have a default coder (`--iq-default-coder`). A client that lists it and has never sent `iq_coder` gets
  it without asking, and the server sends a State to say so; a client that has not listed it gets `rice`.
* Any other choice is accepted if the server offers it and the client has listed it (in this message or before).
  Otherwise the server sends a warning Notice, `iq_coder X is not offered by this server or not listed by this client`
  (or the same with `iq_wrap`), and leaves the setting as it was.
* When the choice changes, the server sends the client a State. State says what was chosen; a client goes by it, not by
  what it asked for. A State without `iq_coder` and `iq_wrap` comes from an older server and means `rice` and `none`.
* Blocks already queued before a Set or Hello that changes the lists may still use the earlier choice.
* **Any block may use any method the client listed**, or `rice` and `none`: the server falls back when a method does
  not suit a block. A client decodes each block by bytes 45 and 46 of its header. The server never sends a coder or
  wrapper the client did not list, other than `rice` and `none`.
* **Lossy representations**, when there are any, will be listed by the client in an `iq_lossy` key. A lossy
  representation is never sent to a client that didn't list it.

The protocol version stays 2: these are new keys and formerly reserved bytes, and both sides ignore keys they do not
know.

### Quality

Before samples are coded they are rounded to a step size. Rounding adds noise with a power of step²/12 to each of I
and Q.

* `floor:N`, with N from −9 to 40 (default `floor:6`). The step is set N dB below the standard deviation of the
  band's noise in I (or Q). The server measures the noise floor continuously and the step follows it, so a quiet
  band and a noisy band cost about the same number of bits. `floor:0` raises the noise floor by 0.35 dB, `floor:6`
  by 0.09 dB and `floor:12` by 0.02 dB.
* `bits:N`, with N from 4 to 24. The step is fixed at 2^(1−N) of full scale, regardless of the band. `bits:16` is
  the step of ordinary 16-bit samples (1/32768) and `bits:12` that of 12-bit samples. These always use representation 1.

## Info (server to client)

| Key                             | Value                                                         |
|---------------------------------|---------------------------------------------------------------|
| `protocol`                      | `1`                                                           |
| `server`                        | Server name and version                                       |
| `device`                        | Radio model                                                   |
| `serial`, `firmware`, `library` | The radio's serial number and firmware, and the driver library version |
| `rates`                         | Supported sample rates, comma-separated                       |
| `min_hz`, `max_hz`              | Tuning range for the center frequency                         |
| `att_db`                        | Supported attenuator settings in dB, comma-separated          |
| `agc`, `lna`                    | `1` if the radio has that feature                             |
| `kind`                          | `airspyhf`, `rtlsdr`, `rsp`, `pluto` or `sim`                 |
| `bits`                          | Bits per sample of the radio                                  |
| `buffer_seconds`                | How many seconds of stream the server will hold for a slow client |
| `station`, `antenna`, `latitude`, `longitude` | Optional. Whatever the server was started with  |
| `iq_coders`, `iq_wraps`         | The integer coders and wrappers a client may choose, comma-separated. `rice` and `none` are always among them. OpenSpyServer offers `xz` only when its operator asks for it (`--iq-wraps none,zstd,xz`): it is off by default because it takes several milliseconds per block on a desktop and can exceed the block's own duration |

## State (server to client)

| Key             | Value                                                                  |
|-----------------|------------------------------------------------------------------------|
| `epoch`         | Epoch number. Iq blocks received with these settings carry the same number |
| `stream`        | Changes whenever the sample index restarts from 0 (a rate change)      |
| `centre_hz`, `rate`, `att_db`, `agc`, `lna`, `quality`, `coding` | The current settings  |
| `control`       | `1` if this client controls the radio                                  |
| `iq_coder`, `iq_wrap` | The integer coder and wrapper chosen for this client, see [Choosing a packing](#choosing-a-packing) |
| `block_samples` | Number of samples per block at this rate                               |

Every change to the radio's settings starts a new epoch. A streaming client always receives the State for an epoch
before the first block of that epoch, so the center frequency and rate of any block are known exactly from the State
with the block's epoch number. Blocks from the previous epoch that were already in flight arrive first and still
belong to the old settings.

After a retune the server discards the samples the radio produces while it settles (100 ms by default, set with
`--settle-ms`). Those samples still count in the sample index, and the first block after them has the gap flag set.
The block times of a new epoch are judged from that epoch's own arrivals. A retune can cost the radio samples that it
does not count (an Airspy HF+ changing band loses a few milliseconds), so the time minus index / rate can step up
between two epochs; the size of the step is how much was lost.
A rate change restarts the sample index from 0.

## Iq (server to client)

A 48-byte header followed by the coded samples. A block says how it was packed in three layers, each with its own
byte in the header:

* the **representation** (byte 40): how 2 × count integers become samples;
* the **integer coder** (byte 45): how those integers become bytes;
* the **wrapper** (byte 46): a general-purpose compressor around the coder's output, if any.

| Offset | Size | Type | Field                                                                           |
|-------:|-----:|------|---------------------------------------------------------------------------------|
| 0      | 8    | u64  | Index of the first sample in the block, counted from the start of the stream at this rate. Lost and skipped samples are included in the count |
| 8      | 8    | i64  | Time the first sample was received, in nanoseconds since 1970-01-01 UTC, from the server's clock |
| 16     | 4    | u32  | Epoch                                                                           |
| 20     | 4    | u32  | Number of samples in the block (max 262144)                                     |
| 24     | 4    | f32  | Step. A decoded sample is (I + jQ) × step, where full scale is 1.0              |
| 28     | 4    | f32  | Noise floor of the band: power of one complex sample of noise, in dB relative to full scale |
| 32     | 4    | u32  | Number of samples in the block at or above full scale (the radio was overloaded) |
| 36     | 4    | u32  | Number of samples the radio lost immediately before this block                  |
| 40     | 1    | u8   | Representation: 1 = samples, 2 = transform                                      |
| 41     | 1    | u8   | Flags. Bit 0: there is a gap before this block. Bit 1: the radio lost samples just before it |
| 42     | 1    | u8   | Representation 2 only: log2 of the transform size                               |
| 43     | 2    | u16  | Channel id, 0 (reserved for more than one channel per client)                   |
| 45     | 1    | u8   | Integer coder: 0 = Rice, 1 = arithmetic                                         |
| 46     | 1    | u8   | Wrapper: 0 = none, 1 = zstd, 2 = xz                                             |
| 47     | 1    |      | Reserved, 0                                                                     |

The block size is the smallest power of two that covers at least 10 ms of samples.

### The three layers

**Representation** (byte 40). "Exact" means it gives back the values the server rounded to the step.

| Id | Name      | Exact or lossy | Since protocol |
|---:|-----------|----------------|----------------|
| 1  | samples   | exact          | 1              |
| 2  | transform | exact          | 1              |
| 64 | pns       | lossy          | 2              |

Ids from 64 up are reserved for lossy representations.

**Integer coder** (byte 45).

| Id | Name   | Exact or lossy | Since protocol                |
|---:|--------|----------------|-------------------------------|
| 0  | rice   | exact          | 1                             |
| 1  | arith  | exact          | 2                             |
| 2  | arith2 | exact          | 2                             |

**Wrapper** (byte 46).

| Id | Name | Format                                                                                                                     | Exact or lossy | Since protocol                |
|---:|------|----------------------------------------------------------------------------------------------------------------------------|----------------|-------------------------------|
| 0  | none | the coder's output as it is                                                                                                | exact          | 1                             |
| 1  | zstd | one complete zstd frame (RFC 8878) with its content size and content checksum; a decoder rejects a frame that lacks either | exact          | 2                             |
| 2  | xz   | one complete .xz stream; servers write a CRC32 check; decoders verify whatever check the stream names                      | exact          | 2                             |

A block with 0 in bytes 45 and 46 is what every server before these bytes had a meaning sends.

A decoder works from the outside in: it unwraps the payload (byte 46), decodes 2 × count integers (byte 45) and
makes samples from them (byte 40). It must reject a block with any id it does not know or cannot decode.

**Wrapped payload.** With wrapper 0 the payload is the integer coder's output. With wrapper 1 or 2 it is:

| Offset | Size | Field                                                                              |
|-------:|-----:|------------------------------------------------------------------------------------|
| 0      | 4    | u32, little-endian: L, the length of the integer coder's output                    |
| 4      | rest | One complete zstd frame (wrapper 1) or one complete .xz stream (wrapper 2) of those L bytes |

A decoder must reject the block if L is 0, if L is more than 2 × count × 7 + count / 128 + 64 (integer division),
or if decompressing does not give exactly L bytes. Nothing follows the frame or the stream. The bound holds for every
integer coder, and it limits the memory a block can make a decoder use. Each block is wrapped on its own.

**Adding a method** takes a new id in its layer's table, a new name in the lists with which client and server say
what they can do, and new test vectors. The meaning of an id never changes once it has been sent.

**Test vectors** for every representation, coder and wrapper, with the integers and samples they decode to, are in
[tests/vectors](../tests/vectors/README.md).

### Representation 1: samples

The payload holds, for each sample in order, the two integers `round(I / step)` and `round(Q / step)`. This gives
2 × count integers, which the integer coder packs. A decoder multiplies each integer by the step.

### Representation 2: transform

The block is split into consecutive pieces of N = 2^(byte 42) samples. N is between 256 and 65536, and the sample
count is always a whole number of pieces. Each piece is transformed with a scaled DFT:

    X[k] = (1/√N) · Σ x[n] · e^(−2πj·k·n/N),   k = 0 .. N−1

Then `round(Re X[k] / step)` and `round(Im X[k] / step)` are coded for k = 0 to N−1, one piece after another, as a
single run of 2 × count integers for the integer coder. A decoder multiplies each integer by the step and applies
the inverse transform:

    x[n] = (1/√N) · Σ X[k] · e^(+2πj·k·n/N)

Because of the 1/√N scaling, rounding in the frequency domain adds exactly the same noise power as rounding the
samples would, spread evenly over the piece. The benefit is that a strong carrier or narrowband signal puts its large
values into a few bins instead of into every sample. With `coding=auto` the server picks whichever representation gives the
smaller block. On HF that is nearly always the transform; a band dominated by sharp impulses comes out smaller as
samples.

### Integer coder 0: Rice code

The integers are coded in chunks of 256 (the last chunk can be shorter). Bits are written most-significant first,
and the final byte of the payload is padded with zero bits.

For each chunk:

* 5 bits: the Rice parameter k for the chunk, 0 to 30.
* Then each integer v is first mapped to unsigned: u = 2v if v ≥ 0, otherwise u = −2v − 1. It is then written in
  one of two ways:
  * if (u >> k) < 24, that many 1 bits are written, then a 0 bit, then the low k bits of u;
  * otherwise (escape), 24 one-bits are written, followed by u as a 32-bit number.

Integer magnitudes are at most 2^30 − 1. An encoder may choose k in any way. The reference encoder tries values near
the bit length of the chunk's median and keeps the best.

A decoder must check it never reads past the end of the payload, and must reject a block with an impossible sample
count, step (not finite, or not positive), representation, transform size, integer coder or wrapper.

### Coder 1: arithmetic

An adaptive binary arithmetic coder. It uses integer arithmetic only, and an encoder has no choices to make: every
implementation turns the same integers into the same bytes. Each block is coded on its own, and every probability
starts again at its initial value at the start of each block.

The integers are coded in order, v[0] to v[n−1], where n = 2 × count. For the integer at index i, comp = i mod 2
(0 for I or Re, 1 for Q or Im) and j = i / 2 (rounded down) is its sample, or its bin counted through the block.

**Neighbours.** Each integer has two neighbours a and b. They are earlier integers of the same component, so a
decoder already has them. A neighbour that does not exist is 0.

* Representation 1 (samples): a is from sample j−1 and b from sample j−2. Byte 42 is not used.
* Representation 2 (transform), with pieces of N = 2^(byte 42) bins, p = j / N (rounded down) the piece and
  k = j mod N the bin in it:
  * a is bin k−1 of piece p (0 if k = 0);
  * b is bin k of piece p−1 if p > 0; in the first piece, b is bin k−2 of piece 0 (0 if k < 2).

The **class** of an integer is c = min(15, bit length of (|a| + |b|)), where the bit length of 0 is 0, of 1 is 1, of
2 and 3 is 2, and so on. The sum can be as large as 2^31 − 2.

**Probabilities.** A probability is an 11-bit number: the chance, out of 2048, that the next bit coded with it is 0.
There are three sets of them, all starting at 1024:

    zero[2][16]           indexed [comp][c]
    prefix[2][16][21]     indexed [comp][c][position]
    mant[2][16][21]       indexed [comp][c][position]

**One integer v** is coded as a run of bits. "bit(x, P)" codes the bit x with the probability P, which then adapts.
"direct(x)" codes a bit that is as likely 0 as 1.

    bit(v != 0, zero[comp][c])
    if v != 0:
        direct(v < 0)
        m = |v|                                  1 .. 2^30 − 1
        L = bit length of m, minus 1             0 .. 29
        for t = 0 .. L−1:  bit(1, prefix[comp][c][min(t, 20)])
        bit(0, prefix[comp][c][min(L, 20)])
        if L > 0:
            bit(the bit of m just below its top bit, mant[comp][c][min(L, 20)])
            for each of the other L−1 low bits of m, highest first:  direct(that bit)

A decoder that reads 30 one-bits of the prefix must reject the block.

**Range coder.** This is the binary range coder of LZMA. In both pseudocodes below, `>>` and `<<` are shifts that
discard the bits falling off the end, and every variable is unsigned with the width given.

Encoder:

    low: 64 bits = 0;   range: 32 bits = 0xFFFFFFFF;   cache: 8 bits = 0;   cacheSize = 1

    bit(b, P):
        bound = (range >> 11) * P
        if b == 0:  range = bound;                  P = P + ((2048 - P) >> 5)
        else:       low = low + bound;  range = range - bound;  P = P - (P >> 5)
        normalise()

    direct(b):
        range = range >> 1
        if b:  low = low + range
        normalise()

    normalise():
        while range < 2^24:  range = range << 8;  shiftLow()

    shiftLow():
        if low < 0xFF000000 or low >= 2^32:
            carry = low >> 32                                     (0 or 1)
            output the byte (cache + carry) mod 256
            repeat cacheSize − 1 times:  output the byte (0xFF + carry) mod 256
            cacheSize = 0
            cache = (low >> 24) mod 256
        cacheSize = cacheSize + 1
        low = (low mod 2^24) << 8

After the last integer the encoder calls shiftLow() five times. The bytes output are the coder's output. The first
is always 0.

Decoder:

    range: 32 bits = 0xFFFFFFFF
    code: 32 bits = the first 5 bytes as a big-endian number, keeping the low 32 bits
    reject the block if the first byte is not 0

    bit(P):
        bound = (range >> 11) * P
        if code < bound:  range = bound;                                P = P + ((2048 - P) >> 5);  b = 0
        else:             code = code - bound;  range = range - bound;  P = P - (P >> 5);           b = 1
        normalise();  return b

    direct():
        range = range >> 1
        if code >= range:  code = code - range;  b = 1
        else:              b = 0
        normalise();  return b

    normalise():
        while range < 2^24:  range = range << 8;  code = (code << 8) | the next byte

A decoder must reject the block if it needs a byte past the end of the coder's output, including one of the first 5.
A block as an encoder made it is used up exactly; a decoder need not check for bytes left over.

**Bound and fallback.** The output of a coder is never more than 2 × count × 7 + count / 128 + 64 bytes. If an
arithmetic coder's output for a block would be longer, the encoder sends that block with coder 0 (Rice) instead,
and byte 45 says so. Real signals come nowhere near the bound. A client that accepts coder 1 must therefore still
decode coder 0.

## Dropped (server to client)

If a client cannot keep up (slow link or busy client), the server queues up to `buffer_seconds` of stream for it.
Once the queue is over that, the server throws away every queued block that it has not started sending and puts a
Dropped message in their place:

| Offset | Size | Type | Field                                 |
|-------:|-----:|------|---------------------------------------|
| 0      | 8    | u64  | Index of the first skipped sample     |
| 8      | 8    | u64  | Number of samples skipped             |
| 16     | 4    | u32  | Epoch of the first skipped sample     |
| 20     | 1    | u8   | Cause. 1 = this client's queue filled |
| 21     | 3    |      | Reserved, 0                           |

Text messages (State, Notice) are never dropped. The Iq block after a Dropped message has the gap flag set, and its
sample index is the first sample after the skipped ones.

## Status (server to client, once a second while streaming)

| Key                                   | Value                                                         |
|---------------------------------------|---------------------------------------------------------------|
| `time_ns`                             | Server clock, nanoseconds since 1970 UTC                      |
| `radio`                               | `1` while the radio is delivering samples                     |
| `clients`                             | Number of connected clients                                   |
| `queue_ms`, `queue_bytes`             | How much is queued on the server for this client              |
| `queue_dropped`, `queue_drop_events`  | Samples skipped for this client so far, and how many times    |
| `radio_lost`                          | Samples the radio has lost since it was started               |
| `bits_per_sample`                     | Recent average cost of one complex sample, in bits            |
| `stream_bps`, `sent_bps`              | Bits per second produced, and bits per second sent to this client |
| `cpu_temp_c`, `throttled`, `wifi_dbm` | Machine health where available: CPU temperature, the Raspberry Pi throttling flags, Wi-Fi signal level |
| `clock_synced`, `clock_error_us`      | Whether the server's clock is synchronized, and its estimated error. This indicates how far `time_ns` and the block timestamps can be trusted |

## Notice (server to client)

| Key     | Value                            |
|---------|----------------------------------|
| `level` | `info`, `warning` or `error`     |
| `text`  | One sentence to show to the user |
