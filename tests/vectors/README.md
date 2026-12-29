# Test vectors for Iq blocks

Coded Iq messages and exactly what they decode to, for checking another implementation of
[docs/PROTOCOL.md](../../docs/PROTOCOL.md) against this one. `tests/test_vectors.cpp` checks this library against them.

## Files

There is one file of coded blocks for each representation (`samples`, `transform`), integer coder (`rice`, `arith`)
and wrapper (`none`, `zstd`, `xz`), 12 in all:

| File                        | Holds                                                                                  |
|-----------------------------|----------------------------------------------------------------------------------------|
| `<rep>-<coder>-<wrap>.oss` | 3 complete Iq messages, one after the other: the 8-byte message header, then the payload (the 48-byte block header and the coded data). Each block has 4096 samples |
| `<rep>.ints`                | int32, little-endian: the 2 × 4096 integers of each of the 3 blocks, in order          |
| `<rep>.cf32`                | float32, little-endian, I and Q in turn: the 4096 samples of each of the 3 blocks, in order |

All six `.oss` files of one representation decode to the same `.ints` and `.cf32`.

In the `zstd` and `xz` files every block is wrapped, also where that makes it bigger than without the wrapper. A
server leaves the wrapper off such a block; a decoder has to take it either way.

## How to check a decoder

For every block of every `.oss` file:

* the integers must equal those of `<rep>.ints` exactly;
* the samples must be within step × 1e-4 of `<rep>.cf32` in each of I and Q (the step is in the block header). The
  inverse transform of representation 2 is floating point, so other implementations do not match it bit for bit.

An encoder of coder 1 (arithmetic) must turn the integers of a block into exactly the bytes in the `arith-none` file.
Coder 0 (Rice) lets an encoder choose its parameters; the `rice-none` files are what the reference encoder chooses.
The bytes a compressor makes differ between versions of its library, so compare only what `zstd` and `xz` blocks
decode to.

## The signal

The band is simulated: complex Gaussian noise with a standard deviation of 2 steps in each of I and Q, and three
carriers whose power is 31 dB above, 12 dB above and 7 dB below the noise's, at 0.1234, −0.2718 and 0.3721 cycles per
sample. The random numbers come from mt19937 with seed 2026. The third block is all zeros. The step is 1/1024.

## capture-40m.oss

32 consecutive Iq messages (Rice, no wrapper, 8192 samples each) of a live 40 m band, taken on 2026-12-28: 650 kS/s,
`floor:6`, `coding=auto`, 7.295 MHz. The block headers were rebuilt from the capture: the sample index counts from 0 and
the time is 0. It is what the arithmetic coder's size target is measured on.

## Making them again

From the repository's root, after building:

    ./build/oss-vectors tests/vectors

This writes the 12 `.oss` files and the `.ints` and `.cf32` files, and needs a build with both zstd and xz. It does not
touch `capture-40m.oss`, which is made from a capture file that is not in the repository:

    ./build/oss-vectors tests/vectors CAPTURE

`tools/oss-vectors.cpp` describes the capture file's format.

Once published, vectors do not change: a different coder gets a new id.
