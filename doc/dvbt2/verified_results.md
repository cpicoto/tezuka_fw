# DVB-T2: what has been verified

State of 15 Dec 2026, branch `feat/plutoskyr2-dvbt`. Each line says how it was checked: on the PC, in simulation, or over
the air. Procedures: [bench_regression.md](bench_regression.md) and [validation_plan.md](validation_plan.md).

**In short:** the DVB-T2 signal is correct: it equals GNU Radio's, and a commercial DVB-T2 tuner locks to it, also
when a PlutoSky R2 makes it live, and shows its picture. Our own boards receive it without losing a frame in runs of
10 minutes, up to 16-QAM 2/3 at 2 MHz with a signal of about 25 dB MER. 64-QAM was too fast for them when last tried.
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
| **PlutoSky R2 live, 1.7 MHz QPSK 2/3** | every tune in three runs, 0.32 to 0.38 s | **picture and sound**: 225 s recorded without a break, 134550 packets, no continuity or packet error |

## 3. Receive on our boards

PlutoSky R2 TX2 to LibreSDR RX1, 435.25 MHz, antennas.

| Mode | Before the change for issue 60 | Commit 4910a9b |
|---|---|---|
| 2 MHz QPSK 2/3 | locks, 0 bad blocks, 27 to 29 % of the frames lost | **2191 frames decoded, 0 lost**, 0 of 26292 blocks bad, 140 s on the air, MER 25 to 26 dB |
| 2 MHz 16-QAM 2/3 | 33 to 45 % of the frames lost; the MER reads about 8 dB low (issue 62) | 2296 frames decoded, **3 skipped (0.13 %)**, 0 of 57400 blocks bad, 150 s on the air, MER 26 dB |
| 1.7 MHz QPSK 2/3 | locked in 2 of 3 runs (issue 61), 16 % of the frames lost, test card visible | 3969 frames decoded; **0 lost in the last 3800** (4 minutes), 0 of 35721 blocks bad. 10 frames broke before that, when a client tuned the receiver to another frequency |
| 1.7 MHz 64-QAM 2/3 | not tried | too fast for the board: 364 frames decoded, **82 skipped (18 %)**, 0 of 10556 blocks bad, 30 s, MER 26 dB |
| 2 MHz 64-QAM 2/3 | not tried | too fast for the board: 230 decoded, **234 skipped (50 %)**, 0 of 8510 blocks bad, 30 s, MER 15 dB |

The old receiver decoded each frame in the thread that empties the DMA, and nothing was received meanwhile. Lost is
counted from lock to the end of the transmission, as `frames_broken` plus `frames_skipped` of `GET /api/status`. The
receiver used 75, 100 and 130 to 165 % of a processor (of 200 %) for 1.7 MHz QPSK, 2 MHz QPSK and 2 MHz 16-QAM. In the
1.7 MHz run the MER read 26 to 27 dB before the receiver was tuned away and back, and 15 to 16 dB after it; cause unknown
(issue 62). Only the counters were checked, not the picture.

The same program with a made-up signal on the LibreSDR (`dvbt2_rx_load`, 120 frames, transmitter muted) decodes at 2.0,
1.5 and 1.2 times the speed of the signal for 1.7 MHz QPSK, 2 MHz QPSK and 2 MHz 16-QAM: 16-QAM has little reserve.

DVB-T on the same DVB-T2 bitstreams, same direction: 2 MHz QPSK 2/3 at 28 dB MER with 0 bad packets of 26240;
6 MHz QPSK 2/3 at 28 dB, also played by the TBS 5530.

**The other way round, live from the WW7ATS app** (15 Dec 2026): LibreSDR TX1 at -10 dB to PlutoSky R2 RX2, 435.25 MHz,
DVB-T2 1.7 MHz 16-QAM 2/3, guard interval 1/8, H.265 1920x1080 from a camera through the multiplexer. The PlutoSky R2
decoded 2978 frames with none lost and 0 of 50626 blocks bad, at 24 to 25 dB MER; its two receive threads took 89 % of a
processor (of 200 %). Its receiver page played the camera picture. The transmitter had 0 underruns and 0 stalls in the first 154 s.

DVB-T again with the programs of 4910a9b, before the merge into the DVB-T branch: 2 MHz QPSK 2/3 twice, 75339 and 75903
packets at 26 dB MER, and 6 MHz QPSK 2/3, 175269 packets at 27 dB. No packet was bad while the signal was on. 8 packets
were bad when the transmitter was switched off, the same number in each of the three runs. Then 15 s each of 16-QAM 2/3
(35037 packets at 2 MHz, 98167 at 6 MHz) and 64-QAM 2/3 (59266 and 178427), 27 to 28 dB MER: the receiver found each
mode by itself, and again only 7 or 8 packets at the end of each run were bad.

**Less processor time** (15 Dec 2026). Transmit writes every cell straight to its place in the frame, receive does the
same in reverse with 16-bit integers, and the coders work on packed bits (`src/dvbt2_fast.h`). `dvbt2_bench` on the
LibreSDR, transmitter off, 1.7 MHz 16-QAM 2/3, guard interval 1/8, 60 frames of 63.5 ms, one processor core:

| | before | after |
|---|---|---|
| transmit coding | 27.5 ms (43 %) | 2.9 ms (5 %) |
| receive decoding, after the equalizer, strong signal (12 dB above the threshold) | 47.5 ms (75 %) | 11.9 ms (19 %) |
| the same, weak signal (2 dB above the threshold, 20 frames) | 86.7 ms (136 %) | 52.0 ms (82 %) |
| whole receiver on one thread (`dvbt2_rx_load`, 25 dB) | 1.0 times real time | 2.4 times real time |

The signal level matters: 12 dB above the threshold the LDPC decoder needs no iterations, 2 dB above it needs 3.9 on
average. The command is `dvbt2_bench --bw 1.7 --gi 2 --mode 1 2 --frames 60 --margin 12`; without `--margin` the
program uses 2 dB.

`dvbt2_fast_check` compares with the old path: the same transmit words in all 289 configurations tried, and as many bad
blocks as the library down to 1 dB below the threshold (3 more of 612 at most, and 2 fewer of 1224). The short form also
passed on both boards.

**10 minutes each with the faster programs** (15 Dec 2026, image v0.3.24-dvbt.10 on both boards, built-in test card,
435.25 MHz, -10 dB, antennas). PlutoSky R2 TX2 to LibreSDR RX1, 608 s on the air per run:

| DVB-T2 mode | Lock after | Frames decoded | Lost | Bad blocks | MER | Receiver, % of one core | Before |
|---|---|---|---|---|---|---|---|
| 1.7 MHz QPSK 2/3 | 5 s | 9592 | **0** | 0 of 86328 | 23 to 26 dB | 28 | 75 |
| 2 MHz QPSK 2/3 | 8 s | 9414 | **0** | 0 of 112968 | 24 to 26 dB | 35 | 100 |
| 2 MHz 16-QAM 2/3 | 3 s | 9484 | **0** | 0 of 237100 | 24 to 26 dB | 62 | 130 to 165 |

The transmitter had 0 underruns and 0 stalls in all three. Counted from lock to the last reading before the
transmitter was switched off, with a reading every 2 s; lock times are no finer than that.

The other way round, LibreSDR TX1 to PlutoSky R2 RX2, same frequency and level:

| Signal | On the air | Result |
|---|---|---|
| DVB-T2 2 MHz QPSK 2/3 | 61 s | 905 frames decoded, 0 lost, 0 of 10860 blocks bad, about 24 dB MER, 40 % of one core |
| DVB-T 2 MHz QPSK 2/3 | 31 s | 39041 packets, about 25.5 dB MER; none bad while the signal was on, 7 when it was switched off |

Only the counters were checked in these five runs, not the picture.

**Lock and MER, 15 December** (receive software 80782e3 on the LibreSDR, same bitstream; PlutoSky R2 TX2 to LibreSDR
RX1, 435.25 MHz, -10 dB). Each start: the receiver tuned to 437.25 MHz for 3 s and back while the transmitter stayed
on; time from the tune request to the first frame with every block good, read every 0.15 s from a status that the
receiver renews every 0.5 s; MER 2.5 s later. In the "detuned" starts the receiver was set 1.3, 3.5 and 5.2 kHz off, either
side, so that the search had up to 5 carriers to find.

| DVB-T2 mode | Starts | Locked | Lock after | MER | Detuned starts | Lock after | MER |
|---|---|---|---|---|---|---|---|
| 1.7 MHz QPSK 2/3 | 20 | **20** | 0.5 to 0.7 s, the first 2.9 s | 26 to 28 dB | - | - | - |
| 2 MHz QPSK 2/3 | 4 | 4 | 1.1 to 1.3 s | 26.5 to 27 dB | 6, all locked | 1.9 to 4.2 s | 28 to 29 dB |
| 2 MHz 16-QAM 2/3 | 4 | 4 | 1.3 to 3.1 s | 26 to 27 dB | 6, all locked | 1.9 to 4.0 s | 28 to 29 dB |
| 2 MHz 64-QAM 2/3 | 4 | 4 | 1.3 to 3.3 s | 27 to 28 dB | 6, all locked | 2.3 to 4.0 s | 28 to 29 dB |

None of the 50 starts gave the 15 to 16 dB of issue 62, and no FEC block was bad. 64-QAM remains too fast for the board
to decode every frame.

**With the B210 as the source it did not lock at first** (same software, 1.7 MHz QPSK 2/3, gain 72, 180 s on the air, 0 underruns
reported): 0 of 8 starts, and no lock in 25 s before them. L1 decoded once, at -2 carriers, and no frame after it. The
level was good and steady (RSSI 42 to 44, 84 without a signal), but the core found about three times as many P1 symbols
as there are frames, the fraction of the frequency offset moved by several hundredths of a carrier, and later the guard
interval lock was not found either. The same file decodes in the simulated receiver at 26 dB SNR, also at -2.42 carriers.

The cause is the B210: without its own receiver running it sends a carrier in the middle of the channel. Raw samples taken
on the LibreSDR (three runs of 20 s), put through the simulated receiver as they are and with only that carrier removed:

| B210 | Carrier against the signal | As recorded | Carrier removed |
|---|---|---|---|
| gain 72 | -4.8 dB | locks with restarts, MER 7 to 8 dB | locks in 0.55 s, no restarts, MER **28.1 dB** |
| gain 50 | -1.0 dB | no lock | locks in 0.5 s, MER 19.4 dB |
| gain 72, its receiver running (its output drops by 33 dB) | -26.3 dB | locks in 0.55 s, MER 5.9 dB | the same, 6.3 dB |

`b210_play.py --lo-offset -1.5` puts that carrier beside the channel, at 433.75 MHz. With it, otherwise as before, **20 of
20 starts locked**, after 0.5 to 1.6 s, MER 35 to 36 dB, no FEC block bad. The B210 reported 4 underruns in the 180 s, and 4
of the starts had one broken frame.

**PlutoSky R2 as the receiver** (image v0.3.24-dvbt.10-11-gf9bdd0b on both boards, LibreSDR TX1 at -10 dB to PlutoSky R2
RX2, 435.25 MHz, antennas, RSSI 63). Every start retunes the receiver away and back; counts are up to 2 s after the lock:

| DVB-T2 mode | Starts locked | Lock after | MER | Frames with bad blocks | Broken frames |
|---|---|---|---|---|---|
| 1.7 MHz QPSK 2/3 | 20 of 20 | 0.35 to 0.97 s | 21.6 to 22.5 dB | 5 of 722 | 5 |
| 2 MHz 16-QAM 2/3 | 10 of 10 | 0.55 to 0.90 s | 21.4 to 22.2 dB | 1 of 359 | 5 |
| 2 MHz 64-QAM 2/3 | 10 of 10 | 0.56 to 1.08 s | 21.4 to 21.9 dB, one reading of 3 dB | 4 of 344, 11 more skipped | 8 |

Some frames have a few bad blocks, also without a retune: 1 block in 402 frames of QPSK in 25 s. At 22 dB QPSK should
have none, and the same path had none in 905 and 2978 frames earlier that day, with the older receive software. Cause not
known: interference in short bursts would fit, a fault in the new software is not ruled out. The transmitter had 0
underruns.

**MER, receiver against offline** (issue 62). The same samples through the simulated FPGA front end with the receive
software of the daemon, and through `t2_rx_model`:

| Samples | Receiver | `t2_rx_model` |
|---|---|---|
| 1.7 MHz QPSK 2/3, PlutoSky R2 recorded off the air by the B210 | 26.3 dB | 25.6 dB |
| 2 MHz QPSK 2/3, same | 24.4 dB | 24.9 dB |
| 2 MHz 16-QAM 2/3, same | 26.0 dB | 26.4 dB |
| 2 MHz 64-QAM 2/3, made signal with noise, 26 dB SNR | 25.5 dB | 25.5 dB |
| the same, 20 dB SNR | 19.5 dB | 19.5 dB |

## 4. Bitstreams

The `dvbt.xsa` files of the PlutoSky R2 and the LibreSDR now contain DVB-T2 transmit and the DVB-T2 receive front end
next to DVB-T. They are the files the boards ran in sections 1 to 3. Both meet timing (size and margins:
[implementation_plan.md](implementation_plan.md)). The Pluto+ keeps its DVB-T bitstream.

## 5. Software tests on the PC

| Test | Result |
|---|---|
| `make test` in `app/dvbt` | 9 programs pass, among them H.265 in the multiplexer (257 checks), service tables for DVB-T2 (1555), codec detection (41), test card player and stop detection |
| `test/api_standard.sh`: switch DVB-T / DVB-T2 on both daemons | all 35 checks pass |
| `fpga/dvbt/sim/run_checks.sh` | 211 lines pass; DVB-T lines unchanged |
| ARM build of both daemons | builds |

The software receiver through a model of the DMA (`test/dvbt2_rx_load.cpp`, part of `make test`; two processors, no AVX2,
600 frames at 25 dB). The boards are about 20 times slower than this PC, so 20 and 30 times the speed of the signal there
stand for 1 and 1.5 times on a board:

| Mode | Before: fastest | Before: frames decoded at 20 / 30 times | Now: fastest | Now: at 20 / 30 times |
|---|---|---|---|---|
| 1.7 MHz QPSK 2/3 | 20 times | 100 % / 49 % | 60 times | 100 % / 100 % |
| 2 MHz QPSK 2/3 | 16 times | 77 % / 42 % | 46 times | 100 % / 99.5 % |
| 2 MHz 16-QAM 2/3 | 11 times | 49 % / 32 % | 20 times | 100 % / 70 % |

## 6. Faults found on the air

- **No picture at 1.7 MHz (issue 67): fixed, verified on the air.** The built-in test card needs 1.6 Mbit/s, the channel
  carries 1.51. The daemon now plays the card at its own speed and takes a smaller version when needed
  (`test_pattern_1000k.ts`, made with `tools/make_testcards.py --muxrate 1000000`). Without one it refuses to transmit
  and says why. The 500 kbit/s cards have a gap of at most 100 ms in the picture each time the card starts over.
- **The transmission stopped when the board's own receiver was switched to DVB-T2 (issue 66): fixed, verified on the
  air.** Seen twice, within 1 to 2 s of the switch. The DVB-T2 decoder ran at real-time priority on both processor cores
  and could hold up tasks the transmitter waits for. It now runs at normal priority, and the transmitter's locks pass on
  its priority. With both changes a PlutoSky R2 transmitted for 232 s, 217 s of it after the switch, with 0 underruns.
  Which of the two changes cured it was not tested separately.
- If the signal still stops, the daemon now notices within 0.5 s, mutes and starts again; after more than 3 stops in 60 s
  it stays off (`unkey_reason` `stall`, counter `fpga.stalls`). Tested as a separate function with made-up counter values
  only.

## 7. Not verified

- Receiving DVB-T2 on a board that transmits: it locks to its own signal (11 of 11718 blocks bad), but about two thirds of
  the frames are lost (issue 60, measured before the change; not repeated).
- Repeater operation with DVB-T2 on either side, over the air.
- 10-minute runs with a weak signal, and 64-QAM with the faster programs.
- 256-QAM, other code rates and guard intervals, and time interleaving, over the air.
- H.265 over the air to a commercial receiver, and from OBS.
- The hardware decoder for wide-channel reception: simulation and trial place-and-route only.
- Set-top boxes and any commercial receiver other than the TBS 5530.

## 8. Projects this builds on

GNU Radio (gr-dtv), gr-dvbt2, OnAir / zynqrx, the WW7ATS DVB-T project, tezuka_fw, Maia-SDR, Analog Devices and
FFmpeg. Who did what: [app/dvbt/CREDITS.md](../../app/dvbt/CREDITS.md).
