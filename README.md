# OpenSpyServer

OpenSpyServer streams the full IQ band of an Airspy HF+, an Airspy R2 or Mini, an RTL-SDR, an SDRplay RSP or an ADALM-PLUTO over
the network.
It is a drop-in, open-source replacement for SpyServer with extra features, including a web interface, client management
tools, and support for more efficient IQ streaming protocols.

## Download

Ready-made programs for each system are in the [`binaries`](binaries) folder. The file names do not change between
versions, so these links always give the latest version.

| System | File |
|---|---|
| Windows 10 or later, 64-bit | [openspyserver-windows-x64.zip](https://github.com/isaacgerg/OpenSpyServer/raw/main/binaries/openspyserver-windows-x64.zip) |
| Linux on a PC, 64-bit | [openspyserver-linux-x64.tar.gz](https://github.com/isaacgerg/OpenSpyServer/raw/main/binaries/openspyserver-linux-x64.tar.gz) |
| Raspberry Pi OS and other Linux on ARM, 64-bit | [openspyserver-linux-arm64.tar.gz](https://github.com/isaacgerg/OpenSpyServer/raw/main/binaries/openspyserver-linux-arm64.tar.gz) |
| macOS 12 or later, Apple silicon and Intel | [openspyserver-macos.zip](https://github.com/isaacgerg/OpenSpyServer/raw/main/binaries/openspyserver-macos.zip) |

Each file contains the server (`openspyserver`), the [bridge for SDR#](#using-the-local-shim-oss-bridge) (`oss-bridge`)
and the command-line client (`oss-cli`). Each program prints its version with `--version`:

    ./openspyserver --version

On Windows the version is also in the properties of the file, under Details.

* Support for the Airspy HF+ is built in. The [other radios](#airspy-r2-and-mini-rtl-sdr-sdrplay-rsp-and-adalm-pluto) need their own
  libraries to be installed.
* The Linux programs need Raspberry Pi OS 12 (Bookworm), Debian 12, Ubuntu 22.04 or anything newer. The `airspyhf`
  package of the system gives ordinary users permission to use an Airspy HF+.
* The programs are not signed, so Windows may show a warning the first time. macOS marks a downloaded program and refuses
  to start it until the mark is removed with `xattr -dr com.apple.quarantine openspyserver-macos`.
* The program for 64-bit ARM runs with a real Airspy HF+ on a Raspberry Pi. The others have been tested with the
  simulated radio (`--device sim`) only, and the Intel version for macOS has not been run.

## Quick start

The server runs on the machine that has the radio, and the listening program can be on any other machine on the network.

1. The downloaded file is unpacked, and the server is started from the folder in it. This is the start on a Raspberry Pi
   with an Airspy HF+:

       tar xzf openspyserver-linux-arm64.tar.gz
       cd openspyserver-linux-arm64
       ./openspyserver

   On Windows the command is `openspyserver.exe` in a Command Prompt. For [another radio](#airspy-r2-and-mini-rtl-sdr-sdrplay-rsp-and-adalm-pluto),
   its name is added, such as `--device rtlsdr`. With `--device sim` the server runs without a radio, on simulated signals.
2. SDR# connects to `sdr://HOST:5555`, where `HOST` is the name or address of that machine.
3. The status page is at `http://HOST:5555/` in a browser. It shows the band and who is connected, and it changes the
   settings of the radio.

<img src="docs/img/webui.png" alt="Top of the OpenSpyServer status page: the band's spectrum, one OpenShannon client at home using arithmetic coding and one browser client from outside with its location, frequency and daily budget, and a traffic graph" width="800">

More: [features](#features) · [status page](#status-page) · [using the server](#using-the-server) ·
[SDR# over Wi-Fi](#using-the-local-shim-oss-bridge) · [comparison with SpyServer](#comparison-with-spyserver) ·
[measurements](#measurements) · [building from source](#building-from-source) · [writing a client](#writing-a-client)

## Features

OpenSpyServer is intended for software that needs every sample of a wide band from a radio on a weak link. It speaks
its own compressed protocol (**OpenShannon**) alongside a clean-room SpyServer compatibility interface and a status
web page on the same port (default 5555), or with the web page split onto its own port such as 80. A small C++ client
library is in this repository, and [the protocol is documented](docs/PROTOCOL.md).

* OpenShannon sends the full band of the radio in about 5 to 7 bits per IQ sample on a typical HF band and keeps its full
  dynamic range. It works in two stages: each sample is rounded to a step set by the noise floor of the band
  (`floor:N`) or by a fixed number of bits (`bits:N`), and the integers are then coded without loss by Rice-Golomb or
  arithmetic coding ([how it works](#how-it-works)). Every block of samples carries its UTC time and the radio settings
  it was received with.
* SDR# and other SpyServer clients connect to the same port as OpenShannon clients.
* A [status page](#status-page) in the browser shows the band, who is connected, where they are and what they listen to.
  It also changes the radio settings, disconnects clients and gives control of the radio to a client of your choice,
  whatever the settings for outside and browser clients say.
* The status page has a [chart of listening time](#listening-by-hour-and-frequency) by hour of the day and frequency
  band, and a [world map](#visitors-and-daily-budgets) of the outside addresses that connected since midnight.
* An outside address can be banned on the status page. Its connections are closed and new ones are refused until the
  ban is removed on the same page. Addresses in the home network cannot be banned.
* The server can be listed in Airspy's public directory, as with SpyServer's `list_in_directory`. The listing is off by
  default and is set on the status page.
* Listeners from outside the home network have their own limit, one at a time by default, and cannot tune the radio
  unless the owner allows it. One place is always kept for a client at home, and one outside address can hold at most
  two places.
* When outside listeners may tune, they can retune the radio at most 5 times a second by default. The limit is set on
  the status page.
* An outside client that connects and takes no stream is disconnected after two minutes (`--idle-seconds`).
* The server disconnects clients that send commands too fast or do not read its replies, and limits how many
  connections an outside address can hold open. An outside address that was disconnected for flooding has to wait 10
  seconds before it can connect again.
* The status page refuses requests that come from other websites. A browser outside the home network does not see the
  addresses of the listeners or the activity log, and cannot change anything unless it has the token set with
  `--web-token`.
* OpenShannon clients are sent the health of the server once a second: CPU temperature, Pi under-voltage and
  throttling, Wi-Fi signal, clock sync and queue depth.
* Each address outside the home network has a daily budget of samples, by default one hour of the full band at 768
  kS/s. Streams up to 48 kS/s, which is enough for listening, and the waterfall do not count. An address that has used
  its budget can still have the narrow streams. The status page shows what each address has used and sets both limits.
* Bans, the daily budgets, the listening times, the visitors, the directory listing and the radio settings are kept
  across restarts when `--config` is given.
* `oss-bridge` receives the compressed stream on a PC and passes it to SDR# there as ordinary SpyServer samples.
* Programs that run in a web browser, such as WebAssembly ones, can connect over [WebSocket](#browser-clients-websocket)
  at `/ws` and get the same OpenShannon stream. This is off by default. Browser clients are always treated as listeners
  from outside and only listen unless the owner allows them to tune. `--ws-allow-origin` limits them to the pages of
  chosen sites.
* An [AI assistant](#ai-assistants-mcp) such as Claude can use the radio through the Model Context Protocol. It can
  look at the band, record IQ samples, and see who is connected and how the server is used. This is off by default and
  answers only the home network.
* The radio's serial number is hidden from clients and from pages outside the home network by default.

## Status page

The status page is served on the same port as the IQ streams (`http://HOST:5555/`) or on a dedicated `--web-port`
such as port 80. The pictures here show it with the simulated radio, four example clients and made-up addresses.

The top of the page, shown above, has the center frequency and sample rate, the total outgoing traffic, and counts of
the samples the radio lost or clipped. Below these are the spectrum of the band, the connected clients, and the traffic
of each client over the last 10 minutes. Each client has a color, which also marks the part of the spectrum it listens
to. The list gives its location, how long it has been connected, the frequency, the format, the sample rate, the
bitrate, the queue depth, the samples its address was sent today, and how much of the daily budget is used.

### Activity log and bans

<img src="docs/img/webui-log.png" alt="Activity log with times, addresses with their locations, and what each client did" width="800">

<img src="docs/img/webui-bans.png" alt="Banned Addresses panel with one address, its location and its Remove button" width="800">

The log shows the last 100 events. The Times button at the top of the page switches every time on it between UTC and the
browser's local time, and the browser remembers the choice. The table of visitors has a Ban button for each address, which
asks before it bans, and the Remove button lifts the ban. The location of an outside address is shown under it, here
and wherever else the address appears on the page.

### Radio settings

<img src="docs/img/webui-control.png" alt="Live Radio Control panel with center frequency, sample rate, attenuation, AGC, preamplifier, quality, coding, buffer, FFT, client control and serial number settings" width="800">

These settings take effect while clients are listening. Client Control decides whether clients may tune the radio.
Serial Number decides whether clients and pages outside the home network are told the serial number of the radio.
It is hidden by default: SpyServer clients are sent 0, and OpenShannon clients an empty serial.

### Listening by hour and frequency

<img src="docs/img/webui-listening.png" alt="Grid of squares with a row for each band and a column for each hour, brighter where there was more listening, beside the top frequencies and the time at each stream width" width="800">

A grid of squares shows when each band is listened to: one column for each hour of the day and one row for each band
that was used. A brighter square means more listening time. Pointing at a square gives its frequencies and stream
widths. Beside the grid are the most used frequencies and the time spent at each width. The buttons above it choose the
last 7, 30 or 90 days, and all clients or only those from outside. The hours are the server's own time, or UTC when the
Times button is set to it.

A frequency counts once a client has received samples on it for 10 seconds. The waterfall alone does not count, and a
full-band stream counts at its center. No addresses are stored with these times.

### Visitors and daily budgets

<img src="docs/img/webui-visitors.png" alt="Today, Since Midnight panel: a world map with a dot for each made-up outside address, green for the one streaming now, above one table with each address and its location, client, connections, samples, daily budget bar and times, Reset and Ban buttons, and the two settings for the free rate and the daily budget" width="800">

At the bottom of the page is a world map of every outside address that connected since midnight, above a table of the
same addresses. The table includes addresses that were turned away or sent something the server does not know. Each
address has its location under it, and a green dot marks an address that is streaming now. A browser that comes through a trusted
proxy (`--trusted-proxy`) is listed under its own address, IPv4 or IPv6.

Each address outside the home network has a daily budget of samples. For an address that streamed IQ, the table gives
the samples it was sent today, and its bar fills as wide streams use up the budget. The Reset button gives an address
its whole budget back, and the two fields below the table set the sample rate up to which a stream is free and the size
of the budget. The list and the budgets both start again at midnight by the server's clock.

The mouse wheel zooms the map, dragging moves it, and a double-click shows all of it again. Only the home network, or
someone with the web token, can see the map and the table.

The locations come from a file on the server's own disk, so no address is sent to a lookup service. Without the file the
table still works. `deploy/get-locations.sh` fetches the free city database of [DB-IP](https://db-ip.com) (CC BY 4.0,
125 MB unpacked), and `--locations` names the file. Running the script again fetches newer locations.

### Listing in Airspy's directory

<img src="docs/img/webui-directory.png" alt="Airspy Directory panel with the listing switched on, an antenna, a location, a description and the limits for outside listeners" width="800">

This panel puts the server in Airspy's public directory and sets how many listeners from outside may connect at a time,
whether they may tune, and how many times a second they may retune (default 5; 0 = no limit). The location is latitude
and longitude in degrees, with south and west negative, and the panel shows how it reads it. At most two listeners can
connect from the same outside address at once. The line below the form shows whether Airspy's directory accepted the
last listing update, and the error if it did not.

### Browser clients (WebSocket)

<img src="docs/img/webui-websocket.png" alt="Browser Clients (WebSocket) panel with browser clients switched on, browser clients only listening, and the address they connect to" width="800">

Programs that run in a web browser, such as WebAssembly ones, can connect at `ws://HOST:PORT/ws`, on the SDR port and on the web page's port. Each binary WebSocket frame carries one whole OpenShannon message, in both directions, with the usual 8-byte header. The server sends Info as soon as the upgrade is done, and the stream starts when the client sends `streaming=1` in a Set. The subprotocol `openspyserver.v1` is answered when it is offered, and a client that offers none is let in too. Text frames close the connection with code 1003, and pings are answered.

It is off until it is switched on under **Browser Clients (WebSocket)** on the status page, and the switch is kept in the `--config` file. Any web page may open a WebSocket to any address, so a browser client is always treated as a listener from outside, even from the home network. The limits for outside listeners and the daily budget apply to it. Browser clients only listen unless **Browser clients may tune** is set on the status page, and even then only when listeners from outside may tune. `--ws-allow-origin https://example.org` (which may be repeated) lets only pages of those sites connect. A slow browser tab loses IQ blocks the same way a slow TCP client does, with a Dropped message and IqGap on the next block.

A page served over https may only open `wss://`. Put a proxy such as Caddy or Nginx in front to provide TLS, and name it with `--trusted-proxy ADDRESS` so the server reads each browser's real address from the proxy's X-Forwarded-For header. For example, with Caddy on the same machine:

```
radio.example.org {
    reverse_proxy /ws 127.0.0.1:5555
}
```

and `--trusted-proxy 127.0.0.1` on the server.

### AI assistants (MCP)

<img src="docs/img/webui-mcp.png" alt="AI Assistant (MCP) panel with the endpoint switched on, its address, and the command that adds it to Claude Code" width="800">

The server can answer an AI assistant such as Claude through the Model Context Protocol, at `http://HOST:5555/mcp`.
It is off by default and is switched on in the **AI Assistant (MCP)** panel of the status page. With it on, the
assistant can be asked things like "what is on 40 m right now?" and look for itself. It has five tools:

| Tool | What it does |
|---|---|
| `radio_info` | What the radio is and can do: model, frequency range, sample rates, attenuator steps, AGC, preamp, bits, and its settings now |
| `spectrum` | Listens for a few seconds and returns a picture (averaged spectrum above a waterfall) and a list of the signals found, with frequency, bandwidth, strength above the noise and how steadily each was there |
| `capture_iq` | Records the whole band or a narrower piece of it (shifted to 0 Hz and decimated) as a SigMF recording, for the assistant to study with its own code. The server keeps the last 10, at `/mcp/files/` |
| `clients` | Who is connected now: name, protocol, address and rough location, frequency, data rate, daily budget, and recent events |
| `usage` | The outside visitors of the last 24 hours, and listening time by hour and frequency band over 7, 30 or 90 days |

`spectrum` and `capture_iq` can retune the radio first, which changes it for everyone listening. The endpoint
follows the same rules as the status page: it answers the home network, and others only with `--web-token`.
It retunes only for those who could change the settings on the page, so not in `--web-readonly` mode. It
connects to the radio as an ordinary client named "MCP (AI assistant)", so it appears in the list of clients
while a tool runs, and it cannot tune when client control is locked.

To add it to Claude Code:

    claude mcp add --transport http openspyserver http://HOST:5555/mcp

When the server has a `--web-token`, add `--header "Authorization: Bearer TOKEN"`.

## Using the server

The server is started on the machine with the radio:

    ./openspyserver

It listens on port 5555 by default and opens the radio when the first client asks for samples. The same port accepts
OpenSpyServer clients, SpyServer clients (such as SDR#), and HTTP requests for the status and control web page
(`http://HOST:5555/`). From another machine, the stream can be checked with `oss-cli`:

    ./oss-cli HOST --rate 768000 --centre 7200000 --seconds 30

`oss-cli` prints what the server and radio are, then a summary: Mbit/s, bits per sample, gaps, samples lost by the
radio, samples dropped on the way, and the longest pause in the stream, with `packing=` (the coder and wrapper the
server confirmed) and `decode_ms=` (the average time to decode a block). The options `--coder rice|arith` and
`--wrap none|zstd|xz` choose how the server packs the blocks (default `rice` and `none`), and `--out band.cf32` saves
the samples.

### Using the local shim (`oss-bridge`)

To run SDR# in Full IQ mode over Wi-Fi without sending 24 to 49 Mbit/s of raw SpyServer samples over the air, run
`oss-bridge` on the listening PC:

    ./oss-bridge --remote 192.168.1.50:5555

<img src="docs/img/shim-diagram.svg" alt="Architecture diagram showing openspyserver on a Raspberry Pi at 192.168.1.50 sending compressed OSS IQ over Wi-Fi to oss-bridge on a PC at 192.168.1.100, which feeds SDR# over localhost loopback at sdr://localhost:5555" width="820">

`oss-bridge` connects to `openspyserver` using the compressed OpenShannon v2 protocol over the network, decodes the
IQ stream locally, and serves a SpyServer endpoint alongside its own status page on `127.0.0.1:5555`. SDR# connects
to `sdr://localhost:5555` and receives uncompressed Float32, Int24, Int16, or Uint8 IQ over loopback while only the
compressed stream crosses Wi-Fi.

<img src="docs/img/bridge.png" alt="OpenSpyServer Bridge web GUI showing 7.75 Mbps Wi-Fi input translated to 49.17 Mbps Float32 Full IQ for SDR# on localhost with zero drops" width="800">

### Airspy R2 and Mini, RTL-SDR, SDRplay RSP and ADALM-PLUTO

The kind of radio is chosen when the server is started:

    ./openspyserver --device airspy
    ./openspyserver --device rtlsdr
    ./openspyserver --device rsp
    ./openspyserver --device pluto

The ADALM-PLUTO has been tested with a real one. So far the Airspy R2 and Mini, the RTL-SDR and the RSP have been tested
with stand-ins for their libraries only.

* An Airspy R2 or Mini needs libairspy, which is in the `airspy` package on Debian and Raspberry Pi OS. The server offers
  the rates the radio has: 2.5 and 10 MS/s on an R2, 3 and 6 MS/s on a Mini. It tunes from 24 MHz to 1.8 GHz. The
  attenuation setting steps down through libairspy's 22 linearity gains, about a decibel or two each; the AGC turns on
  the LNA and mixer AGCs. The bias tee is left off. Airspy's directory is not offered for these radios yet.

* An RTL-SDR needs librtlsdr, which is in the `rtl-sdr` package on Debian and Raspberry Pi OS. The server offers 0.25 to
  2.4 MS/s. An RTL-SDR Blog V3 or V4 also receives from 500 kHz to 24 MHz. An RTL-SDR does not report lost samples, so the
  server cannot count them.
* An RSP needs version 3.07 or later of the API from [SDRplay](https://www.sdrplay.com/), with its service running. The
  server offers 0.25 to 8 MS/s and uses antenna port A. The attenuation setting is the gain reduction after the mixer,
  and the preamp setting changes the gain before it by about 20 dB. Airspy's directory has no entry for an RSP, so the
  server cannot be listed there with one.
* An ADALM-PLUTO (PlutoSDR) needs libiio 0.x, which is in the `libiio0` package on Debian and Raspberry Pi OS. The server
  offers 0.3 to 6 MS/s and tunes over the range the Pluto reports, which is 325 MHz to 3.8 GHz as sold. It switches the
  transmitter off when it opens the Pluto. A Pluto reports that samples were lost but not how many, so the server works
  out the number from the time. `--serial` also takes a libiio address, such as `ip:192.168.2.1` for a Pluto on the
  network.
  In a test over USB to a virtual machine it lost no samples up to 3 MS/s, and a quarter of them at 4 MS/s. Airspy's
  directory has no entry for a Pluto either.

One server runs one radio, as with SpyServer. For two radios the server is started twice, with a different `--port` and
`--config` for each. If the radios are of the same kind, `--serial` says which one each server uses.

The processor time and the network rate grow with the sample rate. An RTL-SDR at 2.4 MS/s has about three times the
samples of an HF+ at 768 kS/s, and the daily budget of an outside address is used up three times as fast.

### Running as a service

To run the server as a service on a Raspberry Pi, the install script is run from the build folder or from
the folder of the download. If the user is not
`pi`, `deploy/openspyserver.service` has to be edited first. The provided unit file puts the SDR listener on port
5555 and the web status page on port 80 (`--web-port 80`), so port 5555 accepts SDR protocols only.

    cd build && sh ../deploy/install.sh

Because OpenSpyServer defaults to port 5555, it can replace stock SpyServer directly on that port, or run beside it
on a different `--port`.

### Server options

    --port N             TCP port (default 5555)
    --bind ADDRESS       address to listen on (default 0.0.0.0)
    --web-port N         separate TCP port for the web page (0 disables HTTP; omit to share --port)
    --web-bind ADDRESS   address for --web-port (default 0.0.0.0)
    --device NAME        airspyhf (default), airspy (R2 or Mini), rtlsdr, rsp, pluto, or sim for a simulated radio
    --serial TEXT        which radio of that kind, if there are several
    --rate N             sample rate until a client picks one (default 768000; airspy 2500000, rtlsdr 2048000, rsp and pluto 2000000)
    --centre HZ          centre frequency until a client picks one (default 7200000, or 100000000 without HF)
    --quality Q          floor:N or bits:N (default floor:6)
    --buffer-seconds S   how much to hold for a slow client before dropping (default 5)
    --max-clients N      default 4; the first SDR client allowed to tune controls the radio, the rest listen
    --settle-ms N        samples discarded after a retune while the radio settles (default 100)
    --web-token TOKEN    require Bearer or X-Auth-Token for web control mutations
    --web-readonly       disable live settings changes and disconnects from the web page
    --web-host NAME      a further name the web page is reached by, such as radio.example.org
    --idle-seconds S     close clients from outside that listen to nothing for so long (default 120; 0 = never)
    --iq-coders LIST     the integer coders a client may choose for its blocks (default rice,arith; rice is
                         always among them)
    --iq-default-coder NAME  the coder a client gets when it lists that coder but chooses none itself
                         (default rice; a client that does not list it always gets rice)
    --iq-wraps LIST      the wrappers a client may choose (default: none, and zstd if the build has it; none is
                         always among them). xz is off by default because it takes several milliseconds per
                         block on a desktop and can exceed the block's own duration; turn it on with
                         --iq-wraps none,zstd,xz
    --zstd-level N       how hard zstd compresses (default 3)
    --xz-preset N        how hard xz compresses, 0 to 6 (default 1); a value above 6 is treated as 6
    --config PATH        save and reload web UI settings, bans, the day's usage (PATH.usage), the
                         last day's visitors (PATH.visitors) and 90 days of listening times (PATH.listening)
                         across restarts
    --log PATH           where the log is kept (none = no file); see the log file below
    --locations PATH     a city database in the MaxMind DB format, for the map of visitors
    --outside ADDRESS    an address in the home network that passes strangers on, such as a relay
    --directory HOST:PORT  --directory-seconds S    where and how often the directory listing is sent, when it is on
    --station TEXT  --antenna TEXT  --latitude DEG  --longitude DEG    passed on to clients

### Log file

The server logs who connects, what they change and any errors. The log appears in the window the server runs in and is
also kept in a file, in the folder the system uses for logs:

| System | Folder |
|---|---|
| Windows | `%LOCALAPPDATA%\OpenSpyServer` |
| macOS | `~/Library/Logs/OpenSpyServer` |
| Linux | `~/.local/state/openspyserver` |
| Linux, as a service or as root | `/var/log/openspyserver` |

The name of the file contains the port, such as `openspyserver-5555.log`, so that two servers do not share a file. A
service set up before version 0.2.9 keeps its log in `/var/lib/openspyserver` until the new unit file is installed.

Each line begins with the date, the time and the difference from UTC. When the file reaches 10 MB the server starts a new
one, and it keeps the last five full files. The file contains the addresses of visitors, so on Linux and macOS only the
user the server runs as can read it.

### Quality settings

| Setting              | Rounding step                              | Noise floor rises by | Typical cost             |
|----------------------|--------------------------------------------|---------------------:|--------------------------|
| `floor:0`            | the noise's standard deviation             | 0.35 dB              | 5 bits per sample        |
| `floor:6` (default)  | half of that                               | 0.09 dB              | 7 bits per sample        |
| `floor:12`           | a quarter                                  | 0.02 dB              | 9 bits per sample        |
| `bits:12`, `bits:16` | fixed, like ordinary 12- or 16-bit samples | depends on the band  | 19 to 27 bits per sample |

The fixed settings are provided for comparison and for cases where the floor estimate should not be relied on. They
cost about three to four times as much, and the extra bits describe noise.

## Comparison with SpyServer

|                                | SpyServer                                         | OpenSpyServer                                           |
|--------------------------------|---------------------------------------------------|---------------------------------------------------------|
| Bits per IQ sample on the wire | 16 (8-bit), 32 (16-bit) or 64 (float)             | 5 to 7 on a typical HF band                             |
| Dynamic range                  | 48 dB in 8-bit, full in 16-bit                    | Full: the rounding step follows the band's noise floor  |
| A stall on the network         | Samples are discarded once 512 kB is waiting      | Up to 5 s of samples is held (configurable)     |
| When samples do go missing     | A gap in the message sequence numbers             | A message saying exactly which samples, by index        |
| Retuning                       | IQ messages do not carry a frequency, so the client has to guess when the change took effect | Every block is tied to the settings it was received with |
| Timestamps                     | None                                              | UTC time of the first sample of every block             |
| Server health                  | Not reported                                      | CPU temperature, Pi under-voltage and throttling, Wi-Fi signal, clock sync and queue depth, once a second |
| Clients                        | SDR#, SDR++ and others                            | OpenShannon clients, SpyServer clients, and a status web page |
| Radios                         | Airspy R2 and Mini, HF+, RTL-SDR                  | Airspy HF+, R2 and Mini, RTL-SDR, SDRplay RSP, ADALM-PLUTO |
| Narrow-band and FFT-only modes | Yes                                               | Yes on the SpyServer interface; OpenShannon sends the whole band |
| Runs on                        | Windows and Linux                                 | Windows, Linux and macOS |

On one TCP port OpenSpyServer serves the compressed OpenShannon
protocol, a clean-room SpyServer compatibility interface for clients such as SDR#, and an optional browser status
page.

## Measurements

### Bandwidth

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/rate-dark.png">
  <img src="docs/img/rate-light.png" alt="Network rate needed against bandwidth streamed, for SpyServer in 8-bit and 16-bit and for OpenSpyServer" width="800">
</picture>

The figure shows the network rate needed against the bandwidth streamed, for SpyServer in 8-bit and 16-bit and for
OpenSpyServer. Each point is one minute of the 40 m band at night, one stream after another over the same link.
SpyServer got 369 kS/s through in 16-bit and 738 kS/s in 8-bit. For the full 1.475 MS/s of the radio in 8-bit it
needed 23.6 Mbit/s, got about 15.5 Mbit/s through, and lost 34 % of the samples. OpenSpyServer sent the same 1.475
MS/s in 9.8 Mbit/s, and every sample arrived. In longer runs the same evening it ran four to five minutes at 768
kS/s and at 1.475 MS/s without losing a sample.

### Bits per sample

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/bits-dark.png">
  <img src="docs/img/bits-light.png" alt="Bits per IQ sample for OpenSpyServer's two quality settings on three bands, against SpyServer's 16 and 32" width="800">
</picture>

The figure shows the bits per IQ sample for the two quality settings of OpenSpyServer on recordings of three bands
run through the encoder, against the 16 and 32 bits of SpyServer. A busy band costs only a little more than a quiet
band, because most of the cost is the noise floor itself and the step is set relative to the floor.

### What it costs in signal

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/spectrum-dark.png">
  <img src="docs/img/spectrum-light.png" alt="Spectrum of the 40 m band before and after coding, and the difference between the two" width="800">
</picture>

The gray trace is ten seconds of 40 m as the radio delivered it, and the blue trace on top of it is the same
recording after the default coding. The bottom panel is the difference between the two. Where the band is quietest,
the noise floor rises by 0.09 dB at the default setting and 0.35 dB at Compact, and by less wherever there is a
signal. The rise at the two edges is outside the filter of the radio, where there is nothing else to see.

### Signals under the noise

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/wspr-dark.png">
  <img src="docs/img/wspr-light.png" alt="Every WSPR decode on 20 m through SpyServer 16-bit, SpyServer 8-bit and OpenSpyServer, against the signal-to-noise ratio the decoder reported" width="800">
</picture>

Rounding the samples near the noise floor might be expected to remove anything weaker than the noise, such as WSPR.
It does not, because the noise is a couple of rounding steps tall. A weak signal riding on the noise still tips
which way each sample rounds, and over a two-minute transmission those tips add back up to the signal.

To check this, the radio listened to the 20 m WSPR frequency for half an hour, with one two-minute slot through each
server in turn: SpyServer in 16-bit and in 8-bit at 369 kS/s, and OpenSpyServer sending the full 1.475 MS/s at its
default setting. The `wsprd` decoder of WSJT-X found 44, 45 and 45 signals, respectively, the weakest at -27, -28
and -29 dB.

The three streams cannot be compared like for like, because one radio feeds one server at a time. Hence, no two
streams heard the same two minutes, and a WSPR signal moves a few dB from one slot to the next.

For stations heard through more than one server, OpenSpyServer averaged 1.5 dB under the 16-bit stream of SpyServer
(18 stations) and 0.5 dB over its 8-bit stream (15 stations). Differences of this size come from the fading and not
from the servers, since the two formats of SpyServer came out 2.2 dB apart from each other (18 stations).

Computed from the samples themselves, the rounding costs 0.06 dB at the WSPR frequency for OpenSpyServer, the same
as for the 8-bit stream of SpyServer on this band. The streams did differ in gaps: the 16-bit stream of SpyServer
had gaps in four of its five slots (up to 0.9 % of the samples missing), and the other two streams had none.

All of this was measured with one HF+ Discovery on one Raspberry Pi 3 B, on one evening and one afternoon in
December 2026. Other links and other bands will differ.

## How it works

<img src="docs/img/two-stage.svg" alt="Diagram of the two stages: float IQ from the radio is rounded to integers with floor:N or bits:N, which is lossy, and the integers are then coded with arithmetic coding or Rice-Golomb, which is lossless, before they go on the wire" width="820">

OpenSpyServer encodes the samples in two stages. The first stage rounds the samples to integers and is the only place
anything is lost; the second stage codes the integers without loss.

1. **Round to integers.** With `floor:N` (the default is `floor:6`), the server keeps a running spectrum of the band
   and takes a low percentile of it as the noise floor, so strong signals do not move it. The step is set N dB below the
   standard deviation of the noise. At `floor:6` the step is half of it, which raises the floor by 0.09 dB. A quiet
   band gets a small step and a noisy band a large one, so both cost about the same number of bits. With `bits:N` the
   step is fixed at N bits of full scale instead, whatever the band.
2. **Code the integers.** Each block is coded either as samples or as its Fourier transform, whichever comes out
   smaller. The transform wins whenever carriers and narrow signals stand well above the noise, because a strong signal
   then costs its bits in a few frequency bins rather than in every sample. The integers are then coded with Rice-Golomb
   coding or with arithmetic coding. Both give back exactly the same integers, so the choice changes only the number of
   bits.

<img src="docs/img/floor-vs-bits.svg" alt="Diagram comparing floor:N and bits:N on a quiet band and a noisy band: floor:N sets the step from the noise, so both bands lose 0.09 dB and cost about the same; bits:N uses one fixed step, which rounds weak signals away on the quiet band and spends bits coding noise on the noisy band" width="820">

The client undoes both stages and gets ordinary complex float samples.

| Coder                 | Lossy or lossless | In practice at `floor:6`  | In practice at `bits:16`  |
|-----------------------|-------------------|---------------------------|---------------------------|
| Rice-Golomb (`rice`)  | lossless          | about 6.5 bits per sample | about 21 bits per sample  |
| Arithmetic (`arith`)  | lossless          | about 6.3 bits per sample | about 21.5 bits per sample |

Raw 16-bit IQ is 32 bits per sample. Arithmetic coding comes out smaller when the integers are small, as they are with
the floor settings, and Rice-Golomb when they are large, as with `bits:16`. A client chooses its coder (`--coder` in
`oss-cli`). A server started with `--iq-default-coder arith` gives arithmetic coding to every client that can decode
it and has not chosen, and the other clients get Rice-Golomb. zstd and xz can also be wrapped around either coder
(`--iq-wraps`), but they save little or nothing on these integers, and xz is off by default.

## The OpenShannon protocol

Streaming raw complex baseband over Wi-Fi spends most of the link on quantization noise below the RF noise floor of
the band. OpenShannon replaces fixed 8-, 16-, or 32-bit sample formats with a protocol built around
noise-floor-tracking compression, exact sample accounting, and versioned capability negotiation.

The OpenShannon protocol provides four main benefits over uncompressed IQ streaming:

1. **Lower wire rate while keeping full dynamic range.** The server tracks the band's noise floor continuously, sets
   the quantization step relative to that floor (half of the noise standard deviation by default, which raises the
   floor by 0.09 dB), and codes each block, in either the time domain or the DFT domain, with Rice-Golomb or arithmetic coding. On a typical HF band
   this sends full-dynamic-range IQ in 5 to 7 bits per complex sample (9.8 Mbit/s at 1.475 MS/s) instead of 16, 32,
   or 64 bits, and removes the need to track digital gain manually as band conditions change.
2. **Sample-accurate timing, retunes, and drop accounting.** Every IQ block carries a 64-bit sample index, a UTC
   nanosecond arrival timestamp, and a settings epoch number. Retunes start a new epoch announced before its first
   block, so downstream DSP knows the exact sample boundary where center frequency, sample rate, or attenuation
   changed. When a link stall fills a client's buffer (5 s by default), the server sends a `Dropped` message with the
   first skipped sample index and count.
3. **Version and capability negotiation (OpenShannon v2).** Clients open with a `Hello` message advertising a
   supported version range (`proto_min`, `proto_max`) and a 64-bit capability bitmask (`caps`), while v1 clients
   opening with `Set` continue to work unchanged. The server replies in `Info` with the negotiated version and
   capability intersection. Negotiated v2 sessions add `Ping`/`Pong` probes and optional TLV extension headers in
   message byte 3, so future codecs or per-client channels can be introduced without breaking older parsers.
4. **Single-port multiplexing and local bridging.** One TCP port (default 5555) classifies each incoming connection
   from its opening bytes as OpenShannon, SpyServer, or HTTP. Existing SpyServer clients such as SDR# can connect
   directly, or connect over loopback through `oss-bridge` so the compressed OpenShannon stream crosses the Wi-Fi
   link while SDR# receives full-rate Float32 or Int16 IQ locally.

## Building from source

A build needs a C++20 compiler, CMake 3.16 or newer, and [libairspyhf](https://github.com/airspy/airspyhf) for the
Airspy HF+. It works on Linux, macOS and Windows. The libraries of the
[other radios](#airspy-r2-and-mini-rtl-sdr-sdrplay-rsp-and-adalm-pluto) are not needed for the build.

The zstd and xz wrappers for IQ blocks use the system's libzstd and liblzma, which CMake finds with pkg-config: on
Debian and Raspberry Pi OS install `pkg-config`, `libzstd-dev` and `liblzma-dev`, on macOS
`brew install pkg-config zstd xz`. A library that isn't found is left out, so Windows builds without them.
`-DOSS_WITH_ZSTD=` and `-DOSS_WITH_XZ=` take `AUTO` (the default), `ON` (stop if it is missing) or `OFF`.

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build -j
    ctest --test-dir build        # runs the server against a simulated radio; never touches a real one

`tests/run_all.sh` runs the same tests twice, on a normal build and on one that stops at any memory error. They include
attacks on the server from outside, such as floods of commands and damaged messages.

## Writing a client

A client needs six files: `include/oss/codec.h`, `include/oss/protocol.h`, `include/oss/arith.h`, `src/codec.cpp`,
`src/protocol.cpp` and `src/arith.cpp`. They depend only on the C++ standard library and build anywhere. To decode
blocks wrapped in zstd or xz, it also needs either `include/oss/packing.h` and `src/packing.cpp`, built with
`OSS_HAVE_ZSTD` or `OSS_HAVE_XZ` defined and linked with libzstd or liblzma, or its own `Wrapper` (see
`protocol.h`). `tools/oss-cli.cpp` is an example client; it also uses the packing files and the `oss::Client`
connection class (`include/oss/client.h`, `src/client.cpp` and `src/platform.cpp`).
[docs/PROTOCOL.md](docs/PROTOCOL.md) has the byte-level description for a client written in another language.

## Notes

* OpenSpyServer is an independent project and is not affiliated with Airspy. The SpyServer compatibility interface is a
  clean-room implementation of the protocol; no source code from any other project was used to construct it, and there
  may be errors in it.
* There is no password for listening and no encryption. Anyone who can reach the port can listen unless their address
  is banned, and the first client to connect that is allowed to tune controls the radio. If the port is opened to the
  internet, the web page should be on its own port (`--web-port`) and that port kept closed to the outside.
* On the Pi 3 B the server used about two thirds of one core at 768 kS/s and a little over one core at 1.475 MS/s.
* Supporting another radio means writing one class (`src/device.h`; `src/device_airspyhf.cpp` is the example).

## License

GNU Affero General Public License v3.0 only (`AGPL-3.0-only`). See [LICENSE](LICENSE).
