# DVB-T repeater: developer notes and API

User guide: [dvbt_repeater.md](dvbt_repeater.md).

## Architecture

```
 RF in -> dvbt_rx_daemon (:8088) --POST /api/repeat, while TS-locked--> UDP 127.0.0.1:5000 (7 x 188 B)
                                                                              |
 aux endpoint (UDP/RTP :aux_port)  --+                                        v
 test card /usr/share/dvbt/aux_testcard.ts --+--> mux aux input      dvbt_tx_daemon ring -> mux source 0
                                                        \                    /
                                                         dvbt_mux.h mux_next() (CBR slot clock)
                                                                   |
                                                       PAT/PMT/SDT/NIT/EIT/TDT + media -> FEC -> RF
```

| File | Role |
|---|---|
| `app/dvbt/src/dvbt_mux.h` | Multiplexer. Source 0 = the repeater input (service 1); sources 1..3 = further services (UDP, or a remote receiver's feed, see "Remote receivers (feeds) and the output stream"); `Mux.aux` = the aux input merged into service 1; layout policy, PSI, clock mapping. |
| `app/dvbt/src/dvbt_aux.h` | Aux input helpers: test card loader / looper (`AuxCard`), RTP header strip. |
| `app/dvbt/src/dvbt_tx_daemon.c` | `mux_aux_ingest_thread`, config keys and persistence, netmode, `/api/repeater/*`. |
| `app/dvbt/web/repeater.html` | Repeater page (Operating Mode and Service & Auxiliary Stream cards). Embedded by `Dashboard/dvbt.jsx` (DvbtRepeaterPage). |
| `app/dvbt/assets/aux_testcard.ts` | Test card asset, installed by `package/dvbt/dvbt.mk` as `/usr/share/dvbt/aux_testcard.ts`. |
| `app/dvbt/assets/aux_testcard_hevc.ts` | The same card as H.265, installed as `/usr/share/dvbt/aux_testcard_hevc.ts`. |

Everything here needs mux mode (`/api/mux/config` `enabled`), which the
repeater page turns on at Start. The aux input is ignored while mux mode is
off.

## Output standard: DVB-T or DVB-T2

The receive side takes DVB-T or DVB-T2 (`standard` of the receiver's
`POST /api/config`, DVB-T2 up to 6 MHz wide, decoded in software). The transmit
side sends DVB-T or, on an FPGA image whose TX core has the symbol mode
(`CAP_VER` bit 6, `fpga/dvbt/docs/t2_symbol_mode.md`), DVB-T2: one PLP, 2K,
16200-bit FEC frames. All four combinations of input and output have run over the
air ([results](dvbt2/verified_results.md)).

The repeater page keys the transmitter with `POST /api/tx/start`, as the
Transmitter page does. The DVB-T2 fields of that request:

| Field | Values | Meaning |
|---|---|---|
| `standard` | `"dvbt"`, `"dvbt2"` | transmission standard. Absent: unchanged (the camera page never sends it) |
| `t2_modulation` | `"QPSK"`, `"16QAM"`, `"64QAM"`, `"256QAM"` | PLP constellation |
| `t2_rate` | `"1/2"`, `"3/5"`, `"2/3"`, `"3/4"`, `"4/5"`, `"5/6"`, and `"1/3"`, `"2/5"` | LDPC code rate; the last two send a T2-Lite signal |
| `t2_pp` | 0..5, 7 | pilot pattern; 0 = by guard interval (PP4, PP4, PP2, PP1) |
| `t2_frame_ms` | 10..250 | T2 frame duration aimed at (default 64) |
| `t2_ti` | 0, 1 | time interleaving over the T2 frame (default 0) |

Bandwidth (`bw_mhz`) and guard interval (`gi_sel`) are shared with DVB-T;
`modulation` and `fec_rate` are the DVB-T settings and are kept but not used
while the standard is DVB-T2. A value that is absent or not valid leaves the
setting as it was. The settings are saved with the RF preferences
(`tx_rf.json`). Without the FPGA mode the settings are taken, but the key-up
is refused with a status message.

`GET /api/tx/status` has `standard` and a `t2` object (`supported`,
`modulation`, `rate`, `pp`, `frame_ms`, `data_symbols`, `fec_blocks`);
`muxrate_bps` is the rate of the standard in use; `session.standard` says
which standard a transmission used, and its `modulation` / `fec_rate` are then
the T2 constellation and LDPC rate. The access log entry `TX_START` names
"DVB-T2" with the T2 mode. TX presets (`/api/presets`) carry `standard` and,
for DVB-T2, `t2_modulation` and `t2_rate`; a stored preset without `standard`
is a DVB-T preset.

`GET /api/tx/modes?standard=dvbt2&bw_mhz=6&gi_sel=0` (any paired device) lists
the modes of a standard at a bandwidth and guard interval with their
transport stream rates; parameters left out take the current settings:

```json
{"ok":true,"standard":"dvbt2","bw_mhz":6,"gi_sel":0,"gi_str":"1/32","supported":false,
 "pp_setting":0,"frame_ms":64,
 "modes":[{"modulation":"QPSK","rate":"1/2","muxrate_bps":4253211,"pp":4,"data_symbols":198,"fec_blocks":39},
          {"modulation":"64QAM","rate":"3/4","muxrate_bps":21714202,"pp":4,"data_symbols":198,"fec_blocks":119}]}
```

(24 modes in DVB-T2; in DVB-T 15 modes, each `{"modulation","rate",
"muxrate_bps","available"}`.) `supported` is whether this FPGA image can
transmit the standard. The DVB-T2 rate depends on the frame layout, so the
repeater and Transmitter pages take it from here instead of computing it.

Rate adaptation between a DVB-T input and a DVB-T2 output is the
multiplexer's, unchanged: the received program is queued per source, and
`mux_next()` fills one output packet per slot of a constant-rate slot clock
running at `muxrate_bps`, which in DVB-T2 is exactly what one T2 frame
carries over what it lasts. Slots the program does not use are null packets;
the PCRs are restamped on the output clock; an input larger than the output
is cut and counted as described under "Output overload". In DVB-T2 the NIT
carries the T2_delivery_system_descriptor (EN 300 468 clause 6.4.6.3: SISO,
2K, bandwidth, guard interval, plp_id, T2_system_id, one cell with the
centre frequency) instead of the terrestrial one, with the values of the L1
signalling, and the NIT's network_id is the L1 NETWORK_ID. Without mux mode
the daemon makes no NIT in either standard (it only rewrites the SDT).

## PID policy and PSI

Service 1 (SID 435, PMT 0x640) is built from source 0 (the received program)
plus the aux input. Per output slot `mux_next()` evaluates the layout
(`mux_aux_layout()`):

- `lay_main`: source 0 is running (a packet within 2 s) and has a parsed PMT.
- `lay_main_video`: ... and one of its streams is video (it always maps to 0x641).
- `lay_aux`: the aux input is enabled, running and has a parsed PMT.
- clock owner: source 0 if `lay_main`, else the aux input if `lay_aux`.

| Stream | Output PID |
|---|---|
| source 0 first video | 0x641 |
| source 0 audio | 0x642, then 0x646, 0x647, 0x648 while the aux input is enabled (0x644, 0x645 otherwise used by source 0's 2nd/3rd audio) |
| source 0 WW7T data | 0x643 |
| source 0 other streams | 0x649..0x64E; PCR-only 0x64F |
| aux first video | 0x641 if `!lay_main_video`, else 0x644 |
| aux first audio | 0x645 |
| aux PCR-only (aux owns clock, PCR not on an ES) | 0x64E |
| other aux streams | dropped |

PMT of service 1: source 0 streams (omitted while `lay_aux && !lay_main`, so a
stale input map never collides with the aux video on 0x641), then aux video
and aux audio, then the WW7T data entry. The input video therefore stays the
first video listed. PCR PID = source 0's while it owns the clock, else the aux
input's.

Any layout change, aux ES-map change or source ES-map change triggers an
immediate PAT/PMT and holds all media (`pend_remap`) until that PMT is out;
the version number is bumped by the existing content signature
(`mux_version()`), so receivers see a new PMT version on every change. SDT
running status of service 1 is "running" while the aux input is on air even
without input. The SDT service / provider name come from `s0_name` /
`s0_provider` (`service_name` / `provider_name` in the repeater API).

### One program, one clock

Source 0 and the aux input have independent clocks; both are recovered
against the board's monotonic clock (`mux_cs_sample()`, model
`t = cs_off + cs_k * pcr_ns`). While source 0 owns the clock, every aux PES
header has its PTS/DTS mapped into source 0's time base
(`mux_map_ts90()`: unwrap around the aux's last PCR, aux model -> board time ->
inverse of source 0's model), and a PCR carried in an aux packet is re-stamped
on source 0's clock (or stripped before source 0's clock is known). Aux PES
starts are dropped until both clocks are locked (`unmapped_drops`). The
decoder buffer delay of the aux streams is preserved: PTS minus PCR is the
same as in the aux input. When the clock owner changes, the new owner's next
PCR carries `discontinuity_indicator`.

### Scheduling

The aux input is never priority: source 0 (priority) is served first, the
aux input gets the slots it leaves free (oldest-arrival order with the other
non-priority sources) and is shed first on overload (queue expiry 1.5 s).
`aux_cap_kbps` > 0 adds a token-bucket cap.

### Default audio

Receivers (HiDes IT9070 IRDs) play the first audio stream listed in the PMT.
For the default service the PMT audio order is: `default_audio` (an index
among source 0's audio streams) moved first, then `default_audio_pid`
(an output PID, e.g. 0x645) moved first if it is an audio stream of the
service right now. The WW7T directory (table 0xFD on 0x643) lists the audio
in source order and names the first audio of that PMT order as its default
audio PID. Both are `mux_out_default_audio()`.

## Test card asset

`app/dvbt/assets/aux_testcard.ts` (99 640 bytes): 720x480 29.97 fps H.264
Main@3.0 SMPTE colour bars, 120 frames (4.004 s), IDR every 60 frames
(2 s), no B-frames, no audio; CBR TS at 200 kbps with null padding (the mux
drops the nulls: ~125 kbps of video plus the file's own tables, which the mux
also drops). Generated with ffmpeg 6.1.1 (Ubuntu, WSL):

```
ffmpeg -f lavfi -i "smptebars=size=720x480:rate=30000/1001" -frames:v 120 -an \
  -c:v libx264 -preset veryslow -tune stillimage -profile:v main -level:v 3.0 -pix_fmt yuv420p \
  -x264-params "keyint=60:min-keyint=60:scenecut=0:bframes=0:nal-hrd=cbr:force-cfr=1" \
  -b:v 60k -maxrate 60k -bufsize 240k \
  -f mpegts -muxrate 200k -pcr_period 30 -muxdelay 0.5 \
  -mpegts_service_id 1 -mpegts_pmt_start_pid 0x100 -mpegts_start_pid 0x101 \
  -metadata service_name="AUX TEST" -metadata service_provider=TEZUKA aux_testcard.ts
```

`aux_testcard_hevc.ts` (99 452 bytes) is the same picture as H.265 Main, made by
`tools/make_testcards.py --codec hevc --aux`. `aux_testcard_codec` picks the one
that is played.

An operator can drop another card at `/boot/dvbt/aux_testcard.ts` (SD card), or
`aux_testcard_hevc.ts` for H.265;
it is used instead of the installed one (max 4 MB, needs PCRs; looping is
seamless when its video PTS span plus one frame equals its length).

Looping (`aux_card_load()` / `aux_card_pump()`): packet times come from the
file's PCRs (linear between PCRs, extrapolated at both ends); the loop length is
the video PTS span plus one frame (whole 90 kHz ticks). Loop k is pushed at
`t0 + (k * period + t_pkt)` and has `k * period` added to its PCR, PTS and DTS;
continuity counters run on across the loop point. Null packets are dropped at
load. The arrival time given to the mux is the ideal send time, so the clock
recovery sees a perfectly regular source.

## Aux ingest thread

`mux_aux_ingest_thread()` (TX daemon) runs while mux mode and `aux_enabled`
are on:

- binds UDP `aux_port` (INADDR_ANY, joins `aux_group` if set); a datagram is
  raw TS (starts with 0x47) or RTP v2 (12-byte header + CSRCs + extension
  skipped);
- the first endpoint datagram switches the aux input to `origin = endpoint`
  (`mux_aux_restart()`: queue, PSI and clock of the old stream forgotten);
- after 1 s without endpoint data it switches to the test card (if
  `aux_testcard`), else the aux input goes idle (`origin = ""`) and leaves the
  PMT once its 2 s running window passes.

## Operating mode and timers

State in `TxDaemon` (not persisted; the daemon starts in repeater mode):
`netmode`, `netmode_t0`, `netmode_last_call`, `netmode_until`,
`netmode_by`, `netmode_end`, plus `tot_ref_t`.

- Repeater mode: unchanged auto-key logic (keyed while the network input
  receives packets, unkeyed after `unkey_idle_ms`, 2 s).
- Netmode: `should_key = 1` in the TX loop regardless of input (with
  `want_run`, auto-key, a valid frequency); in mux mode the multiplexer fills
  the channel with tables, aux/test card and nulls.
- Every `POST /api/repeater/mode {"mode":"net"}` sets
  `netmode_until = now + NETMODE_HOLD_SEC` (4200 s = 1 h 10 min) and counts as
  a control heartbeat. The TX loop checks `now >= netmode_until` every
  iteration and then calls `netmode_leave_locked(d, "expired")`: back to
  repeater mode.
- Effective timers: `tx_eff_deadman_sec_locked()` and
  `tx_eff_tot_sec_locked()` return the configured value raised to
  `NETMODE_SAFETY_SEC` (5400 s) while in netmode (0 = off stays off). The
  configured `deadman_sec` / `max_tx_sec` are never written, so "restore the
  previous value" is automatic. The TOT counts from the later of key-up and
  `tot_ref_t`, and every netmode call sets `tot_ref_t = now` (as it refreshes
  the heartbeat): netmode ends at most 4200 s after the last call, so the
  5400 s TOT and deadman never trip inside netmode; they remain the backstop
  if the netmode timer itself failed.
- Leaving netmode (`expired`, `api`, `stop`, `inhibit`, `safety`) sets
  `tot_ref_t = now` and, if a heartbeat was ever seen, `last_ctrl_hb_ts = now`:
  the repeater-mode TOT and deadman restart from that moment. Access log
  events: `NETMODE_ON`, `NETMODE_RENEW`, `NETMODE_OFF`, `NETMODE_END`.
- `/api/tx/stop`, inhibit, SDR disarm and safety trips end netmode.

### Repeater input as the deadman heartbeat

`net_ingest_thread()` reads the UDP input (:5000) with `recvfrom()`. A
datagram whose source address is 127.0.0.1 is the local receiver's repeat
feed: `dvbt_rx_daemon` sends there only while `/api/repeat` is on and it is
TS-locked. On the first non-null TS packet (PID != 0x1FFF) from that source
in a wake-up of the UDP path, before that wake-up pushes anything into the
ring, the thread takes `d->lock` and sets `rpt_last_rx_ts = now` and, if
`ctrl_hb_required`, `last_ctrl_hb_ts = now`. The received signal refreshes the
same heartbeat that `/api/tx/heartbeat`, WS pings and netmode calls refresh;
refreshing before the push guarantees the key-up those packets trigger sees a
fresh heartbeat.

`tx_safety_check_locked()` counts the deadman only while `on_air`. Armed
standby (muted, LO off) radiates nothing, so it never disarms an unattended
repeater waiting for a signal. Any other source that keys up after a long
standby with no controller has a stale `last_ctrl_hb_ts` and trips on the
first check after key-up, as it would have tripped in standby before this
change.

- Only the loopback UDP feed counts. Remote UDP/TCP senders, the local RTMP
  remuxer (TCP) and the aux endpoint (:5010, separate thread) do not, so a
  stream from the network still needs a live controller.
- Null packets are not counted, so a feed of padding alone cannot hold the
  deadman.
- The TOT is not affected: it still limits each continuous key-up.
- After the signal goes away the transmitter unkeys after `unkey_idle_ms`
  and stays armed in standby indefinitely; the deadman does not run there.
  A deadman trip (`safety_tripped = 1`, access log `TX_DEADMAN_MUTE`) now
  only happens on the air.
- Status: `GET /api/repeater/status` `safety.rx_input_age_s` (seconds since
  the last repeater input packet, -1 = none yet) and `safety.hb_age_s`
  (seconds since the last heartbeat of any kind, -1 = no heartbeat required).

## API

All on `dvbt_tx_daemon` (:8089, or the single-port proxy), JSON, behind
pairing (401 `{"ok":false,"auth_required":true}` without a token: send
`Authorization: Bearer <token>` or the `dvbt_auth` cookie). POST endpoints
need the operator or admin role (403 otherwise), like `/api/repeat` and
`/api/tx/*`. Error replies are `{"ok":false,"error":"..."}`.

### GET /api/repeater/config

Any paired device.

```json
{"ok":true,"service_name":"WW7ATS RPT","provider_name":"WWATS","service_name_on_air":"WW7ATS RPT",
 "aux_enabled":true,"aux_port":5010,"aux_group":"","aux_testcard":true,"aux_testcard_codec":"h264","aux_lang":"eng",
 "aux_label":"AllStar","aux_cap_kbps":0,"default_audio_pid":0,"mux_enabled":true}
```

### POST /api/repeater/config

Operator or admin. Merges only the keys given; persisted in
`/boot/dvbt/mux.json` (or `/tmp/dvbt_mux.json` without SD). Reply: as GET.
Access log `REPEATER_CONFIG`.

| Key | Type | Rule |
|---|---|---|
| `service_name` | string | service 1 name in the SDT / directory; up to 32 chars; "" = callsign, followed by the device name when the owner has set one on the Dashboard |
| `provider_name` | string | up to 32 chars; "" (or the old default "TEZUKA") = the device name the owner has set, else "TEZUKA" |
| `aux_enabled` | bool | aux input on / off |
| `aux_port` | int | 0 (no endpoint) or 1024..65535, not 5000 |
| `aux_group` | string | "" or an IPv4 multicast address |
| `aux_testcard` | bool | test card while the endpoint is silent |
| `aux_testcard_codec` | string | `h264` (default) or `hevc`; receivers without an H.265 decoder show no picture for `hevc` |
| `aux_lang` | string | ISO 639 code of the aux audio (3 letters; "" = keep the stream's) |
| `aux_label` | string | directory label of the aux audio, up to 12 chars |
| `aux_cap_kbps` | int | 0 (no cap) .. 20000 |
| `default_audio_pid` | int or string | 0 (automatic) or 0x20..0x1FFE; `1605`, `"1605"` or `"0x645"` |

Invalid values are ignored (the key keeps its value). The same `aux_*` and
`default_audio_pid` keys are accepted by `POST /api/mux/config` (admin) and
returned by `GET /api/mux/config`.

### POST /api/repeater/default_audio

Operator or admin. Body `{"pid": 1605}` (or `"0x645"`, `0` = automatic).
Sets `default_audio_pid` (persisted); the next PMT (within 100 ms) lists that
audio first and the WW7T directory names it. Reply: as GET
/api/repeater/config. 400 if `pid` is missing or out of range. Access log
`REPEATER_AUDIO`.

### POST /api/repeater/mode

Operator or admin. Body `{"mode":"net"}` or `{"mode":"repeater"}`.

- `net`: needs the transmitter armed in auto-key on a network source (not a
  file), not inhibited / disarmed, with a TX frequency set; else 409. Enters
  netmode, or renews it: either way netmode now ends 4200 s (1 h 10 min) from
  this call unless renewed again. Counts as a heartbeat and restarts the TOT.
- `repeater`: leaves netmode (no-op if not in it).
- anything else: 400.

Reply: the GET /api/repeater/status object.

### GET /api/repeater/status

Any paired device.

```json
{"ok":true,"mode":"net","armed":true,"on_air":true,"mux_enabled":true,
 "input_standard":"dvbt",
 "output":{"standard":"dvbt2","modulation":"64QAM","rate":"3/4","gi":"1/32","bw_mhz":6,
           "muxrate_bps":21714202,"t2_supported":true},
 "netmode":{"active":true,"hold_s":4200,"remaining_s":4130,"since_s":70,"since_last_call_s":70,
            "entered_by":"Chrome on Windows","last_end":""},
 "safety":{"deadman_sec":15,"max_tx_sec":180,"eff_deadman_sec":5400,"eff_max_tx_sec":5400,
           "netmode_min_sec":5400,"tot_rem_s":5330,"rx_input_age_s":0.1,"hb_age_s":0.1},
 "pids":{"video":1601,"aux_video":1601,"aux_audio":1605,"default_audio_pid":1605,"clock":"aux",
         "input_present":false,"input_video":false},
 "aux":{"enabled":true,"origin":"testcard","running":true,"on_air":true,"port":5010,
        "endpoint_datagrams":0,"endpoint_rtp":0,"in_pkts":51234,"out_pkts":50110,"drop_pkts":3,
        "testcard":true,"testcard_ok":true,"testcard_path":"/usr/share/dvbt/aux_testcard.ts",
        "testcard_kbps":139,"testcard_loop_s":4.004},
 "input":{"in_pkts":105673,"out_pkts":20110,"drop_pkts":84301,"overflow_drops":84290,
          "overflow_episodes":1,"overload":true,"overload_s":19.6}}
```

`remaining_s`, `since_s`, `since_last_call_s` are -1 outside netmode;
`last_end` is why the last netmode ended (`expired`, `api`, `stop`,
`inhibit`, `safety`). `tot_rem_s` is -1 when not on air. `pids` and
`aux.on_air` describe the multiplex as last built (they update while the
transmitter is keyed). `output` is what the transmitter is set to: the
standard, its modulation and code rate (the T2 constellation and LDPC rate
in DVB-T2), guard interval, bandwidth, the transport stream rate, and
whether the FPGA image has the DVB-T2 mode. `input_standard` is what the
receiver is set to, `dvbt` or `dvbt2`.

### Changes to existing endpoints

- `GET /api/tx/status`: `safety.max_tx_sec` and `safety.deadman_sec` are the
  effective values (raised in netmode), `safety.tot_rem_s` counts from the
  later of key-up and the last mode change, and `safety.op_mode`
  (`"repeater"` / `"net"`) and `safety.netmode_rem_s` are new.
- `POST /api/tx/heartbeat`: reply also has `op_mode`; `max_tx_sec` is the
  effective value.
- `GET /api/mux/status`: new `default_audio_pid` and `aux` object (origin,
  running, on_air, clock_owner, input_present, input_video, video_pid,
  audio_pid, pcr_pid, packet counters, clock_locked, pts_mapped,
  unmapped_drops, cap_kbps, es list).
- `POST /api/tx/stop` ends netmode.

### Output overload (input larger than the output can carry)

The mux drops what the output mode has no room for: the oldest queued packets
of the repeated program once they are 500 ms old (or the queue is full). The
output stays a valid TS (continuity counters are restamped), so the drop is
only visible in these counters:

- `GET /api/mux/status`, per source: `overflow_drops` (packets dropped for lack
  of output capacity; `drop_pkts` also includes the other causes: a PMT change
  flushing the queue, PIDs without an output PID), `overflow_other_drops` (the
  part on PIDs outside the PMT), `overflow_episodes`, `overload` and
  `overload_s`; per elementary stream: `drop_pkts`. Top level: `overload`
  (any program source). The aux input has `overflow_drops` too; it is shed
  first by design and does not raise `overload`.
- `GET /api/repeater/status`: the `input` object above (mux source 0).
- `GET /api/tx/status`: `mux_overload`, `mux_overload_s`, `mux_overflow_drops`.
- `overload` is true once packets have been dropped for 3 s without a 2 s
  pause, and falls 2 s after the last drop.
- Access log: `MUX_OVERLOAD` when the flag rises and `MUX_OVERLOAD_END` (with
  the packet count) when it falls.

The mux does not choose what to drop: all streams of the program lose packets
in arrival order.

## Remote receivers (feeds) and the output stream

```
 board B: dvbt_rx_daemon --TCP, feed link (dvbt_feed.h)--> board A: dvbt_tx_daemon :8089
          ts_emit_packet -> fwd ring -> fwd_thread_fn          feed_handle_push -> feed_ingest_thread
                                                                     |  mux_source_push(slot 1..3)
                                                                     v
                                              dvbt_mux.h mux_next() -> tap_push() -> FEC -> RF
                                                                          |
                                                              GET :8089/stream.ts (tap_client_thread)
```

| File | Role |
|---|---|
| `app/dvbt/src/dvbt_feed.h` | Feed link: protocol constants, HMAC-SHA256, key -> verifier -> proof, failed-login limiter, the receiver's handshake. |
| `app/dvbt/src/dvbt_tx_daemon.c` | `g_feed[]` store and `feeds.json`, `feed_handle_push`, `feed_ingest_thread`, `/api/repeater/feeds`, key-up from a feed (`g_feed_key_ns`), output tap and `/stream.ts`. |
| `app/dvbt/src/dvbt_rx_daemon.c` | `g_fwd`, `fwd_thread_fn`, `/api/forward`, `rx_forward.json`. |

### Feed link

One TCP connection from the receiver to the repeater's HTTP port. No pairing token is involved.

```
 receiver -> repeater   GET /api/feed/push?slot=<1..3> HTTP/1.1
                        Upgrade: dvbt-feed
 repeater -> receiver   HTTP/1.1 101 Switching Protocols
                        X-Feed-Nonce: <32 hex digits, new for every connection>
 receiver -> repeater   <64 hex digits>\n     HMAC-SHA256(verifier, "dvbt-feed-v1|<nonce>|<slot>")
 repeater -> receiver   OK\n                  (or NO\n and close)
 receiver -> repeater   188-byte TS packets
```

- Feed key: 32 random bytes as 64 hex digits. `verifier = SHA-256("dvbt-feed-v1:" + key)`. The
  repeater keeps the verifier (`/boot/dvbt/feeds.json`, or `/tmp/dvbt_feeds.json` without SD); the
  receiver keeps the key (`/boot/dvbt/rx_forward.json`, mode 0600 where the file system has modes).
  Who reads `feeds.json` can feed that slot, nothing more.
- Before the 101: 404 if the slot has no enabled feed, 429 while that address is held back after a
  wrong proof (2, 4 ... 60 s, table of 16 addresses keyed on the TCP peer address), 503 with more
  than 4 connections waiting for their proof. The proof has 5 s to arrive.
- A newly accepted connection ends the slot's previous one (`gen`), so a receiver that restarted is
  not locked out by its own half-open connection. Re-key, turn-off and delete end it too.
- The receiver sends one null packet every 2 s while it has nothing to send; the repeater drops
  null packets and closes a connection that is silent for 15 s, or whose data is not TS (0x47 lost).
- The receiver retries after 5, 10, 20, 40, 60 s; it only fills its ring (8192 packets) while the
  link is up and it has TS lock.
- The link is not encrypted: the TS can be read on the network path. The key cannot.
- The mux slot of a feed has kind `feed`; its UDP port (`s<i>_port`) is then not opened. The
  unauthenticated UDP inputs of slots without a feed are unchanged.

### Key-up and deadman from a feed

Only for a feed with `can_key`. `feed_ingest_thread` stores `mux_now_ns()` in `g_feed_key_ns` for
every batch with TS payload (null packets do not count) and, at most every 250 ms and before the
push, refreshes `last_ctrl_hb_ts` if `ctrl_hb_required`. The TX loop's auto-key branch keys when
`feed_key_recent(idle_s)` and mux mode is on, next to the existing "ring has data" test, and unkeys
after `unkey_idle_ms`. It does not touch `rpt_last_rx_ts`. Netmode, inhibit, disarm and TOT are
unchanged. A feed without `can_key` never keys and never refreshes the heartbeat.

### Output stream

`tap_push()` copies every packet handed to the FEC (mux mode or not) into a 16384-packet ring while
at least one client is connected. `GET /stream.ts` (any paired device) hands the socket to
`tap_client_thread`: its own read position, skip to live when a whole ring behind, null packets
removed unless `?nulls=1`, 5 s send timeout, 4 clients (503 beyond). Nothing flows off the air.

### API

`GET /api/repeater/feeds` (paired device):

```json
{"ok":true,"mux_enabled":true,"port":8089,"feeds":[
 {"slot":1,"configured":true,"enabled":true,"can_key":false,"name":"RX SITE B","created":1797000000,
  "connected":true,"peer":"192.168.1.156","connected_s":120,"age_s":0.0,"kbps":1043,
  "in_pkts":83120,"null_pkts":0,"connects":1,"rejects":0,"sync_losses":0,
  "service_id":436,"service_name":"RX SITE B","pmt_pid":1616,"mux_source_enabled":true,"running":true,
  "cap_kbps":0,"out_pkts":83000,"drop_pkts":0,"overflow_drops":0,"overload":false},
 {"slot":2,"configured":false, ...}, {"slot":3, ...}]}
```

`POST /api/repeater/feeds` (operator or admin), access log `FEED_CONFIG`:

| `action` | Body | Effect |
|---|---|---|
| `create` | `slot` (optional: first free), `name`, `can_key`, `cap_kbps` (default 0 = no cap) | New feed; the reply has `"slot"` and `"key"` (the only time the key is returned). Turns the mux slot on. 409 if the slot is used or none is free. |
| `update` | `slot`, any of `name`, `can_key`, `enabled`, `cap_kbps` | `enabled:false` closes the connection and turns the mux slot off. |
| `rekey` | `slot` | New key in the reply; the old connection is closed. |
| `delete` | `slot` | Removes the feed; the mux slot goes back to kind `udp`, off. |

The feed's name is the service name (`s<i>_name`). Errors: 400 (bad action or slot), 404 (no feed
on the slot), 409, 500. Other access log events: `FEED_CONNECT`, `FEED_REJECT`, `FEED_CLOSE`.

`GET /api/forward` on `dvbt_rx_daemon` (:8088, paired device); the key is never returned:

```json
{"ok":true,"enabled":true,"host":"192.168.1.158","port":8089,"slot":1,"key_set":true,
 "connected":true,"connected_s":120,"connects":1,"error":"","sent_pkts":83120,"drop_pkts":0,"ts_locked":true}
```

`POST /api/forward` (operator or admin): merges `enabled`, `host`, `port`, `slot`, `key`; 400 with
a message for a malformed value, or when turned on without an address and a key. Access log
`RX_FORWARD_CONFIG`.

The repeater page's Start no longer turns a feed's mux slot off, and Stop no longer restores it
from its snapshot: a feed's slot follows the feed.

### Board test plan (not run yet)

Bench frequency 1265 MHz, never 1255 MHz; on the PlutoSky R2 (.158) only TX2. Check
`devmem 0x43C40000` reads 0 before touching a board. A = repeater, B = second board.

1. Install the image on A and B. Unkeyed: `/api/repeater/feeds` lists 3 free slots, `/api/forward`
   is off, pages show the two new cards, `make test` results match the host.
2. Feed without key-up: add a feed on A (slot 1), configure B's forward. With B locked on a test
   signal and A not keyed: card shows "signal", A stays off the air.
3. Start the repeater on A with a local signal: a receiver on the output sees services 435 and 436
   with their own names, video and audio; no continuity errors over 10 minutes; PCR clock locked on
   both services (`/api/mux/status`).
4. Capacity: choose an output mode too slow for both: the local program has no drops
   (`overflow_drops` 0 on source 0), the feed is cut and the card names a faster mode.
5. May key TX: with no local signal, tick it and put a signal on B: A keys within about 1 s and
   carries service 436; remove B's signal: A unkeys after 2 s; no deadman trip with no page open;
   the TOT still ends a long transmission.
6. Robustness: wrong key on B (FEED_REJECT, back-off), re-key on A, pull B's network cable for 30 s,
   reboot A, reboot B: the link comes back each time without touching either page.
7. Output stream: while A is on the air, `ffprobe http://A:8089/stream.ts` (with the token) lists
   both programs; 5th client gets 503; CPU load of `dvbt_tx_daemon` with and without a client.
8. HiDesReceiver: Repeater output source lists both programs with rates; per-program forwarding to
   two OBS media sources plays both; the window does not show up as a receiver in the MDI host.
9. Two feeds at once (third board on slot 2), and a feed whose station changes (new PMT).

## Host checks

`make -C app/dvbt test` builds and runs: `tb_mux_overload`, `tb_gi_search`, `tb_mux_feeds` (three
sources with the same input PIDs on their own clocks: three services in the PAT, per-service PID
blocks, no continuity errors; under overload the local program loses nothing and the feeds are cut;
a feed alone is still carried) and `tb_feed` (HMAC-SHA256 against RFC 4231, key / verifier / proof,
the limiter, the handshake over a socket pair with good key, wrong key, wrong slot, no feed),
`tb_codec`, `tb_mux_hevc` and `tb_si_t2` (the NIT in DVB-T, byte for byte as before DVB-T2, and in
DVB-T2 with the T2 delivery descriptor parsed against the L1 configuration; a program at a DVB-T
rate through the multiplexer at DVB-T2 output rates above and below it).

For the aux input change (no hardware):

- `gcc -Wall -Wextra` (x86-64, WSL) and `arm-linux-gnueabihf-gcc -O3
  -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -Wall -Wextra` build
  `dvbt_tx_daemon.c` without warnings.
- A host bench (outside the tree) runs `mux_next()` at 1.5 Mbit/s for 35 s:
  test card as aux only (aux video on 0x641, aux PCR), then the same card as
  the "received" input on another time base (input video 0x641, aux video 0x644,
  input PCR, aux PTS mapped), then the input gone (back to aux on 0x641). Checked:
  PMT contents and version bump on each change, no CC errors, PCR continuous
  except for the discontinuity-flagged owner switches, PTS - PCR of the aux video
  the same before and after mapping (450..500 ms for this card), across loops.
  With a card that has audio and `default_audio_pid = 0x645`, the PMT lists
  0x645 before 0x642.

## Control claim (several controllers on one board)

Every paired device is an admin and clients only poll, so two controllers can change one board
without knowing about each other. The control claim is a soft lock shared by both daemons
(`/tmp/dvbt_control_claim.json`, gone at reboot). The endpoints exist on both ports.

| Request | Body | Result |
|---|---|---|
| `GET /api/control/status` | | `{"ok":true,"control":{"claimed":true,"owner":"Bench PC","owner_ip":"..","purpose":"bench matrix","auto":false,"since_s":40,"expires_s":560,"mine":true}}` |
| `POST /api/control/claim` | `{"purpose":"bench matrix","ttl_s":600,"override":false}` (all optional; `ttl_s` 10 to 43200, default 120) | claims or renews; 423 when another controller holds it and `override` is not true |
| `POST /api/control/release` | `{"override":false}` | releases; 423 for another controller's claim without `override`. Claim and release need a role that can transmit (operator or admin): 403 for a viewer |

The owner is the paired device (its id), or the client address when pairing is off. The status JSON of
both daemons carries the same object as `control`, without `mine`.

While a claim is held and the board is in enforcing mode (see below), these requests from any other controller are refused with
`423 {"ok":false,"code":"control_claimed","error":"control_claimed","message":"In use by ...","control":{...}}` and logged as
`CONTROL_BLOCKED`:

- receiver: `POST /api/config`, `/api/standard`, `/api/repeat`
- transmitter: `POST /api/tx/start`, `/api/tx/standard`, `/api/tx/iq_gain`, `/api/tx/atten`, `/api/mux/config`,
  `/api/repeater/config`, `/api/repeater/default_audio`, `/api/repeater/mode`

`POST /api/tx/stop` and `/api/tx/inhibit` are never refused because of a claim: every operator or admin may take
the station off the air. What a stop does: `doc/dvbt_api_standard.md`, "Stopping the transmitter".

Taking over is a separate, deliberate step: `POST /api/control/claim` with `"override":true`, then
the request again. The take-over is logged as `CONTROL_OVERRIDE` and shows up as `last_change`, so the
previous owner's page says who took the board. The web pages ask the user before doing this.

Automatic claim: the controller that starts the transmitter holds the board while it is on the air
(`"auto":true`, purpose `transmitting`), unless it already holds an explicit claim. It ends at TX stop
or inhibit, 30 s after the transmitter falls back to standby (armed, waiting for a stream), and 30 s
after the TX daemon dies.

Two modes. Warn-only is the default: claims are kept and shown (`"enforced":false`), another
controller's request goes through and is logged as `CONTROL_WARN`, and the owner learns of it through
`last_change`. Clients without a take-over dialog (the phone and Windows apps) keep working.
Enforcing: with the word `enforce` in `/boot/dvbt/control_claim_mode`, the refusals described above
apply (`"enforced":true`). Claiming a board that another controller holds needs `override` in both modes.

A script that needs the board for a long run claims it first and renews before `ttl_s` runs out:

```sh
curl -s -X POST -H "Authorization: Bearer $TOKEN" -d '{"purpose":"bench matrix","ttl_s":900}' http://$BOARD:8089/api/control/claim
```

If the renewal answers 423, somebody took the board over: stop and report instead of carrying on.
