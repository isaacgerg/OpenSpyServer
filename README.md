# OpenSpyServer

A small server that streams the whole band of an Airspy HF+ to programs on the network as IQ samples, in far fewer
bits than the samples take raw, and that says of every block of samples exactly what it is.

It was written for a radio on a Raspberry Pi that is reachable only over Wi-Fi, where the stream has to fit a link
that is lossy rather than fast, and where the program at the other end needs the raw band (not a demodulated or
narrowed one) with no samples missing.

OpenSpyServer is an independent project. It is not affiliated with, or endorsed by, Airspy, and it shares no code
and no protocol with Airspy's SpyServer: a SpyServer client cannot connect to it. It can run beside SpyServer on the
same machine (on another port); whichever of the two has a listener holds the radio.

## What it does differently

* **The samples are rounded to the band's own noise floor, then compressed.** The server measures the band's noise
  floor continuously and rounds the samples to a step tied to it (by default half the noise's standard deviation,
  which adds 0.09 dB to the floor), then entropy-codes them. Bits are not spent on describing noise more finely than
  matters, and a quiet band costs no more than a noisy one. Where carriers and narrow signals stand over the noise,
  blocks are coded as their Fourier transform, so a strong signal costs its bits in a few numbers and not in every
  sample.
* **Nothing is lost without being said.** Every block carries the index of its first sample. When a client cannot
  take the stream as fast as it is produced, the server keeps up to five seconds of it waiting, and beyond that
  leaves out a stretch in one piece and says exactly which samples. Samples the radio itself lost are counted too.
* **Every block is labelled.** Its centre frequency and rate (exactly: a retune is announced in the stream before
  the first block it applies to), the time its first sample was received, the rounding step, the noise floor, and how
  many of its samples were at full scale.
* **The server reports its own health** once a second: what is waiting for the client, bits per sample, the
  processor's temperature, a Raspberry Pi's under-voltage and throttling flags, the Wi-Fi level, and whether its
  clock is synchronised.

## Measured

One Raspberry Pi 3 B with an Airspy HF+ Discovery, on 2.4 GHz Wi-Fi (72 Mbit/s link rate, about 1 % of packets lost
in bursts), 40 m band in the evening (the radio's AGC on), 9 December 2026:

| Stream                                    | Mbit/s | Bits per IQ sample | Samples lost         |
|-------------------------------------------|-------:|-------------------:|----------------------|
| OpenSpyServer 768 kS/s, `floor:6`         | 5.4    | 7.1                | none in 5 minutes    |
| OpenSpyServer 1.024 MS/s, `floor:6`       | 6.6    | 6.4                | none in 2 minutes    |
| OpenSpyServer 1.475 MS/s, `floor:6`       | 9.7    | 6.6                | none in 4 minutes    |
| OpenSpyServer 1.475 MS/s, `floor:0`       | 7.4    | 5.0                | none in 3 minutes    |
| OpenSpyServer 768 kS/s, `bits:12`         | 14.6   | 19.0               | none in 2 minutes    |
| OpenSpyServer 768 kS/s, `bits:16`         | 20.5   | 26.7               | none in 2 minutes    |
| SpyServer 368.75 kS/s, 8-bit              | 5.9    | 16                 | none                 |
| SpyServer 368.75 kS/s, 16-bit             | 11.8   | 32                 | 1 to 6 %, on and off |
| SpyServer 368.75 kS/s, float              | 23.6   | 64                 | about 36 %           |

(The SpyServer rows were measured the same day, in the afternoon, on the same link. Its 8-bit samples are the top 8
bits of the 16, with no gain before them unless the client sets one, so a quiet band's noise is a fraction of one
count.)

The server used about two thirds of one of the Pi's four cores at 768 kS/s and a little over one core at 1.475 MS/s.

`bits:12` and `bits:16` round to a fixed step whatever the band holds. They cost far more than the `floor` settings
for no gain in what can be received: bits below the noise floor describe noise.

## Building

Linux, a C++20 compiler, CMake 3.16 or later, and [libairspyhf](https://github.com/airspy/airspyhf) for the radio
(without it the server is built with its simulated radio only).

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build -j
    ctest --test-dir build

The tests run the server itself with the simulated radio on 127.0.0.1. They never open a real radio.

## Running

    build/openspyserver

listens on port 5556 and opens the first Airspy HF+ it finds when a client asks for samples.

    --port N             TCP port to listen on (default 5556)
    --bind ADDRESS       IPv4 address to listen on (default 0.0.0.0, every interface)
    --device NAME        airspyhf (default) or sim (a simulated radio)
    --serial HEX         which Airspy HF+ when there are several
    --rate N             samples a second until a client chooses (default 768000)
    --centre HZ          centre frequency until a client chooses (default 7200000)
    --quality Q          floor:N or bits:N (default floor:6)
    --buffer-seconds S   how much of the stream may wait for a slow client (default 5)
    --max-clients N      (default 4; the first connected controls the radio)
    --settle-ms N        samples set aside after a retune while the radio settles (default 100)
    --station TEXT  --antenna TEXT  --latitude DEG  --longitude DEG    told to clients

To install it as a systemd service (edit `deploy/openspyserver.service` first if the user that may open the radio is
not `pi`):

    cd build && sh ../deploy/install.sh

There is no password and no encryption: anyone who can reach the port can listen, and the first to connect tunes the
radio. Run it on a network you trust, or bind it to an address that only you can reach.

## Trying it

`oss-cli` connects, prints what the server and its radio are, and measures the stream:

    build/oss-cli HOST --rate 768000 --centre 7200000 --seconds 30
    build/oss-cli HOST --quality floor:0 --seconds 10 --out band.cf32     # the samples, as 32-bit float I, Q

Its last line counts the gaps, the samples the radio lost, the samples left out on the way, and the longest the
stream paused.

## Quality

| Setting           | Step                                              | Noise added to the band's floor |
|-------------------|---------------------------------------------------|--------------------------------:|
| `floor:0`         | the noise's standard deviation in I (or Q)        | 0.35 dB                         |
| `floor:6` (default) | half of that                                    | 0.09 dB                         |
| `floor:12`        | a quarter                                         | 0.02 dB                         |
| `bits:N`          | 2^(1−N) of full scale, fixed                      | depends on the band             |

## Writing a client

[docs/PROTOCOL.md](docs/PROTOCOL.md) describes the protocol. `include/oss/codec.h` and `include/oss/protocol.h`
with `src/codec.cpp` and `src/protocol.cpp` are everything a client needs to read it: they depend on nothing but the
C++ standard library and build on any platform. `tools/oss-cli.cpp` is a complete client in one file.

## Limits

* One radio, of one kind: an Airspy HF+ through libairspyhf (tested with an HF+ Discovery). Another kind of radio
  needs one class written for it (`src/device.h`; `src/device_airspyhf.cpp` is the example).
* The server runs on Linux only.
* The server-side processing that SpyServer offers (narrow channels, FFT for a display, reduced-rate IQ) is left out
  on purpose: the whole band is sent, and the client does what it likes with it.

## Licence

MIT: see [LICENSE](LICENSE).
