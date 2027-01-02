# Switching between DVB-T and DVB-T2: the API

For programs that control a board: apps, scripts, the web pages. The transmitter and the receiver each
have their own standard, and each is switched on its own daemon.

| | Transmitter | Receiver |
|---|---|---|
| Port, HTTP / HTTPS | 8089 / 8489 | 8088 / 8488, or `/rx/...` on the transmitter's port |
| Read | `GET /api/tx/standard` | `GET /api/standard` |
| Switch | `POST /api/tx/standard` | `POST /api/standard` |
| Saved over a restart | yes; the bandwidth in DVB-T2 only | yes; the bandwidth in DVB-T2 only |

Neither call ever puts the transmitter on the air or arms it. Every call needs a paired device:
`Authorization: Bearer <token>`, as everywhere else in the API. A switch needs the operator or admin role.

DVB-T2 needs an FPGA bitstream that has it. Ask `t2_supported`; do not go by a firmware version.
Everything a board can do, in one call per daemon: `doc/dvbt_api_capabilities.md`.

## Limits

DVB-T2 is encoded and decoded by the board's processor. `t2_bandwidths_mhz` lists the channel widths that work, per
daemon, because receiving takes much more processor time than transmitting. Wider channels are refused.

- **Transmit: 1, 1.7 and 2 to 8 MHz.** Measured on both Zynq-7020 boards, share of one core: 16-QAM 2/3 takes
  21 to 25 % at 6 MHz, and the fastest mode, 256-QAM 5/6, 39 % at 6 MHz and 47 % at 8 MHz.
- **Receive: 1, 1.7 and 2 to 6 MHz**, with a limit on the mode. Every mode at 1 to 2 MHz, up to 16-QAM at 3 and 4 MHz,
  QPSK at 5 and 6 MHz. A faster mode than that is received with gaps: whole frames are left out, counted in
  `t2.frames_skipped` of the receiver's status.

Firmware up to v0.3.24-dvbt.10 does 1, 1.7 and 2 MHz only, in both directions. Go by the list.

After a restart a DVB-T transmitter is at 2 MHz and a DVB-T receiver at 6 MHz.

When the processor does not keep up, the board mutes itself (see "Why the transmitter stopped").

Receiver and transmitter share one sample clock. Both can run at the same time when:

- each is at 2 or 6 MHz or in a narrow channel (with a newer FPGA file also 1 MHz), in any combination, or
- both have the same bandwidth. At 1.7 MHz they also need the same standard, because DVB-T2 has its own
  sample rate there.

## Transmitter

### `GET /api/tx/standard`

```json
{"ok":true,"standard":"dvbt2","t2_supported":true,"standards":["dvbt","dvbt2"],
 "t2_bandwidths_mhz":[1,1.7,2,3,4,5,6,7,8],
 "t2_modulation":"QPSK","t2_rate":"2/3","t2_pp":0,"t2_frame_ms":64,"t2_ti":0,
 "modulation":"QPSK","fec_rate":"2/3","bw_mhz":2,"gi_str":"1/32",
 "muxrate_bps":1986945,"on_air":false}
```

- `t2_...` are the DVB-T2 settings; `modulation` and `fec_rate` are the DVB-T ones. Both sets are kept, and
  `standard` says which one is used. `bw_mhz` and `gi_str` apply to both.
- `muxrate_bps` is the transport stream rate of the standard in use.
- `t2_pp` 0 means that the pilot pattern follows the guard interval.
- `t2_ti` 1 interleaves over the whole T2 frame: a short burst of interference is spread over all of it.
  The delay stays the same, and receivers find it in the signalling. Where `t2_frame_ms` asks for more than
  524288 cells per frame (about 100 ms at 6 MHz), the frame is made shorter: commercial tuners cannot store more.

### `POST /api/tx/standard`

```json
{"standard":"dvbt2","t2_modulation":"QPSK","t2_rate":"2/3","bw_mhz":2}
```

| Field | Values | |
|---|---|---|
| `standard` | `dvbt`, `dvbt2`, `fmatv` ([FM ATV](#fm-atv)), `amatv` ([AM ATV](#am-atv)) | required |
| `t2_modulation` | `QPSK`, `16QAM`, `64QAM`, `256QAM` | optional |
| `t2_rate` | `1/2`, `3/5`, `2/3`, `3/4`, `4/5`, `5/6`; `1/3` and `2/5` send a T2-Lite signal | optional |
| `t2_pp` | 0 (automatic), 1 to 5, 7 | optional |
| `t2_frame_ms` | 10 to 250 | optional |
| `t2_ti` | 0 (off), 1 (on) | optional |
| `bw_mhz` | 1, 1.7, 2, 3 to 8, and the [narrow channels](#narrow-channels) | optional |

A field that is left out stays as it is. The reply is the one of `GET`. The whole request is checked first:
after an error nothing has changed.

When the saved bandwidth is wider than DVB-T2 allows, send `bw_mhz` with the switch.

If the transmitter is armed, the new standard is used the next time a stream keys it.

### `GET /api/tx/modes?standard=dvbt2&bw_mhz=2&gi_sel=0`

The modes of a standard and their exact net rates. `gi_sel` is 0 to 3 for 1/32, 1/16, 1/8, 1/4.
`t2_pp`, `t2_frame_ms` and `t2_ti` ask for another pilot pattern, frame length and time interleaving than the
saved ones, without saving them; `pp_setting`, `frame_ms` and `ti` in the reply say which ones the list is for. An older firmware answers for the saved ones.
Parameters that are left out take the current settings.

```json
{"ok":true,"standard":"dvbt2","bw_mhz":2,"gi_sel":0,"gi_str":"1/32","supported":true,
 "pp_setting":0,"frame_ms":64,"ti":0,"bandwidths_mhz":[1,1.7,2,3,4,5,6,7,8],"live":true,
 "modes":[
  {"modulation":"QPSK","rate":"2/3","muxrate_bps":1986945,"pp":4,"data_symbols":60,"fec_blocks":12},
  {"modulation":"16QAM","rate":"2/3","muxrate_bps":4139468,"pp":4,"data_symbols":60,"fec_blocks":25}
 ]}
```

(Shortened: the list has 24 modes.) The rate depends on the layout of the T2 frame, so take it from here
and do not compute it. `live` is false for a bandwidth the board refuses in DVB-T2.

### `POST /api/tx/start`

Takes `standard`, `t2_modulation`, `t2_rate`, `t2_pp`, `t2_frame_ms` and `t2_ti` next to its other fields.
**This call keys or arms the transmitter.**

Without `standard` the saved one is used: a program that does not send it transmits DVB-T2 when the
board was left in DVB-T2. Always send it.

Unlike `/api/tx/standard`, an invalid `t2_modulation` or `t2_rate` here is ignored and the saved value stays.

`/api/tx/status` has `standard`, `muxrate_bps` and
`"t2":{"supported","modulation","rate","pp","pp_setting","frame_ms","data_symbols","fec_blocks","ti"}`; `pp` is the pilot pattern in
use and `pp_setting` the setting (0 = automatic); `ti` is 1 with time
interleaving, 0 without. The receiver reports `t2.ti` in the same way.

## FM ATV

Analog television over FM. This section is about transmitting; see also [FM ATV reception](#fm-atv-reception).
How it is built and what was measured: [fm_atv_report.md](fm_atv_report.md).
A bitstream built with `DVBT_FM=1` has it (LibreSDR, PlutoSky R2, Fishball 7020). `standards` then contains `fmatv`, and `fm_supported` is true.

The input is the same as for the digital standards: a transport stream over UDP or TCP, RTMP, or a test card. The
board decodes it and the FPGA makes the composite signal, so the picture must fit: H.264 or MPEG-2 up to 720x480 in
NTSC and 720x576 in PAL, at most 5 Mbit/s. Another size is scaled to that, up to 414720 points (720 times 576) in both
line standards. A picture with more points is not transmitted.

These fields are optional in `POST /api/tx/standard` and `POST /api/tx/start`. They are saved, and one that is left out
stays as it is. `bw_mhz`, `gi_sel`, the modulation and the code rate have no effect in FM ATV and are kept.

| Field | Values | Default |
|---|---|---|
| `fm_line_standard` | `ntsc`, `pal` | `ntsc` |
| `fm_deviation_mhz` | 3 to 8, from sync tip to white | 8 |
| `fm_sound_mhz` | 0 (no sound), 4.5, 5.5, 6, 6.5, 7.02, 7.2 | 6.5 |
| `fm_sound_deviation_khz` | 10 to 100 | 50 |
| `fm_video_emphasis` | true: ITU-R F.405-1 pre-emphasis | false |
| `fm_polarity` | `normal` (white is the higher frequency), `inverted` | `normal` |

`GET /api/tx/standard` and `/api/tx/status` have them in `fm`:

```json
"fm":{"supported":true,"line_standard":"ntsc","deviation_mhz":8,"sound_mhz":6.5,"sound_deviation_khz":50,
 "video_emphasis":false,"polarity":"normal","width_mhz":16.4,"max_width":720,"max_height":480,
 "picture_width":720,"picture_height":480,"pictures":300,"repeated":0,"skipped":0,"missed_lines":0,"error":""}
```

- `width_mhz` is the width of the signal: 16.4 MHz with the defaults. Check it against the band plan.
- The sound carrier is 12 % of the video deviation. With a weaker one, strong colours make clicks in the sound.
- `error` is `picture_size` while the input is too large (`picture_width`, `picture_height`); it goes with the input.
- The board keys when the first pictures are decoded, about a second after the input starts. With pre-key, or started
  without an input, it sends colour bars.
- The signal has a constant level near full scale. The board lowers the attenuator setting by the difference, so
  `atten_db` and `iq_gain_db` give the same mean power as in DVB-T.
- In FM ATV and AM ATV, an `iq_gain_db` in `POST /api/tx/start` that is higher than the saved one holds until the stop and is
  not saved; a lower one is. `POST /api/tx/iq_gain` saves in both cases. In DVB-T and DVB-T2 every start saves it.
- The receiver does not work while FM ATV is on the air: both use one sample clock.

## AM ATV

Analog television as broadcast before digital: the picture amplitude modulated, negative (sync is the strongest), with an
FM sound carrier. This section is about transmitting; see also [AM ATV reception](#am-atv-reception). Newer bitstreams built
with `DVBT_FM=1` have it: `standards` then contains `amatv`, and `am_supported` is true. A board with FM ATV need not have it.

The input is that of FM ATV, with the same limits on the picture. These fields are optional in `POST /api/tx/standard` and
`POST /api/tx/start`, saved, and separate from those of FM ATV:

| Field | Values | Default |
|---|---|---|
| `am_line_standard` | `ntsc` (sound at 4.5 MHz, 25 kHz deviation), `pal` (5.5 MHz, 50 kHz) | `ntsc` |
| `am_sideband` | `vsb`: the lower sideband only up to about 1 MHz, as television has it. `dsb`: both | `vsb` |
| `am_sound` | true, false | true |

```json
"am":{"supported":true,"line_standard":"ntsc","sideband":"vsb","sound":true,"sound_mhz":4.5,"width_mhz":6,
 "max_width":720,"max_height":480,"picture_width":720,"picture_height":480,"pictures":300,"repeated":0,"skipped":0,"error":""}
```

- **`freq_mhz` is the picture carrier**, not the middle of the channel. With `vsb` the signal goes from 1.25 MHz below it to
  4.75 MHz above it (PAL 5.75). For NTSC in a 6 MHz channel, tune 1.25 MHz above its lower edge.
- `width_mhz` is 6 or 7 with `vsb`, 9.5 or 11.5 with `dsb`. Check it against the band plan.
- **The amplifier must be linear.** One in saturation, which is fine for FM, crushes the sync. `atten_db` and `iq_gain_db` give the
  sync tips the mean power of DVB-T at the same setting; colour peaks go about 2.5 dB higher.
- The sound carrier is 10 dB below the sync tips. The receiver does not work while AM ATV is on the air.

## Narrow channels

DVB-T and DVB-T2 in channels of 62.5 to 667 kHz, for amateur use. No television receiver takes these: both ends need this
firmware. The FPGA file must have them: `fpga.narrow` in `/api/tx/status`, and 0.333 in
`capabilities.bandwidths_mhz` in the receiver's `/api/status`. A board without them refuses these widths.
`t2_bandwidths_mhz` has them when DVB-T2 can use them on this board (firmware up to v0.3.24-dvbt.12: DVB-T only).

| `bw_mhz` | Channel | QPSK 1/2, guard interval 1/32 | 64-QAM 7/8, 1/32 |
|---|---|---|---|
| 0.0625 | 62.5 kHz | 47.1 kbit/s | 247 kbit/s |
| 0.125 | 125 kHz | 94.3 kbit/s | 495 kbit/s |
| 0.25 | 250 kHz | 188.5 kbit/s | 990 kbit/s |
| 0.333 | 333.3 kHz | 251.3 kbit/s | 1.32 Mbit/s |
| 0.5 | 500 kHz | 377.0 kbit/s | 1.98 Mbit/s |
| 0.667 | 666.7 kHz | 502.7 kbit/s | 2.64 Mbit/s |

- **Receiving 6 MHz at the same time:** the radio has one sample clock for both directions. All of these widths, 2 MHz
  and 6 MHz run on 6.857143 MHz, so the board receives 6 MHz while it transmits any of them. `fpga.duplex_mhz` in
  `/api/tx/status` lists the widths that do. 1 MHz is one of them, and 667 kHz exists, only with a newer FPGA file
  (`CAP_VER` bit 8 of the transmitter and bit 11 of the receiver); without it 1 MHz has a clock of its own, as 1.7, 3, 4,
  5, 7 and 8 MHz have, and receiving 6 MHz stops while it is on the air.
- **Tuned beside the channel:** up to 2 MHz the receiver sets the radio's LO 127 kHz or 0.7 of the width, whichever is
  more, above the channel, and the FPGA shifts the signal back (needs a newer FPGA file, receiver `CAP_VER` bit 10).
  What the radio does at its LO otherwise falls on the middle of the channel, which 256-QAM does not survive well. The
  API and the pages show the frequency of the channel. Only programs that read the radio itself see the other one:
  `out_altvoltage0_RX_LO_frequency`, MQTT `rx/frequency`, and the raw samples. Do not write that attribute while this
  receiver runs. The RF filter is wider with it, so a strong signal within some hundred kHz on that side can disturb;
  put `down` into `/boot/dvbt/rx_slide` to have the LO below the channel, or `off` to have it on the channel. It
  counts from the next tuning. 3 MHz and wider are always tuned in the middle.
- **Older firmware** (up to v0.3.24-dvbt.13) had 0.032, 0.064, 0.128 and 0.256 on another clock. They are refused now,
  and a board that still has them does not work with this one in those widths. Saved settings go to the nearest width.
- All DVB-T modulations, code rates and guard intervals can be set. See the release notes for the ones tested.
- **Input:** send a transport stream over UDP that fits the channel, with few PCR, PAT and SDT packets (ffmpeg:
  `-pcr_period 200 -pat_period 1 -sdt_period 5`; at 62.5 kHz `-pcr_period 500 -pat_period 2 -sdt_period 10`).
  The multiplexer can stay on: in a narrow channel it spaces its own packets out, with at most one PCR in 10
  packets and one PAT and PMT in 20. The webcam page does not offer these widths.
- **Delay:** a symbol lasts 2.8 ms at 667 kHz and 29.6 ms at 62.5 kHz, so locking takes longer in a narrower channel.
- **Frequency:** two boards are off from each other by some parts per million, which is more than a narrow channel
  forgives. The receiver looks up to 25 ppm to each side of the tuned frequency and remembers the last
  transmitter's offset (`/boot/dvbt/rx_offset`, in ppm), so it locks at once the next time. Any DVB-T
  lock teaches it, wide channels too: at 62.5 kHz, where the search takes from half a minute to some
  minutes, receive the other station once at 250 kHz or more first.
  DVB-T2 at 1 to 8 MHz begins its search at the same saved offset, and saves the one it finds.
  `/api/status` has `cfo_hz` (the signal's offset from the tuned frequency) and `lo_offset_hz` (how much of it the
  receiver took up by tuning).

In DVB-T2, with the frame the board makes by itself (`t2_frame_ms` 64) and guard interval 1/32:

| `bw_mhz` | QPSK 1/2 | Frame | Data symbols |
|---|---|---|---|
| 0.0625 | 35.7 kbit/s | 0.97 s | 24 |
| 0.125 | 71.3 kbit/s | 0.49 s | 24 |
| 0.25 | 143 kbit/s | 0.24 s | 24 |
| 0.333 | 179 kbit/s | 0.19 s | 26 |
| 0.5 | 269 kbit/s | 0.13 s | 26 |
| 0.667 | 359 kbit/s | 0.10 s | 26 |

- `t2_frame_ms` counts for a 1 MHz channel: a frame is made longer by as much as the channel is narrower, up to
  250 ms, and below 250 kHz up to 1 s at 62.5 kHz. EN 302 755 has no such channels and no such frames.
- The packets of a frame are sent and received together, so the delay is at least two frames: 2 s at 62.5 kHz.
- The receiver sees from the edge of the signal how far off the transmitter is, up to 900 carriers, and tunes to it.
  It does not have to receive a wide channel first.

## Receiver

### `GET /api/standard` and `POST /api/standard`

```json
{"standard":"dvbt2","bw_mhz":2}
```

`standard` is required, `bw_mhz` optional. Frequency, gain and RF input stay as they are, and the
receiver starts looking for the signal again. Both calls reply:

```json
{"ok":true,"standard":"dvbt2","t2_supported":true,"standards":["dvbt","dvbt2"],
 "t2_bandwidths_mhz":[0.0625,0.125,0.25,0.333,0.5,0.667,1,1.7,2,3,4,5,6],"bw_mhz":2}
```

### `POST /api/config`

Takes `standard` next to its other fields, and `bw_mhz` 1, 1.7, 2 and 3 to 8 (DVB-T2: up to 6), and the
[narrow channels](#narrow-channels). Without `standard` the current
one stays. Without a valid `bw_mhz` the bandwidth becomes 6 MHz in DVB-T and stays as it is in DVB-T2.

The frequency, bandwidth, RF input and gain are kept over a restart of the board (`/boot/dvbt/rx_tune.json`, written
about 3 s after the last change). Older firmware starts at 2400 MHz after every restart.

### FM ATV reception

A bitstream built with `DVBT_FM=1` has it. `standards` then contains `fmatv`, and `fm_supported` is true. NTSC and PAL,
colour and sound. The picture comes out as MPEG-2 (key pictures only, 4:3, progressive) with MP2 sound at 48 kHz, on the
same outputs as a DVB program: `/stream.ts` and the others. The board makes this stream itself, up to about 8 Mbit/s.

```json
{"standard":"fmatv","bw_mhz":17,"fm_line_standard":"auto","fm_sound_mhz":6.5}
```

The same fields work in `POST /api/config`, next to `freq_mhz`. All are optional; what is not named stays.

| Field | Values | Default |
|---|---|---|
| `bw_mhz` | 17: all of the signal. 10: a filter for weak signals, which cuts off sound above about 5 MHz | 17 |
| `fm_line_standard` | `auto`, `ntsc`, `pal` | `auto` |
| `fm_sound_mhz` | 0 (no sound), 4.5, 5.5, 6, 6.5, 7.02, 7.2 | 6.5 |
| `fm_sound_deviation_khz` | 10 to 100: the deviation that gives full volume | 50 |
| `fm_polarity` | `normal`, `inverted` | `normal` |
| `fm_picture_width` | 0 (480), 352, 480, 720. A Zynq 7020 cannot hold 720: it leaves pictures out. NTSC fills about 440 points | 0 |

- The deviation of the picture is measured, there is no setting for it.
- The stream keeps its width while it runs and is marked 4:3 at every width: show it by that, not by the pixel count.
- Clicks of the sound carrier are found and taken out. Below about 25 dB `snr_db` there are too many, and the sound gets noisy.
- `fm` in both replies and in `GET /api/status` has these settings (without `fm_`) and what is received: `line_locked`,
  `locked`, `received_standard`, `colour`, `width`, `height`, `cfo_hz`, `deviation_mhz`, `snr_db` (white over noise),
  `pictures`, `pictures_left_out`, `losses`, `decoder_cpu_pct`, `encoder_cpu_pct` and `note` (a sentence for the user, or
  empty). Received when `ts_locked` and `fm.locked` are both true. `locks` follows: `gi` is lines found, `eq` and `tps`
  are pictures found.
- The radio runs at 30.72 MS/s. While this board transmits DVB, FM ATV cannot be received, and the other way round: 409
  `tx_active`, or `fm.note` when the transmitter starts later. FM ATV reception also pauses while this board transmits FM ATV:
  the transmitter needs the processor. `fm.note` says so, and reception goes on by itself afterwards.
- The settings are kept over a restart. After FM ATV, `{"standard":"dvbt"}` without `bw_mhz` gives the DVB width of before.
- Automatic reception does not look for FM ATV, and the program is not passed on to the repeater output or `/api/forward`.

### AM ATV reception

`standards` contains `amatv`, and `am_supported` is true, when the bitstream has it. The stream is as in FM ATV.

```json
{"standard":"amatv","am_line_standard":"ntsc"}
```

The same fields work in `POST /api/config`, next to `freq_mhz`, which is the picture carrier. The receiver follows a carrier
up to 60 kHz beside it. All fields are optional and saved.

| Field | Values | Default |
|---|---|---|
| `am_line_standard` | `ntsc`, `pal`. It is not found by itself: the sound carrier and the filters depend on it | `ntsc` |
| `am_sound` | true, false | true |
| `am_picture_width` | 0 (480), 352, 480, 720, as in FM ATV | 0 |

- There is one filter width: `bw_mhz` is 9 in the replies, and ignored in requests.
- `am` in both replies and in `GET /api/status` has these settings and what is received, with the names of `fm`; there is no
  `cfo_hz` and no `deviation_mhz`. Received when `ts_locked` and `am.locked` are both true.
- The status shows the picture carrier in `freq_hz`. The radio itself is tuned 2.75 MHz above it (`lo_offset_hz`).
- AM needs a stronger signal than FM for the same picture: noise is visible below about 40 dB carrier to noise.
- The radio runs at 15.36 MS/s. What the FM ATV section says about transmitting at the same time holds here too, with `am.note`.

### Automatic reception

`POST /api/config` with `"auto":true` and `freq_mhz` (also `rf_port`, `gain_mode`, `gain_db`): the receiver measures the
width of the signal on that frequency, tries DVB-T and DVB-T2 with it and stays where packets arrive. `bw_mhz` and
`standard` are not used then. When the signal is gone for some seconds it looks again. The setting is kept over a
restart (`/boot/dvbt/rx_auto`).

- A request with `bw_mhz` or `standard`, or with `"auto":false`, ends it, so older programs work as before. One with
  only a frequency leaves it on and starts the search there.
- `auto` in `GET /api/status`: `supported`, `enabled`, `state` (`off`, `searching`, `trying`, `locked`), `bw_mhz` and
  `standard` being tried or received, `width_khz`, `offset_hz` and `level_db` as measured, and the counters `looks`,
  `tries` and `locks`. Older firmware has no `auto`: treat it as not supported.
- While it searches, the `bw_mhz` of the status is that of the search, not of a signal.
- The signal must be within 25 ppm of the frequency and stand out by about 4 dB.
- 7 and 8 MHz are found only while this board does not transmit: they need another sample clock.
- 409 `auto_unsupported`: this receiver cannot do it.

### `GET /api/status`

- `standard`, and `bw_mhz`, the channel width. Use `bw_mhz`. Do not derive the width from `fs_hz`: at 1 to 2 MHz
  the radio runs at three times the rate (`fpga.decim3`).
- `t2`: `supported`, `active`, `locked`, `modulation`, `rate`, `gi`, `pp`, `rotated`, `mer_db`,
  `frame_sync`, `frames`, `frames_bad`, `frames_broken`, `frames_skipped`, `blocks`, `bad_blocks`, `ldpc_iterations` and more.
  `modulation` and `rate` are empty while not locked. `mer_db` is -99 without a reading.
- In DVB-T2 `tps` and `decoder` do not describe the signal. `locks` and `fpga.gi_locked` / `fpga.eq_locked` follow the
  DVB-T2 receiver (frames found, L1 read), so that a program that only knows DVB-T sees the lock. A DVB-T2
  signal is received when `ts_locked` and `t2.locked` are both true.
- `t2.frames_skipped` going up while locked means that the mode is too fast for the processor: the decoder is
  busy and whole frames are left out. `t2.frames_broken` counts frames with symbols missing.

## Errors

`{"ok":false,"code":"...","error":"..."}`. `error` is a sentence for the user.

| HTTP | `code` | Where | Meaning |
|---|---|---|---|
| 400 | `bad_standard` | all | `standard` is missing (in the two switch calls) or unknown |
| 400 | `bad_mode` | `/api/tx/standard`; `/api/tx/start` for FM and AM ATV | a DVB-T2, FM ATV or AM ATV setting or `bw_mhz` is not valid |
| 400 | `bad_bandwidth` | `/api/standard` | `bw_mhz` is not 1 to 8 (FM ATV: not 17 or 10) |
| 400 | `bad_fm_setting`, `bad_am_setting` | receiver | an `fm_` or `am_` field is not valid |
| 401 | | all | not paired (`auth_required`) |
| 403 | | all | the role is too low; on the receiver also `"net_lock":true`: only admins may change it during a net |
| 423 | `control_claimed` | all that change something | another controller holds the board and the board enforces it (`doc/dvbt_repeater_dev.md`, "Control claim"); not the default |
| 409 | `t2_unsupported` | all | the bitstream has no DVB-T2 |
| 409 | `fm_unsupported`, `am_unsupported` | all | the bitstream has no FM ATV, or no AM ATV |
| 409 | `t2_bandwidth` | all | too wide for DVB-T2; `t2_bandwidths_mhz` lists what works |
| 409 | `on_air` | `/api/tx/standard` | on the air, or about to be: stop transmitting first |
| 409 | `inhibited` | `/api/tx/start` | TX INHIBIT is on: nothing was started. An admin must clear it first (older firmware answers 200 with `"ok":true` here, so also check `inhibit` in the reply) |
| 409 | `tx_active` | receiver | the transmitter is on the air and this bandwidth needs another sample clock |
| 500 | `radio` | receiver | the radio did not take the sample rate |

401 and 403 have no `code`.

**Older firmware** answers 404 to the two switch calls. Treat such a board as DVB-T only.

## Stopping the transmitter

`POST /api/tx/stop` with `{}`, on the transmitter's port: 8089 for HTTP, 8489 for HTTPS. It needs the operator or admin
role, and works while another controller holds the board.

It mutes the transmitter at once and ends netmode and a pre-key. The board stays armed for the network input, also after
a test card. **The input that is running does not key it again:** `stop_hold` in `GET /api/tx/status` is `true` until

- the input has paused for `latency.unkey_idle_ms` (2000 by default), or its TCP or RTMP connection has closed. A remote
  receiver that may key counts as input too. The next input then keys the transmitter;
- `POST /api/tx/start` or netmode, which transmit with the running input;
- TX INHIBIT is set. Clearing it has no hold: a running input keys the transmitter right away.

So late packets of an encoder that is still closing do not put the board back on the air. With nothing running, a stop
holds nothing, and `stop_hold` stays `false`.

The reply is the one of `GET /api/tx/status`, made before the transmission has been closed: it can still have
`"on_air":true` and an old `unkey_reason`. `stop_hold` is already right in it. Read the status again a moment later:

| Field | In the reply to the stop | 0.3 s later | After the input has ended |
|---|---|---|---|
| `on_air` | `true` | `false` | `false` |
| `stop_hold` | `true` | `true` | `false` |
| `armed` | `false` | `true` | `true` |
| `session.unkey_reason` | empty | `stop` | `stop` |

- **`armed` is `true` during the hold.** To know whether an input would key the board, check that `armed` is `true` and
  `stop_hold` is `false`.
- A second stop does no harm: the hold goes on, and `unkey_reason` stays `stop`. The 2 s without input count again from it.
- While TX INHIBIT is on, or the board is disarmed for other SDR programs, a stop changes nothing on the air. `stop_hold` is
  `false`, and the reply still has `"ok":true`.
- The field is named `stop_hold`. There is no `stopping`. Firmware up to v0.3.24-dvbt.11 has no hold and no such field: there,
  end the input before the stop, or it can key the board again.

## Why the transmitter stopped

`session.unkey_reason` in `/api/tx/status` (also `latency.unkey_reason`):

| Value | Meaning |
|---|---|
| `underrun` | the processor could not make the signal fast enough; the board muted itself. Choose a lower modulation or a narrower channel |
| `stall` | the signal stopped inside the board. The board mutes and starts again by itself; after more than 3 stops in 60 s it stays off. `fpga.stalls` counts the stops |
| `deadman` | the controlling program was not heard for `safety.deadman_sec` |
| `tot` | the time limit `safety.max_tx_sec` was reached |
| `eof`, `idle` | the video stream ended or paused |
| `stop`, `inhibit`, `disarm`, `dma_error` | as named |
| `restart` | keyed again at once with other settings: a new mode, or the multiplexer switched on or off. The board itself did not restart |
| `no_freq` | no valid transmit frequency is set |
| `none` | the board has not transmitted since it started |

While the board is on the air, `session.unkey_reason` is empty and `latency.unkey_reason` still has the reason of the
transmission before. A normal stop is `stop`, never `restart`.

The built-in test card and `file:/boot/dvbt/test_*.ts` are played at the speed they were made for. If the card does not
fit the mode, the board takes the largest `<name>_<kbit/s>k.ts` next to it that fits. If there is none, it does not
transmit and the status message says what is needed (with the multiplexer on, the card is left out instead).

`GET /api/tx/cards` lists the `test_*.ts` files on the SD card: `cards[]` with `name`, `source` (for `/api/tx/start`) and
`codec` (`h264`, `hevc`, ...). `tools/make_testcards.py` makes them, with `--codec hevc` as H.265. Receivers without an
H.265 decoder, such as the HiDes HV-120, show no picture for an `hevc` card.

An encoder that sends more than `muxrate_bps` does not stop the transmitter, but packets are dropped and the
picture breaks up.

## Test

`app/dvbt/test/tx_keying.sh` runs the transmit daemon on a PC, with a pipe in place of the radio: a stop while the input
goes on, and RTMP publishers that change between H.264 and H.265.

`app/dvbt/test/tx_cal_mode.sh` (in `make test`) and `app/dvbt/test/tx_off_bursts.py` (two boards) check that a board that is off
the air sends nothing while its receiver searches, see [tx_calibration_bursts.md](tx_calibration_bursts.md).

`app/dvbt/test/fm_tx.sh` does the same for FM and AM ATV, and `app/dvbt/test/fm_src.sh` checks its picture decoder with ffmpeg.
`app/dvbt/test/fm_rx.sh` checks FM and AM ATV reception: the decoder with noise and other faults, and the receive daemon.

`app/dvbt/test/api_standard.sh` runs both daemons on a PC with a file in place of the FPGA registers.


`app/dvbt/test/air_bench.py <board> --freq <MHz>` is the test on a real board, and it transmits: the board's transmitter
into its own receiver at low level, 30 s each in DVB-T QPSK 2/3 and DVB-T2 QPSK 2/3 (also at guard interval 1/16), 16QAM 2/3 and 64QAM 3/5, and with
sound only in DVB-T at 333, 125 and 62.5 kHz and DVB-T2 at 333 kHz. A mode passes when the receiver stays locked with no
lost packet and the board is back on its own settings, both standards included, and when the received stream has sound and
picture without a gap, ahead of the PCR, with the tone of that mode from start to end. `app/dvbt/test/ts_check.py` is that
last part; it also looks into a recording of your own, and `app/dvbt/test/ts_check.sh` tests it. `--capture` runs a recording with a second receiver while the board is on the air.