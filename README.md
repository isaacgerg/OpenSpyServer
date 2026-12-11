# OpenSpyServer

OpenSpyServer streams the full IQ band of an Airspy HF+ over the network, the way SpyServer does, in 5 to 7 bits per
IQ sample where SpyServer uses 16 or 32. I built it for a radio that sits on a Raspberry Pi at the far end of a
Wi-Fi link.

It's for software that needs every sample of a wide band from a radio on a weak link. If you just want to listen to
a remote radio, use SpyServer: OpenSpyServer has its own protocol, so SDR# and SDR++ can't connect to it. You need a
client that speaks it. There's a small C++ client library in this repo, and
[the protocol is documented](docs/PROTOCOL.md).

It's an independent project, not affiliated with Airspy.

## Why I wrote it

My HF+ Discovery is on a Raspberry Pi 3, and the only way to reach the Pi is 2.4 GHz Wi-Fi. My receiver software
runs on a PC and needs the whole band as raw IQ: it keeps a rolling buffer of everything the radio hears, so it can
go back and pull a signal out after it has noticed it. A server that tunes and filters on the Pi and sends one
narrow channel is no use for that.

SpyServer can send the whole band, but over this link it gave me three choices and I didn't like any of them:

* **8-bit samples** fit comfortably (5.9 Mbit/s for 369 kS/s), but 8 bits is 48 dB of range. On a quiet band the
  noise floor ends up a small fraction of one count and weak signals are rounded away, unless the client keeps
  adjusting SpyServer's digital gain to suit the band.
* **16-bit samples** double the traffic to 11.8 Mbit/s. On a good evening that arrives whole. On a bad afternoon
  the same stream lost 1 to 6 % of its samples, on and off.
* **The radio's full bandwidth** was out of reach. 1.475 MS/s needs 23.6 Mbit/s even in 8-bit, and a third of the
  samples never arrived.

The link isn't slow so much as uneven. It loses about 1 % of its packets, in bursts, and each burst stalls TCP for a
moment. The SpyServer build I measured keeps very little waiting for a client (a 512 kB send buffer, about a third
of a second of 16-bit samples at 369 kS/s), so a stall longer than that means samples are thrown away.

Most of those bits were never worth sending. On HF the band's noise floor sits far above the last bit of a 16-bit
sample, so the bottom bits of every sample are a very precise description of noise. OpenSpyServer measures the noise
floor, rounds the samples to a step just under it, and compresses what is left.

## What you get compared with SpyServer

|                                | SpyServer                                         | OpenSpyServer                                           |
|--------------------------------|---------------------------------------------------|---------------------------------------------------------|
| Bits per IQ sample on the wire | 16 (8-bit), 32 (16-bit) or 64 (float)             | 5 to 7 on a typical HF band                             |
| Dynamic range                  | 48 dB in 8-bit, full in 16-bit                    | Full: the rounding step follows the band's noise floor  |
| A stall on the network         | Samples are discarded once 512 kB is waiting      | Up to 5 s of samples is held for you (configurable)     |
| When samples do go missing     | A gap in the message sequence numbers             | A message saying exactly which samples, by index        |
| Retuning                       | IQ messages don't carry a frequency, so the client has to guess when the change took effect | Every block is tied to the settings it was received with |
| Timestamps                     | None                                              | UTC time of the first sample of every block             |
| Server health                  | Not reported                                      | CPU temperature, Pi under-voltage and throttling, Wi-Fi signal, clock sync and queue depth, once a second |
| Clients                        | SDR#, SDR++ and others                            | Your own, using the library here                        |
| Radios                         | Airspy R2 and Mini, HF+, RTL-SDR                  | Airspy HF+ only                                         |
| Narrow-band and FFT-only modes | Yes                                               | No. It only sends the whole band                        |
| Runs on                        | Windows and Linux                                 | Linux                                                   |

The last four rows are what you give up. If all you want is to listen to a remote radio in SDR#, SpyServer is the
right tool.

## Does it make a difference?

### Bandwidth

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/rate-dark.png">
  <img src="docs/img/rate-light.png" alt="Network rate needed against bandwidth streamed, for SpyServer in 8-bit and 16-bit and for OpenSpyServer" width="800">
</picture>

Each point is one minute of the 40 m band at night, one stream after another over the same link. SpyServer got
369 kS/s through in 16-bit and 738 kS/s in 8-bit. For the radio's full 1.475 MS/s in 8-bit it needed 23.6 Mbit/s,
got about 15.5 Mbit/s through, and lost 34 % of the samples. OpenSpyServer sent the same 1.475 MS/s in 9.8 Mbit/s
and every sample arrived. In longer runs the same evening it went four to five minutes at 768 kS/s and at
1.475 MS/s without losing one.

### Bits per sample

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/bits-dark.png">
  <img src="docs/img/bits-light.png" alt="Bits per IQ sample for OpenSpyServer's two quality settings on three bands, against SpyServer's 16 and 32" width="800">
</picture>

These are recordings of three bands run through the encoder. A busy band costs a little more than a quiet one, but
not much: most of the cost is the noise floor itself, and the step is set relative to that.

### What it costs in signal

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/spectrum-dark.png">
  <img src="docs/img/spectrum-light.png" alt="Spectrum of the 40 m band before and after coding, and the difference between the two" width="800">
</picture>

The grey trace is ten seconds of 40 m as the radio delivered it, and the blue trace on top of it is the same
recording after the default coding. The bottom panel is the difference. Where the band is quietest the noise floor
comes up by 0.09 dB at the default setting and 0.35 dB at Compact, and by less wherever there is a signal. The rise
at the two edges is outside the radio's own filter, where there is nothing else to see.

### Signals under the noise

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/wspr-dark.png">
  <img src="docs/img/wspr-light.png" alt="Every WSPR decode on 20 m through SpyServer 16-bit, SpyServer 8-bit and OpenSpyServer, against the signal-to-noise ratio the decoder reported" width="800">
</picture>

Rounding the samples near the noise floor sounds like it should wipe out anything weaker than the noise, such as
WSPR. It doesn't. The noise is a couple of rounding steps tall, so a weak signal riding on it still tips which way
each sample rounds, and over a two-minute transmission those tips add back up to the signal.

To check, I had the radio listen to the 20 m WSPR frequency for half an hour, one two-minute slot through each
server in turn: SpyServer in 16-bit and in 8-bit at 369 kS/s, and OpenSpyServer sending the full 1.475 MS/s at its
default setting. WSJT-X's `wsprd` found 44, 45 and 45 signals, the weakest at -27, -28 and -29 dB.

That isn't a like-for-like test, and it can't be. One radio feeds one server at a time, so no two streams heard the
same two minutes, and a WSPR signal moves a few dB from one slot to the next.

For stations heard through more than one server, OpenSpyServer averaged 1.5 dB under SpyServer's 16-bit stream
(18 stations) and 0.5 dB over its 8-bit stream (15 stations). That's the fading, not the servers: SpyServer's own
two formats came out 2.2 dB apart (18 stations).

Worked out from the samples themselves, the rounding costs 0.06 dB at the WSPR frequency for OpenSpyServer, the same
as for SpyServer's 8-bit stream on this band. What did differ was gaps. SpyServer's 16-bit stream had them in four
of its five slots (up to 0.9 % of the samples missing); the other two streams had none.

All of this was measured with one HF+ Discovery on one Raspberry Pi 3 B, on one evening and one afternoon in December
2026. Your link and your bands will differ.

## How it works

1. **Measure the noise floor.** The server keeps a running spectrum of the band and takes a low percentile of it as
   the floor, so strong signals don't move it.
2. **Round to a step tied to the floor.** By default the step is half the noise's standard deviation, which raises
   the floor by 0.09 dB. A quiet band gets a small step and a noisy band a large one, so both cost about the same
   number of bits.
3. **Compress.** The rounded numbers are small, and a Rice code stores them in a few bits each. Each block is coded
   either as samples or as its Fourier transform, whichever comes out smaller. The transform wins whenever carriers
   and narrow signals stand well above the noise, because a strong signal then costs its bits in a few frequency
   bins rather than in every sample.

The client undoes the last two steps and gets ordinary complex float samples.

## Getting started

You need Linux, a C++20 compiler, CMake 3.16 or newer, and [libairspyhf](https://github.com/airspy/airspyhf).

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build -j
    ctest --test-dir build        # runs the server against a simulated radio; never touches a real one

Start the server on the machine with the radio:

    build/openspyserver

It listens on port 5556 and opens the radio when the first client asks for samples. From another machine, check the
stream:

    build/oss-cli HOST --rate 768000 --centre 7200000 --seconds 30

`oss-cli` prints what the server and radio are, then a summary: Mbit/s, bits per sample, gaps, samples lost by the
radio, samples dropped on the way, and the longest pause in the stream. Add `--out band.cf32` to save the samples.

To run it as a service on a Raspberry Pi (edit `deploy/openspyserver.service` first if your user isn't `pi`):

    cd build && sh ../deploy/install.sh

It can run next to SpyServer on the same machine. They use different ports, and whichever has a listener holds the
radio.

### Server options

    --port N             TCP port (default 5556)
    --bind ADDRESS       address to listen on (default 0.0.0.0)
    --serial HEX         which Airspy HF+, if there are several
    --rate N             sample rate until a client picks one (default 768000)
    --centre HZ          centre frequency until a client picks one (default 7200000)
    --quality Q          floor:N or bits:N (default floor:6)
    --buffer-seconds S   how much to hold for a slow client before dropping (default 5)
    --max-clients N      default 4; the first to connect controls the radio, the rest listen
    --settle-ms N        samples discarded after a retune while the radio settles (default 100)
    --station TEXT  --antenna TEXT  --latitude DEG  --longitude DEG    passed on to clients
    --device sim         a simulated radio, for testing without hardware

### Quality settings

| Setting              | Rounding step                              | Noise floor rises by | Typical cost             |
|----------------------|--------------------------------------------|---------------------:|--------------------------|
| `floor:0`            | the noise's standard deviation             | 0.35 dB              | 5 bits per sample        |
| `floor:6` (default)  | half of that                               | 0.09 dB              | 7 bits per sample        |
| `floor:12`           | a quarter                                  | 0.02 dB              | 9 bits per sample        |
| `bits:12`, `bits:16` | fixed, like ordinary 12- or 16-bit samples | depends on the band  | 19 to 27 bits per sample |

The fixed settings are there for comparison, and for when you don't want to rely on the floor estimate. They cost
about three to four times as much, and the extra bits describe noise.

## Writing a client

Four files are all a client needs: `include/oss/codec.h`, `include/oss/protocol.h`, `src/codec.cpp` and
`src/protocol.cpp`. They depend only on the C++ standard library and build anywhere. `tools/oss-cli.cpp` is a
complete client in one file, and [docs/PROTOCOL.md](docs/PROTOCOL.md) has the byte-level description if you want to
write one in another language.

## Things to know

* There's no password and no encryption. Anyone who can reach the port can listen, and the first client to connect
  tunes the radio. Keep it on a network you trust.
* On the Pi 3 B the server used about two thirds of one core at 768 kS/s and a little over one core at
  1.475 MS/s.
* Supporting another radio means writing one class (`src/device.h`; `src/device_airspyhf.cpp` is the example).

## License

MIT. See [LICENSE](LICENSE).
