# The OpenSpyServer protocol, version 1

One TCP connection carries everything. The server listens on port 5556 unless told otherwise. All numbers are
little-endian. `include/oss/protocol.h` and `include/oss/codec.h` are the reference implementation of this document,
and depend on nothing but the C++ standard library.

## Messages

Every message, in either direction, is an 8-byte header followed by a payload:

| Offset | Size | Field                                             |
|-------:|-----:|---------------------------------------------------|
| 0      | 1    | `'O'` (0x4F)                                      |
| 1      | 1    | `'S'` (0x53)                                      |
| 2      | 1    | message type                                      |
| 3      | 1    | 0 (reserved: a receiver ignores it)               |
| 4      | 4    | payload length in bytes (at most 4 MiB = 4194304) |

A header that does not start with `OS`, or claims a longer payload, is not this protocol: the receiver of it closes
the connection.

| Type | Name    | From   | Payload                                               |
|-----:|---------|--------|-------------------------------------------------------|
| 1    | Info    | server | text: what the server and its radio are               |
| 2    | State   | server | text: the settings of one numbered epoch of blocks    |
| 3    | Iq      | server | a block of samples (binary, below)                    |
| 4    | Status  | server | text: once a second, how stream and machine are doing |
| 5    | Notice  | server | text: something the user should read                  |
| 6    | Dropped | server | samples that were left out for this client (binary)   |
| 16   | Set     | client | text: settings to change                              |

A receiver ignores message types it does not know, and fields it does not know in text messages.

Text payloads are UTF-8 lines of `key=value`, each ended by a newline (`\n`). Keys are lower-case letters, digits and
underscores. A value runs to the end of its line.

## The conversation

1. The client connects. The server sends **Info**, then **State**.
2. The client sends **Set** messages whenever it likes. `streaming=1` asks for the samples.
3. While a client is streaming it receives **Iq** blocks, a **State** before the first block of every epoch, **Status**
   once a second, and **Dropped** and **Notice** when there is something to say.

The first client connected controls the radio (`control=1` in its State). Others can listen (they get the same
blocks) but their requests to change the radio are answered with a warning Notice. When the controlling client
leaves, the client that has been connected longest takes control, and is sent a State that says so.

The server opens the radio only while at least one client is streaming, and lets go of it when none is.

## Set (client to server)

| Key         | Value                                                                              |
|-------------|------------------------------------------------------------------------------------|
| `name`      | what the client calls itself (for the server's log; at most 64 characters)         |
| `streaming` | `1` to receive samples, `0` to stop                                                |
| `centre_hz` | centre frequency of the band, Hz (within `min_hz`..`max_hz` of Info)               |
| `rate`      | samples a second: one of `rates` of Info                                           |
| `att_db`    | the radio's attenuator, dB: one of `att_db` of Info                                |
| `agc`       | `1`/`0`: the radio's own automatic gain                                            |
| `lna`       | `1`/`0`: the radio's preamplifier                                                  |
| `quality`   | `floor:N` or `bits:N` (below)                                                      |
| `coding`    | `auto` (default), `samples` or `transform` (below)                                 |

Any number of keys may be in one message; they are applied together. A value that cannot be is refused with a warning
Notice, and the rest of the message is still applied.

### Quality

Samples are rounded to a step before they are coded. Rounding to a step adds noise of step²/12 to I and to Q.

* `floor:N` (N from −6 to 40; the default is `floor:6`): the step is N dB below the standard deviation of the band's
  own noise in I (or Q). The server measures that noise floor continuously. `floor:0` adds 0.35 dB to the band's noise
  floor, `floor:6` adds 0.09 dB, `floor:12` adds 0.02 dB. The step follows the floor, so a quiet band and a noisy one
  cost about the same number of bits.
* `bits:N` (N from 4 to 24): the step is fixed at 2^(1−N) of full scale, whatever the band holds: `bits:16` is the
  step of 16-bit samples (1/32768), `bits:12` of 12-bit samples. These are always coded as samples.

## Info (server to client)

| Key              | Value                                                                  |
|------------------|------------------------------------------------------------------------|
| `protocol`       | `1`                                                                    |
| `server`         | the server's name and version                                          |
| `device`         | the radio                                                              |
| `serial`, `firmware`, `library` | of the radio and of the library that drives it          |
| `rates`          | the rates it offers, samples a second, separated by commas             |
| `min_hz`, `max_hz` | the centre frequencies it can be tuned to                            |
| `att_db`         | the attenuator's settings, dB, separated by commas                     |
| `agc`, `lna`     | `1` when the radio has one                                             |
| `buffer_seconds` | how much of the stream the server keeps waiting for a slow client      |
| `station`, `antenna`, `latitude`, `longitude` | as the server's owner described the station, when they did |

## State (server to client)

| Key             | Value                                                                                |
|-----------------|--------------------------------------------------------------------------------------|
| `epoch`         | the number Iq blocks received with these settings carry                              |
| `stream`        | a number that changes when the sample count starts again from 0 (a new rate)         |
| `centre_hz`, `rate`, `att_db`, `agc`, `lna`, `quality`, `coding` | the settings                        |
| `control`       | `1` when this client controls the radio                                              |
| `block_samples` | samples in a block at this rate                                                      |

Every change of the radio's settings starts a new epoch. A streaming client is always sent the State of an epoch
before that epoch's first block, so a block's centre frequency and rate are known exactly: they are those of the
State with the block's epoch number. Blocks of the previous epoch that were already on their way arrive first, and
still belong to the previous settings.

After a retune the server sets aside the samples the radio delivers while it settles (100 ms unless the server was
started with another `--settle-ms`). They are counted in the sample index, and the first block after them is flagged
as following a gap. A change of rate starts the sample index again from 0.

## Iq (server to client)

A 48-byte header, then the coded samples.

| Offset | Size | Type | Field                                                                              |
|-------:|-----:|------|------------------------------------------------------------------------------------|
| 0      | 8    | u64  | index of the block's first sample, counted since the stream started at this rate; samples lost anywhere are counted |
| 8      | 8    | i64  | when the first sample was received: nanoseconds since 1970-01-01 UTC, by the server's clock |
| 16     | 4    | u32  | epoch                                                                              |
| 20     | 4    | u32  | number of samples in the block (at most 262144)                                    |
| 24     | 4    | f32  | step: a sample is (I + jQ) × step, full scale being 1.0                            |
| 28     | 4    | f32  | the band's noise floor: power of one complex sample of it, dB relative to full scale |
| 32     | 4    | u32  | samples in the block at or beyond full scale (the radio was overloaded)            |
| 36     | 4    | u32  | samples the radio lost immediately before this block                               |
| 40     | 1    | u8   | codec: 1 samples, 2 transform                                                      |
| 41     | 1    | u8   | flags: 1 this block does not follow on from the one before it; 2 the radio itself lost samples just before it |
| 42     | 1    | u8   | codec 2: log2 of the transform size                                                |
| 43     | 5    |      | 0                                                                                  |

The block size is the smallest power of two that is at least a hundredth of a second of samples.

### Codec 1: samples

The integers `round(I / step)`, `round(Q / step)` of each sample in turn (2 × count integers, each rounded to
the nearest), Rice coded as below. The receiver multiplies by the step.

### Codec 2: transform

The block is cut into consecutive pieces of N = 2^(byte 42) samples (N from 256 to 65536; the count is a whole number
of pieces). Each piece is transformed:

    X[k] = (1/√N) · Σ x[n] · e^(−2πj·k·n/N),   k = 0 .. N−1

and the integers `round(Re X[k] / step)`, `round(Im X[k] / step)` are coded, piece after piece, k from 0 up, as one
run of 2 × count integers in the same Rice code. The receiver multiplies by the step and transforms back:

    x[n] = (1/√N) · Σ X[k] · e^(+2πj·k·n/N)

With this scaling, rounding the transform to the step adds exactly the noise that rounding the samples to it would,
spread evenly over the piece. What is gained is that a carrier or a narrow signal standing far over the noise costs
its many bits in a few numbers only, instead of in every sample. With `coding=auto` the server codes each block the
way that comes out smaller: on short-wave bands that is the transform nearly always; a band of sharp pulses is
smaller as samples.

### The Rice code

The integers are coded in chunks of 256 (the last chunk may be shorter). Bits are written most significant first; the
last byte of the payload is filled with zero bits.

For each chunk:

* 5 bits: the parameter k (0 to 30) for this chunk;
* then each integer v, as u = 2v when v ≥ 0 and u = −2v − 1 when v < 0:
  * if u >> k is less than 24: that many 1 bits, a 0 bit, then the low k bits of u;
  * otherwise: 24 one-bits, then u as 32 bits.

An integer's magnitude is at most 2^30 − 1. The sender may choose any k; the reference encoder tries those near the
size of the chunk's median number and takes the one that gives the fewest bits.

A receiver must check as it decodes that it stays inside the payload, and refuse a block whose count, step (not
finite, or not above zero), codec or transform size cannot be.

## Dropped (server to client)

The server keeps at most `buffer_seconds` of the stream waiting for a client that is not taking it as fast as it is
produced (a slow link, or a busy client). Beyond that it leaves out all the blocks that are waiting and not yet partly
sent, at once, and says exactly what it left out, in the stream at the place where they would have been:

| Offset | Size | Type | Field                                  |
|-------:|-----:|------|----------------------------------------|
| 0      | 8    | u64  | index of the first sample left out     |
| 8      | 8    | u64  | how many samples                       |
| 16     | 4    | u32  | epoch of the first                     |
| 20     | 1    | u8   | cause: 1 this client's queue was full  |
| 21     | 3    |      | 0                                      |

Text messages (State, Notice) are never left out. The block after a Dropped message carries the flag "does not
follow on", and its sample index is that of the first sample after those left out.

## Status (server to client, once a second while streaming)

| Key                 | Value                                                                        |
|---------------------|------------------------------------------------------------------------------|
| `time_ns`           | the server's clock, nanoseconds since 1970 UTC                               |
| `radio`             | `1` while the radio is delivering samples                                    |
| `clients`           | clients connected                                                            |
| `queue_ms`, `queue_bytes` | what is waiting on the server for this client                          |
| `queue_dropped`, `queue_drop_events` | samples left out for this client so far, and in how many goes |
| `radio_lost`        | samples the radio has lost since it was started                              |
| `bits_per_sample`   | bits a complex sample is costing, lately                                     |
| `stream_bps`, `sent_bps` | bits a second produced, and sent to this client                         |
| `cpu_temp_c`, `throttled`, `wifi_dbm` | the machine's health, where it can say (a Raspberry Pi's throttled flags, the wireless link's level) |
| `clock_synced`, `clock_error_us` | whether the server's clock is synchronised, and its estimated error: how far `time_ns` and the blocks' times can be trusted |

## Notice (server to client)

| Key     | Value                           |
|---------|---------------------------------|
| `level` | `info`, `warning` or `error`    |
| `text`  | a sentence for the user to read |
