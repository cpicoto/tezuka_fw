# FM voice radio for the AllStarLink node

In the `*_dvbt_asl` images the node can use the board's own radio chip as an FM
voice radio, on 70 cm or 2 m. The board is then an FM repeater or a simplex
station with AllStar behind it, and there is **no DVB-T** until the setting is
changed back.

> **State: runs on a PlutoSky R2, which registers and listens.** Everything else
> is tested in emulation only: nothing has been received or transmitted on the air. See "Not tested" below before you connect an antenna.

## Why not next to DVB-T

The chip (AD9361 or AD9363) has one tuner for both receive sockets and one for
both transmit sockets, and one sample clock for everything. RX1 and RX2 always
listen on the same frequency, so RX1 cannot be on DVB-T while RX2 is on 70 cm.

## Turning it on

On the dashboard: **AllStar node**, Settings, **Radio of the node**: FM voice.
Enter the frequency and save. DVB-T must not be on the air at that moment. To go
back, choose DVB-T and save.

Or in `/boot/asl/node.conf`, followed by a restart of the board:

| Setting | Meaning | Default |
|---|---|---|
| `RADIO` | `dvbt`, or `fm` for the FM radio. With `fm` the `DVBT_` settings are kept but do nothing. | `dvbt` |
| `FM_RX_MHZ` | Receive frequency, 420.01 to 449.99 or 144.01 to 147.99. | needed |
| `FM_TX_MHZ` | Transmit frequency. In simplex it may be left out. | needed to transmit as a repeater |
| `FM_MODE` | `repeater` receives and transmits at once, on two frequencies at least 0.1 MHz apart, and repeats what it hears. `simplex` uses one frequency and hears nothing while it transmits. | `repeater` |
| `FM_WIDTH` | `wide`: 5 kHz deviation. `narrow`: 2.5 kHz. | `wide` |
| `FM_RX_TONE` | CTCSS tone a station must send to be heard, for example `100.0`. | `none` |
| `FM_TX_TONE` | CTCSS tone this radio sends. | `none` |
| `FM_SQUELCH` | How many dB a signal must quiet the noise, 4 to 40. | 10 |
| `FM_TX` | `yes` lets the radio transmit. | `no` |
| `FM_TX_ATTEN` | Transmit level, in dB below the strongest, 0 to 89. | 30 |
| `FM_TX_AUDIO` | How much louder AllStar is transmitted, -20 to 20 dB. The limiter keeps the deviation inside the channel. | 0 |
| `FM_RX_GAIN` | Gain of the receiver: `auto`, or fixed at 0 to 73 dB. | `auto` |
| `FM_RX_AUDIO` | How much louder AllStar hears a received station, -20 to 20 dB. | 0 |
| `FM_TX_LIMIT` | Longest transmission in seconds, 10 to 600. | 180 |
| `FM_RX_PORT`, `FM_TX_PORT` | Socket: `1` or `2`. | 1 |
| `FM_PPM` | Error of the board's crystal, -100 to 100. | 0 |
| `FM_DTMF` | `yes`: telephone tones received over the air command the node. Anybody who is heard can then connect and disconnect nodes. | `no` |

The levels (`FM_TX_ATTEN`, `FM_TX_AUDIO`, `FM_RX_GAIN`, `FM_RX_AUDIO` and
`FM_SQUELCH`) are on the **Levels** card of the page. Saving them does not
restart the node: they count at once, also during a transmission.

**Announcements and tests** on the page has buttons that make the node transmit:
the time (in the zone chosen under Settings, `TIMEZONE`), the callsign in
Morse, the node's number and links, a 1000 Hz tone for 10 seconds, and a parrot
that plays back the next transmission it hears, once. Linked nodes do not hear
them. They do nothing with `FM_TX=no` or under TX INHIBIT.

The page shows whether the radio listens, receives or transmits, how much a
signal quiets the noise, and how far off frequency it is. A known station on
frequency tells you the value for `FM_PPM`: offset in Hz divided by the
frequency in MHz.

## Before the first transmission

- **Filter.** The board has no output filter. The chip's harmonics have to be
  removed before an amplifier or an antenna: a low-pass or band-pass filter for
  the band is needed.
- **Amplifier that is always on.** The PlutoSky R2, and some Fishball boards,
  have an amplifier behind the transmit socket that cannot be switched off.
  Begin with a dummy load and `FM_TX_ATTEN=60`, and measure.
- **Repeater.** The receiver hears its own transmitter. The board has nothing to
  keep them apart: it takes a duplexer, or two antennas far from each other.
- **2 m.** The AD9363 is specified from 325 MHz up. The firmware sets the chip up as
  an AD9361, which goes lower, but whether a board works well on 2 m has not
  been tried.
- **Identification.** The node sends its callsign in Morse, as `app_rpt` does on any
  repeater.

## How it is kept safe

- It transmits only with `FM_TX=yes`, while the node is keyed.
- At its start and whenever it ends, both outputs are at -89 dB, the transmit
  oscillator is off, the PTT line is off, and the chip's calibration mode is
  `manual_tx_quad` (`doc/tx_calibration_bursts.md`).
- `asl_fm` is two processes. One does the work. The other ends it and mutes the
  radio when it crashes, hangs or transmits past the time limit. If the watching
  process is killed, the first one mutes the radio itself.
- **TX INHIBIT** on the DVB-T Transmitter page stops this transmitter too, and an
  inhibit that is on stays on when the radio changes hands.
- DVB-T and FM cannot both have the radio: each holds a lock,
  `/run/radio.lock`, for as long as the chip is its own.
- The PTT line for an external amplifier (GPO0 of the chip, the same as for
  DVB-T) goes on 30 ms before the power.
- The RF page of the dashboard and programs that use the chip over the network
  (libiio) do not know the lock. Do not use them while the FM radio runs.

## How it works

`package/asl3-node/src/asl_fm.c` runs the chip at 3.072 MS/s in both
directions, straight through the FPGA's DVB-T cores, which are in bypass. No
new bitstream is needed. The modem is `fm_modem.h`. The receiver is tuned 192 kHz
below the channel, so that the chip's own carrier leak is not in it. Sound goes to and
from the node by `chan_usrp` on 127.0.0.1, as for DVB-T.

`dvbt_tx_daemon` keeps running, because it serves the pages, with DVB-T
disarmed. `S99dvbt` asks `asl_node radio` at the start of the board who has the
chip.

`/api/asl/config` has the settings as `radio`, `fm_rx_mhz`, `fm_tx_mhz`,
`fm_mode`, `fm_width`, `fm_rx_tone`, `fm_tx_tone`, `fm_squelch`, `fm_tx`,
`fm_tx_atten`, `fm_tx_audio`, `fm_rx_gain`, `fm_rx_audio`, `fm_rx_port`, `fm_tx_port`, `fm_tx_limit`, `fm_ppm` and
`fm_dtmf` (`fm_tx` and `fm_dtmf` are true or false, the others text).
`/api/asl/status` has `radio` and `fm`.

## Tests

`tools/asl3/test_fm.sh` (step 8 in `doc/allstar_validation.md`), without a board:

- the modem with generated signals: levels, distortion, squelch, CTCSS, deviation
  limit, and what is sent outside the channel;
- `asl_fm` on a simulated chip: order and timing of keying, and the transmitter
  going off after a crash, a hang, a stop, the time limit and TX INHIBIT;
- the image's own node with it: a received signal is heard on a linked node, and a
  linked node's sound is transmitted.

`tools/asl3/test_api.sh` changes the radio from DVB-T to FM and back.

## Not tested

- Transmitting with the real driver and chip, and how long the transmitter takes
  to start.
- Sensitivity, the squelch on a real band, and strong signals near the channel.
- How clean the transmitted signal is.
- CPU load while transmitting. The receiver alone takes about half of one core of
  a PlutoSky R2 (`cpu_pct` in the status).
- The change of radio while DVB-T is on the air: it is refused, but the
  test daemon cannot go on the air to show it.

First test on a board: `FM_TX=no`, a handheld on low power some metres away, and
the figures on the page. Then transmit into a dummy load with
`FM_TX_ATTEN=60`, watching a second receiver or a spectrum analyser.
