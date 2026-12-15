# DVB-T2: what has been verified

State of 14 Dec 2026, branch `feat/dvbt2`. Each line says how it was checked: on the PC, in simulation, or over
the air. Procedures: [bench_regression.md](bench_regression.md) and [validation_plan.md](validation_plan.md).

**In short:** the DVB-T2 signal is correct: it equals GNU Radio's, and a commercial DVB-T2 tuner locks to it, also
when a PlutoSky R2 makes it live. Receiving it on our own boards works but is not good enough yet: frames are lost.
DVB-T2 on the boards is limited to 1, 1.7 and 2 MHz wide channels.

All of it is 2K, SISO, one PLP, 16200-bit frames.

## 1. Transmit

| What | How | Result |
|---|---|---|
| Coding, interleavers, mapper, framing, L1, pilots, P1 | PC, against GNU Radio (gr-dtv), 57 cases: all constellations and code rates, rotation, time interleaver, 2K guard intervals | equal up to arithmetic rounding |
| Complete signal, same input, 6 and 1.7 MHz | PC, against GNU Radio | difference -138 dB |
| FPGA transmit core (symbol mode, P1) | simulation | decoded stream equal to the input |
| 2 MHz QPSK 2/3 from a PlutoSky R2 | air, recorded by a USRP B210, decoded on the PC with the decoder of this repository | 125 frames in a row, 0 of 1500 blocks bad, 23 dB |
| 2 MHz 16-QAM 2/3 from a PlutoSky R2 | same | 125 frames, 0 of 3125 blocks bad, 24.5 dB |
| 1.7 MHz QPSK 2/3 from a PlutoSky R2 | same | 126 frames, 0 of 1134 blocks bad, 26 dB |
| 16-QAM 2/3 at 2 MHz, one run | air, PlutoSky R2 | 108 s, 0 underruns |

Encoding load, share of real time on both cores at 2 MHz (LibreSDR / PlutoSky R2, not on the air):
QPSK 52 / 72 %, 16-QAM 61 / 78 %, 64-QAM 85 / 79 %, 256-QAM 75 / 99 %. At 3 MHz it is 85 to 133 %, so wider channels
are refused.

## 2. Commercial receiver (TBS 5530, Sony CXD2878)

435.25 MHz, antennas a short distance apart.

| Signal | Lock | Content |
|---|---|---|
| Our encoder on the PC, sent by a B210, 6 MHz QPSK 2/3 | demodulator and stream in 0.4 s | picture and sound recorded |
| Same, 1.7 MHz | 0.35 s | picture and sound recorded |
| **PlutoSky R2 live, 1.7 MHz QPSK 2/3** | 6 of 6 tries, 0.34 to 0.38 s | program and service name found, **no picture** (issue 67) |

## 3. Receive on our boards

PlutoSky R2 TX2 to LibreSDR RX1, 435.25 MHz, antennas.

| Mode | Result |
|---|---|
| 2 MHz QPSK 2/3 | locks, 0 bad blocks, 27 to 29 % of the frames lost (issue 60) |
| 2 MHz 16-QAM 2/3 | locks, 33 to 45 % of the frames lost; the MER reads about 8 dB low (issue 62) |
| 1.7 MHz QPSK 2/3 | locked in 2 of 3 runs (issue 61), 16 % of the frames lost, test card visible |

DVB-T on the same DVB-T2 bitstreams, same direction: 2 MHz QPSK 2/3 at 28 dB MER with 0 bad packets of 26240;
6 MHz QPSK 2/3 at 28 dB, also played by the TBS 5530.

## 4. Bitstreams

The `dvbt.xsa` files of the PlutoSky R2 and the LibreSDR now contain DVB-T2 transmit and the DVB-T2 receive front end
next to DVB-T. They are the files the boards ran in sections 1 to 3. Both meet timing (size and margins:
[implementation_plan.md](implementation_plan.md)). The Pluto+ keeps its DVB-T bitstream.

## 5. Software tests on the PC

| Test | Result |
|---|---|
| `make test` in `app/dvbt` | 8 programs pass, among them H.265 in the multiplexer (257 checks), service tables for DVB-T2 (1555), codec detection (41), test card player and stop detection |
| `test/api_standard.sh`: switch DVB-T / DVB-T2 on both daemons | all 35 checks pass |
| `fpga/dvbt/sim/run_checks.sh` | 210 lines pass; DVB-T lines unchanged |
| ARM build of both daemons | builds |

## 6. Fixed after the last run on the air, not yet tried on a board

- **The signal stopped while the page said "on air"** (issue 66). It happened 2 s after the board's own receiver was
  switched to DVB-T2. The cause is **not known** and it was not reproduced. The daemon now notices within 0.5 s that the
  modulator stands still, mutes, and starts again by itself. After more than 3 stops in 60 s it stays off and says so
  (`unkey_reason` `stall`, counter `fpga.stalls`).
- **No picture at 1.7 MHz** (issue 67). The built-in test card needs 1.6 Mbit/s, the channel carries 1.51. The daemon
  now plays the card at the right speed in every mode, and takes a smaller version of it when there is one
  (`test_pattern_1000k.ts`, made with `tools/make_testcards.py --muxrate 1000000`). Without one it refuses to transmit
  and says why. Checked on the PC with the real cards at 0.62, 1.51, 1.99 and 5.97 Mbit/s: no continuity errors, clock
  (PCR) errors below 40 ns, decoded by ffmpeg without errors. The 500 kbit/s cards have a gap of at most 100 ms in the
  picture each time the card starts over.

The stop detection itself was tested as a separate function with made-up counter values. The restart has not run on a
board.

## 7. Not verified

- A picture on the commercial tuner with a board as the transmitter.
- The LibreSDR as a DVB-T2 transmitter; the PlutoSky R2 as a receiver of another station's DVB-T2 signal.
- Repeater operation with DVB-T2 on either side, over the air.
- Runs of 10 minutes. The longest clean one is 108 s.
- 64-QAM and 256-QAM, other code rates and guard intervals, and time interleaving, over the air.
- H.265 over the air to a receiver, and from OBS.
- The hardware decoder for wide-channel reception: simulation and trial place-and-route only.
- Set-top boxes and any commercial receiver other than the TBS 5530.

## 8. Projects this builds on

GNU Radio (gr-dtv), gr-dvbt2, OnAir / zynqrx, the WW7ATS DVB-T project, tezuka_fw, Maia-SDR, Analog Devices and
FFmpeg. Who did what: [app/dvbt/CREDITS.md](../../app/dvbt/CREDITS.md).
