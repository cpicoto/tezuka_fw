# Repeater multiplexer (mux mode)

The transmitter can carry **several DVB services** in one channel, with proper DVB tables. At the repeater:

| Service | Source | Default |
|---|---|---|
| 1 — "<callsign>" (SID 435, LCN 1) | the main input: RTMP `:1935`, UDP `:5000`, TCP `:9002`, WebSocket — exactly as today | yes |
| 2 — "<callsign> Spectrum" (SID 436, LCN 2) | the repeater PC over UDP `:5002`: spectrum-analyzer screen + IAX audio (`tools/repeater_feed.ps1`) | |
| 3, 4 (SID 437, 438) | more UDP programs on `:5003`, `:5004` (disabled by default) | |

Each source keeps **its own clock** (one DVB service per source), so nothing is re-timed across sources.
Mux mode is **off by default**; with it off the transmitter behaves exactly as before.

## Using it

1. Enable mux mode (Admin): `POST /api/mux/config {"enabled": true}`. If the TX is on air it re-keys in
   the new mode. The setting is kept in `/boot/dvbt/mux.json`.
2. Transmit as usual (OBS / the app to RTMP or UDP `:5000`): that is service 1.
3. On the repeater PC send the spectrum + IAX feed:
   ```powershell
   .\tools\repeater_feed.ps1 -ListAudio
   .\tools\repeater_feed.ps1 -Board <board-ip> -Window "SDR++" -Audio "CABLE Output (VB-Audio Virtual Cable)"
   ```
   (H.264 640×360, captured at 5 fps and sent as single-slice 29.97 fps CFR, ~300 kbit/s + AAC mono 64 kbit/s, one program, UDP `:5002`.) Any sender that
   produces one MPEG-TS program over UDP works (ffmpeg, OBS with a UDP output, ...).
4. Watch `GET /api/mux/status`: per source `running`, packets in/out, drops, rate-cap skips, input
   continuity errors (losses before the board), clock lock / ppm, PCR delay; per ES the output PID.

Key-up is still driven by the main input (auto-key on RTMP / UDP / TCP / WS); extra sources alone don't key.

## Output layout

| | Service 1 | Service 2 | Service n |
|---|---|---|---|
| PMT | 0x640 | 0x650 | 0x640 + 0x10·(n−1) |
| video (carries the PCR) | 0x641 | 0x651 | base + 1 |
| audio | 0x642, 0x644, ... | 0x652, 0x654, ... | base + 2, 4..8 |
| data | 0x643 WW7T (board directory + the app's text / pictures) | — | — |
| other streams | base + 9..0xE | | |
| PCR-only (source PCR on a PID with no stream) | base + 0xF | | |

Each service owns base..base+0xF, so services never share a PID. A stream with no free PID is left out.

Service 1 is the single-program layout receivers and the DVB-T web UI already use, so they keep working.

## Tables (EN 300 468 / ISO 13818-1)

| Table | PID | Every | Content |
|---|---|---|---|
| PAT | 0x0000 | 100 ms (and at once when a source's streams change) | NIT PID + one PMT per service |
| PMT | per service | 100 ms (idem) | source stream types and descriptors, ISO 639 language per audio, service 1 also 0x643 (type 0x05, registration `WW7T`) |
| SDT actual | 0x0011 | 500 ms | provider (default `"TEZUKA"`) and name per service, **32-byte NUL-padded** (the repeater needs it), running_status, EIT p/f flag |
| NIT actual | 0x0010 | 500 ms | network (default `"TEZUKA"`), terrestrial delivery descriptor (frequency, bandwidth, constellation, code rate, guard, 2k), service list, EACEM LCN |
| EIT p/f actual | 0x0012 | 500 ms | present event per service (configurable name / text), empty following |
| TDT + TOT | 0x0014 | 5 s | UTC |
| WW7T directory (0xFD) | 0x0643 | 1 s | default service / video / audio and every service's PIDs (below) |

EIT, TDT and TOT need a valid clock: they are left out while the board's time is not set (enable NTP in
the board's operator settings at the repeater). A source with no data for 2 s is shown as
`running_status` "not running" (SDT, EIT, directory) and comes back by itself.

## Timing

- Output is CBR at the channel mux rate (`dvbt_muxrate_bps`); nulls fill what the sources don't use.
- **PCR clock recovery per source**: the source's PCR against packet arrival time gives its clock rate
  (straight line through the minimum delay of each 2 s block, over up to 64 s) and offset (least-delayed
  packet); the output clock is steered like a PLL (rate changes at most 2 ppm/s). Every output PCR is the
  output slot time mapped into the source's clock, so network / queue jitter never reaches the PCR and the
  source's PTS / DTS stay valid.
- PCR-only packets are added when a source's PCRs are more than 30 ms apart (DVB: ≤ 40 ms).
- Budgets: service 1 is never capped and always goes first; other sources only get the slots it leaves
  free, with a token-bucket cap (`s<i>_cap_kbps`, default 800 kbit/s). When the channel is full the extras
  are shed (counted as drops; that service glitches, service 1 is untouched). Each source queue holds at
  most 500 ms of input; packets 1.5 s behind the output clock are dropped (a stopped source is not replayed).
- Input PAT / PMT sections may span several packets. A source's PMT is re-read when its content changes,
  and after a gap of more than 1 s (a new sender may reuse PID and version).

## WW7T mux directory (table 0xFD on PID 0x643)

One TS packet per section (pointer field 0), private section without section syntax (`0xFD`, `0x30 |
length`), next to the app's table `0xFC` text / picture sections on the same PID. It is only inserted
between whole sections on that PID, so an 0xFC message is never split. Every enabled service is listed;
to fit one packet, names and labels are shortened (down to empty) when needed:

| Byte | Field |
|---|---|
| 0–2 | `0xFD`, `0x30 \| length[11:8]`, `length[7:0]` (bytes after byte 2, CRC included) |
| 3 | format 1 |
| 4 | directory version (changes when the content changes) |
| 5–6 | default service_id |
| 7–8 | default video PID |
| 9–10 | default audio PID |
| 11 | service count N, then N times: |
| | service_id (2), LCN (2), flags (1: bit 0 running, bit 1 has video), video PID (2), name length (1), name (UTF-8, ≤ 24), audio count (1), then per audio: PID (2), ISO 639 language (3), label length (1), label (≤ 12, e.g. "RTMP", "IAX") |
| end | CRC-32/MPEG-2 (4) |

Receivers that don't know it ignore it; standard TVs use the SDT / NIT / LCN instead.

## Configuration keys (`/api/mux/config`, flat JSON; POST merges the keys it gets)

`enabled`, `default_service` (0..3 = service 1..4), `default_audio` (index), `network_name`, and per
source `s<i>_enabled`, `s<i>_port` (UDP, sources 1..3), `s<i>_name` ("" = derived from the callsign),
`s<i>_provider`, `s<i>_lcn`, `s<i>_cap_kbps`, `s<i>_lang`, `s<i>_label` (first audio), `s<i>_event`,
`s<i>_event_text`. Read-only in the GET: `s<i>_kind`, `s<i>_service_id`, `s<i>_pmt_pid`.

### Choosing the audio a receiver plays (`default_audio`)

Receivers such as the HiDes IT9070 IRDs play the **first audio stream listed in the PMT**; they don't use
the WW7T directory. So the mux also lists the default service's `default_audio` track (an index among that
source's audio streams, in input order: 0 → `pid_base+2`, 1 → `+4`, 2 → `+5`, …) **first** in its PMT,
ahead of the other audio entries, which keep their order. A change re-lists the PMT under a new version
within one PMT repetition (~0.1 s), and receivers switch audio without losing lock:

```bash
curl -X POST http://<board>:8089/api/mux/config -d '{"default_audio":1}'   # e.g. the 2nd track, 0x644
```

Measured 2026-11-29 (Pluto+ in mux mode on 1255 MHz, one service with three MP2 tracks eng / spa / fra):
a HiDes receiver reported the new audio PID 0.7–0.8 s after each change (0x642 → 0x644 → 0x645 → 0x642),
locked throughout, with no command to the receiver. Note that the HiDes does not re-acquire on its own
after the transmitter restarts; it needs a re-tune (UART command `0x40`) then, not for audio changes.
`tools/pmt_timeline.py` prints each PMT version of a capture with its audio order.

## Tests

- `sim/tb_mux.c` (host): N input TS files paced by their PCR (`file.ts@ppm` for a clock offset, `-j` network
  jitter, `-c src=kbps` caps) → one CBR output file. `-a seconds=index` switches `default_audio` at that
  time; `scripts/ci/sim_mux.sh` uses it to check the PMT re-listing (`tools/pmt_timeline.py`).
- `tools/ts_si_check.py`: tables, CRCs, repetition, continuity, PCR interval / accuracy (TR 101 290
  limits) and PID rates; with `--muxrate` for a mux output file (exact time base).
- Offline, 10 min, sources at −40 and +60 ppm with 3 ms jitter: 22/22 checks, PCR accuracy ≈ 110 ns,
  interval ≤ 33 ms, both services decode with 0 errors, the stopped source turns "not running".
- On air (Pluto+ TX2 → LibreSDR RX2, 906 MHz, 6 MHz QPSK 1/2, HW RX FEC): 4.52 Mbit/s received, 0 CRC and
  0 continuity errors, both services listed with names / LCNs / NIT delivery data, directory decoded,
  service 2 flips to "not running" when its sender stops.

## Limitations

- Each source must be one MPEG-TS program (the first program of a multi-program input is used).
- Shedding over a cap is per packet, not per frame.
- The board's own web player and the current app play service 1; picking service 2 needs the app change
  (parse the 0xFD directory, offer a service / audio picker).
