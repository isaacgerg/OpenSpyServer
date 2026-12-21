# Observed SpyServer wire format

This note records the SpyServer TCP wire format observed directly from a packet capture between SDR# v1.0.0.1921 and
stock `spyserver` v2.0.1922 on TCP port 5555 with an Airspy HF+. All multi-byte integers are little-endian.

## Client to server commands

Each command has an 8-byte header (`u32 cmd`, `u32 body_size`) followed by `body_size` bytes.

| `cmd` | Name | Body layout |
|------:|------|-------------|
| `0` | Hello | `u32 client_version` (`(major << 24) \| (minor << 16) \| rev`), UTF-8 client name |
| `1` | GetSetting | `u32 setting` |
| `2` | SetSetting | `u32 setting`, `u32 value` |
| `3` | Ping | 8-byte timestamp echoed in Pong |

### Observed `SetSetting` IDs

| `setting` | Observed values | Role |
|----------:|-----------------|------|
| `0` | `1` (IQ only), `5` (FFT + IQ) | Streaming mode |
| `1` | `0`, `1` | Streaming enabled |
| `2` | `0..8` | Gain index |
| `100` | `1` (Uint8), `2` (Int16), `3` (Int24), `4` (Float32) | IQ sample format |
| `101` | Hz | IQ subband frequency (or center frequency in Full IQ) |
| `102` | `0..7` | IQ decimation stage (`1 << stage`) |
| `103` | `-1` (`0xFFFFFFFF`) | IQ digital gain dB (`-1` = automatic) |
| `200` | `1` | FFT format (`1` = Uint8) |
| `201` | Hz | FFT center frequency |
| `203` | `0` | FFT dB offset |
| `204` | `140` | FFT dB range |
| `205` | `1024`, `1534` | FFT display width in pixels |
| `206` | `0` | FFT zoom / decimation |
| `207` | Hz | Device center frequency |

## Server to client messages

Each message has a 20-byte header (`u32 protocol_id`, `u32 packed_type`, `u32 stream_type`, `u32 sequence`,
`u32 body_size`) followed by `body_size` bytes. The low 16 bits of `packed_type` carry `msg_id`; for IQ messages the
high 16 bits carry the applied digital gain in dB (`gain_db`).

| `stream_type` | `msg_id` | Observed `body_size` | Contents |
|--------------:|---------:|----------------------|----------|
| `0` | `0` | `48` (12 × `u32`) | DeviceInfo: `device_type`, `serial`, `max_sample_rate`, `max_bandwidth`, `decimation_stages`, `gain_stages`, `max_gain_index`, `min_freq`, `max_freq`, `resolution`, `min_iq_decimation`, `forced_iq_format` |
| `0` | `1` | `40` (10 × `u32`) | ClientSync: `can_control`, `gain`, `device_center`, `iq_center`, `fft_center`, `min_iq_center`, `max_iq_center`, `min_fft_center`, `max_fft_center`, `flags` (`1`) |
| `0` | `2` | `8` | Pong echoing Ping payload |
| `1` | `100` | `2 × N` | Uint8 IQ pairs (auto `gain_db` in high 16 bits of `packed_type`) |
| `1` | `101` | `4 × N` | Int16 IQ pairs |
| `1` | `102` | `6 × N` | Packed 24-bit signed LE IQ pairs |
| `1` | `103` | `8 × N` | IEEE 754 Float32 IQ pairs |
| `4` | `301` | `display_pixels` | Uint8 FFT spectrum bins |
