# Spectrum service: the receiver's spectrum as a TV service

A receiver board can send a picture of its spectrum to the repeater, which
carries it as one more service next to the main programme. Viewers then see
the band the receiver listens to: frequency and level scales, a marker per
receive channel, a live and an averaged trace.

The service has video only (MPEG-2, 720x576, 25 pictures per second with a new
trace twice a second, about 450 kbit/s in all) and is named
`Receiver <name> Spectrum Analyzer`.

## Setting it up

1. On the repeater board turn on the second service of the multiplexer. It
   listens on UDP port 5002:

   ```bash
   curl -H "Authorization: Bearer $TOKEN" http://<repeater>:8089/api/mux/config \
     -d '{"s1_enabled":true,"s1_name":"Receiver Site A Spectrum Analyzer"}'
   ```

   The multiplexer gives the service its own program number, PIDs and name on
   the air, so these need no attention on the receiver.
2. On the receiver's page (port 8088), section **Spectrum Service for the
   Repeater**: receiver name, address of the repeater, the band, the markers;
   **Save & Start**.

The settings survive a restart. A change of band, markers or levels appears in
the picture without a break in the stream.

## The band, and what retuning means

The spectrum comes from the Maia SDR core, which looks at the samples the
receiver gets anyway. So:

- Without a band (both fields empty, or 0) the picture shows the received
  channel. Reception is not touched.
- With a band wider than the channel, only the part around the channel is
  filled, unless **Retune to cover the whole band** is on. Then the board
  looks beside the channel for at most half a second every 3 seconds, but only
  while it receives nothing. As soon as there is a signal it stays on the channel. The rest
  of the band keeps its last values for a minute and then goes blank.
- The sweep also waits while the board transmits or is being tuned.

Limits:

- The picture shows antenna input 1 (RX1), also when the receiver uses input 2:
  the Maia core is connected to the first one only.
- The level is close to dBm but not calibrated; `offset_db` shifts it.
- The service needs the Maia core. The FPGA files of the LibreSDR, PlutoSky R2
  and Fishball 7020 images have none since the release after dvbt.14, and the
  picture says "no spectrum from Maia SDR". It works with an FPGA file built
  without `DVBT_NO_MAIA=1` and `DVBT_FM=1`.
- The frequency in the middle of each look is bridged, because the receiver's
  own DC offset shows there.

## API

`GET /api/spectrum_service` on the receive daemon (port 8088, or
`/rx/api/spectrum_service` on 8089) gives the settings and `status`.
`POST` (operator or admin) changes the keys that are sent; 400 with `error`
when a value is refused, and then nothing is changed.

| Key | Default | Meaning |
|---|---|---|
| `enabled` | false | needs `host` |
| `name` | empty | receiver name, up to 32 characters |
| `low_mhz`, `high_mhz` | 0, 0 | edges of the plot, 0.5 to 60 MHz apart; both 0: the received channel |
| `markers` | none | up to 16: `{"label":"1L","freq_mhz":434.25,"color":"#40e070"}`; `color` may be left out |
| `sweep` | false | retune while nothing is received |
| `top_db`, `bottom_db`, `offset_db` | -60, -150, -176 | level scale |
| `fps` | 2 | new traces per second, 0.5 to 5 |
| `video_kbps` | 350 | 100 to 2000 |
| `host`, `port` | empty, 5002 | where the transport stream goes: unicast or multicast UDP |
| `program_number`, `pmt_pid`, `video_pid` | 100, 4000, 4001 | for a multiplexer that does not renumber |

`status`: `running`, `spectrum_age_s`, `covered_pct` (part of the plot seen in
the last minute), `new_pictures_per_s`, `packets_sent`, `error`.

## How it works

`dvbt_spectrum` (`app/dvbt/src/dvbt_spectrum.c`, started by `S99dvbt`, asleep
while the service is off) reads the waterfall of `maia-httpd` over its
WebSocket, draws the picture and gives it to `ffmpeg` for MPEG-2 encoding. Only
pictures with a new trace are encoded. The ones in between, which a television
needs to see 25 per second, are P pictures without any change, which the
program writes itself (about 350 bytes each). It also makes the transport
stream: PAT, PMT with the video alone, SDT, PCR on the video PID at least every
50 ms.

Settings: `/boot/dvbt/spectrum.json`. The receive daemon writes `1` or `0` to
`/tmp/dvbt_rx_state` (signal or not) for the sweep, and the radio is only
retuned under the lock that tuning and keying up use (`dvbt_clock.h`).

## Verified (16 Dec 2026)

PlutoSky R2 as the receiver, LibreSDR as the repeater, 435.25 MHz, -10 dB.

- Stream from the board to a PC, 35 s: no continuity errors, PCR at most 49 ms
  apart, PAT at most 250 ms apart, every picture decodes. Program and encoder
  together use about 12 % of one processor (without sweep).
- The same for 12 minutes with the installed image: 17973 pictures, no continuity errors,
  PCR at most 48 ms apart, memory use unchanged, 11.5 % of one processor.
- Band 432 to 442 MHz with seven markers and the sweep: the whole plot filled,
  the receiver back on its frequency and filter after each look.
- A marker moved while the stream ran: new place in the picture, no error in the
  stream.
- The sweep and reception: the signal was found 2.4 s after the last look, and the
  receiver was not retuned in the 36 s it lasted.
- Through the repeater, DVB-T 6 MHz 16-QAM 2/3, received with a TBS 5530: the
  service is listed separately, with video only; 487 pictures in 19.5 s decoded
  without an error. The main programme lost no packet in the multiplexer.

Not tested: a television or set-top box, and SRT (UDP only).
