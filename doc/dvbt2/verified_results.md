# DVB-T2: what has been verified

State of 16 Dec 2026, branch `feat/plutoskyr2-dvbt`. Each line says how it was checked: on the PC, in simulation, or over
the air. Procedures: [bench_regression.md](bench_regression.md) and [validation_plan.md](validation_plan.md).

**In short:** the DVB-T2 signal is correct: it equals GNU Radio's, and a commercial DVB-T2 tuner locks to it, also
when a PlutoSky R2 makes it live, and shows its picture. Our own boards receive it without losing a frame in runs of
10 minutes, up to 16-QAM 2/3 at 2 MHz with a signal of about 25 dB MER, and 64-QAM 5/6 at 1.7 MHz for half a minute.
The boards transmit DVB-T2 in channels of 1 to 8 MHz, every constellation, and receive it up to 6 MHz: 16-QAM up to
4 MHz, QPSK at 5 and 6 MHz with a few frames lost. With the optional hardware decoder the LibreSDR receives 6 MHz up to
256-QAM 2/3 without loss. A repeater works with DVB-T2 on either side.

All of it is 2K, SISO, one PLP, 16200-bit frames; T2-Base but for the part on T2-Lite in section 6.

## 1. Transmit

| What | How | Result |
|---|---|---|
| Coding, interleavers, mapper, framing, L1, pilots, P1 | PC, against GNU Radio (gr-dtv), 51 cases: all constellations and code rates, T2-Lite, rotation, time interleaver, 2K guard intervals | equal up to arithmetic rounding |
| Complete signal, same input, 6 and 1.7 MHz | PC, against GNU Radio | difference -138 dB |
| FPGA transmit core (symbol mode, P1) | simulation | decoded stream equal to the input |
| 2 MHz QPSK 2/3 from a PlutoSky R2 | air, recorded by a USRP B210, decoded on the PC with the decoder of this repository | 125 frames in a row, 0 of 1500 blocks bad, 23 dB |
| 2 MHz 16-QAM 2/3 from a PlutoSky R2 | same | 125 frames, 0 of 3125 blocks bad, 24.5 dB |
| 1.7 MHz QPSK 2/3 from a PlutoSky R2 | same | 126 frames, 0 of 1134 blocks bad, 26 dB |
| 16-QAM 2/3 at 2 MHz, one run | air, PlutoSky R2 | 108 s, 0 underruns |

Encoding load, share of real time on both cores at 2 MHz (LibreSDR / PlutoSky R2, not on the air):
QPSK 52 / 72 %, 16-QAM 61 / 78 %, 64-QAM 85 / 79 %, 256-QAM 75 / 99 %. At 3 MHz it is 85 to 133 %, so wider channels
were refused. With the faster encoder (section 3, "Less processor time") the daemon uses 20 to 40 % of the LibreSDR's two
processors at 6 MHz and 54 % at 8 MHz 256-QAM, so since 16 Dec 2026 it accepts every width up to 8 MHz.

## 2. Commercial receiver (TBS 5530, Sony CXD2878)

435.25 MHz, antennas a short distance apart.

| Signal | Lock | Content |
|---|---|---|
| Our encoder on the PC, sent by a B210, 6 MHz QPSK 2/3 | demodulator and stream in 0.4 s | picture and sound recorded |
| Same, 1.7 MHz | 0.35 s | picture and sound recorded |
| **PlutoSky R2 live, 1.7 MHz QPSK 2/3** | every tune in three runs, 0.32 to 0.38 s | **picture and sound**: 225 s recorded without a break, 134550 packets, no continuity or packet error |

**LibreSDR live, all widths** (16 Dec 2026, TX1 at -10 dB, H.265 video at the network input, 20 to 60 s per row recorded
with VLC as a raw stream; packets counted after the first fifth of each recording, in which the tuner locks):

| Width | Modes | Continuity errors |
|---|---|---|
| 6 MHz | QPSK 1/2, 3/5, 2/3, 3/4, 4/5, 5/6; 16-QAM 1/2, 2/3, 3/4, 5/6; 64-QAM 1/2, 2/3, 3/4, 5/6; 256-QAM 1/2, 3/5, 3/4 | **0** in each |
| 6 MHz | guard interval and pilots 1/32 PP7, 1/16 PP4 and PP5, 1/8 PP2 and PP3, 1/4 PP1; frames of 20 and 240 ms | **0** in each |
| 1.7 MHz | the same 19 modes | **0** in each |
| 5, 7 and 8 MHz | 16-QAM 2/3 | **0** |
| 8 MHz | 256-QAM 5/6 (35 Mbit/s) | 5 % of the packets damaged: the signal has too little margin for this mode |

The transmitter had 0 underruns and 0 stalls in all of them. At 5 MHz one earlier try received nothing; two later ones did.

**PlutoSky R2 live, 1.7 MHz 16-QAM 2/3, H.265 and AAC:** two recordings of 278 s, 489010 and 488173 packets, no
continuity error, picture and sound; the LibreSDR received the same signal, and 295 s before it, with 1 bad block and no
frame skipped in 14324 frames (25 broke when the transmitter was started again). 0 underruns.

**DVB-T with H.265** (stream type 0x24), 6 MHz, LibreSDR: QPSK 2/3, 16-QAM 2/3 and 64-QAM 3/4 play in VLC with the
TBS 5530; 0, 0 and 1 continuity errors.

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

**Wider channels and more modes** (16 Dec 2026, LibreSDR TX1 at -10 dB to PlutoSky R2 RX2, 435.25 MHz, live H.265):

| Mode | Frames | Skipped | Bad blocks |
|---|---|---|---|
| 1.7 MHz, each mode from QPSK 1/2 to 64-QAM 5/6 | about 550 each | 0 | 0 |
| 1.7 MHz 256-QAM 1/2; 3/4 | about 550 each | 5; 4 | 1; 0 |
| 3 MHz 16-QAM 2/3 | 1155 | 1 | 0 |
| 3 MHz 64-QAM 2/3 | 190 | 2 | 1 |
| 4 MHz QPSK 2/3; 16-QAM 2/3 | 891; 890 | 5; 1 | 0; 0 |
| 5 MHz QPSK 5/6 | 1130 | 13 | 5 |
| 6 MHz QPSK 2/3 | 2925 | 40 (1.4 %) | 2 |

At 6 MHz the thread that takes the symbols in needs 90 % of a processor; 16-QAM there lost 13 % of the frames before the
last change and is not recommended. `dvbt2_rx_load --hit` shows what a burst of interference does: blocks that are only
noise used to hold up the good ones behind them. Of 160 frames with 40 such hits 65 were decoded before, all 160 now
(2 MHz 16-QAM); 6 MHz QPSK 81 before, 155 now.

**Repeater with DVB-T2** (16 Dec 2026). PlutoSky R2 on 1265 MHz, 2 MHz 16-QAM 2/3, to the LibreSDR, which repeats on
435.25 MHz in 6 MHz to the TBS 5530, live H.265:

| In | Out | Received by the repeater | TBS 5530 |
|---|---|---|---|
| DVB-T | DVB-T2 16-QAM 2/3 | 200444 packets, 0 bad | 488173 packets, 0 continuity errors |
| DVB-T2 | DVB-T 16-QAM 3/4 | 343605 packets, 0 bad | 682760, 0 |
| DVB-T2 | DVB-T2 16-QAM 2/3 | 246084 packets, 0 bad | 488592, 0 |
| DVB-T2 | DVB-T 16-QAM 3/4, guard interval 1/4, with the H.265 test card as a second service | 262744 packets, 0 bad | 326007, 0 |

The transmitter keys up 0.14 to 0.24 s after the first packet. Receiver and transmitter together take 64 % of one
processor (of 200 %).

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
| `make test` in `app/dvbt` | 13 programs pass, among them H.265 in the multiplexer (257 checks), service tables for DVB-T2 (1555), codec detection (45), test card player and stop detection |
| `test/api_standard.sh`: switch DVB-T / DVB-T2 on both daemons | all checks pass |
| `fpga/dvbt/sim/run_checks.sh` | 217 lines pass; DVB-T lines unchanged |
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

- **Two damaged blocks every 4.2 s on the air (issue 65): fixed.** The watchdog of a receiver without a signal moved the
  receive oscillator by 15 MHz and back, and that disturbs the transmitter of the same board. It no longer does so while
  the board transmits. 1.7 MHz 64-QAM 2/3 into the TBS 5530: 186 damaged packets of 193993 before, 0 of 195039 after.
- **Minutes of bad blocks at 1265 MHz (issue 50): fixed.** When the frequency is off by a carrier or more, the search could
  settle one step beside the right offset and then miss again and again. 3 of 3 starts before, with 250 to 570 bad blocks in 11 s;
  14 of 14 good starts after, no bad block.
- **H.264 from NVENC was refused by RTMP (issue 33): fixed,** verified on the air.
- **Slow search for the frequency offset (issue 49): fixed.** A DVB-T2 receiver whose frequency is off tries one carrier
  after the other. Frames that were received before a step are now passed over instead of being decoded. At 2 MHz:
  7 s instead of 18 to lock 8 kHz off, 20 to 23 s instead of 38 and more at 20 kHz (search range 40), and no frame is lost
  after the lock. Locked over the air from -30 to +40 kHz; within 1 to 3 s for offsets of 2 kHz and less.
- **A cleared device name became `(null)` (issue 3): fixed.**
- **A width chosen before any frequency was lost; a receiver restarted in DVB-T2 at 1.7 MHz while the board transmits did
  not tune: both fixed** (56d3472), checked on boards. PlutoSky R2 without saved settings: 3 MHz chosen, still 3 MHz after
  a restart of the board. LibreSDR on the air in 1.7 MHz DVB-T2: its receive daemon restarted, came back on 435.25 MHz with
  the sample rate of 5535211, and the transmission went on with 0 underruns.

### Time interleaving (issue 65)

`t2_ti` 1 switches it on (off by default). LibreSDR at 435.25 MHz, 16 Dec 2026, H.265 program, 0 underruns in all runs:

| Mode | Receiver | Result |
|---|---|---|
| 2 MHz QPSK 2/3, 16-QAM 2/3, 64-QAM 3/4 | PlutoSky R2 | 40 s each, 0 bad blocks |
| 6 MHz QPSK 2/3, 16-QAM 2/3 and 3/4, 64-QAM 2/3 and 3/4 | TBS 5530 | 0 continuity errors after the lock |
| 8 MHz 16-QAM 2/3, 64-QAM 2/3 (26.5 Mbit/s) | TBS 5530 | 0 continuity errors after the lock |

- The TBS 5530 decodes two and three interleaver blocks per frame, but nothing at all when the frame has more than 2^19
  cells, in whatever number of blocks. The daemon therefore shortens the frame (to about 100 ms at 6 MHz).
- Interleaved frames at first took longer to build than they last at 6 MHz 64-QAM: the board muted itself after 15
  underruns, as it should. They now take 43 % of the time of a frame instead of 102 %.
- No test of what it gains against interference.

### T2-Lite (issue 54)

The code rates 1/3 and 2/5 exist only in the T2-Lite profile, so choosing one of them sends a T2-Lite signal (version
1.3.1). On paper they need 1 to 3 dB less signal than 1/2. The receiver finds the profile by itself (`t2.lite` of its status).

- Against GNU Radio: both rates in all four constellations, and one case with time interleaving: every stage and the
  signal are equal; our decoder returns the stream from GNU Radio's signal, also with noise (QPSK 1/3 at 2.5 dB SNR).
- LibreSDR to PlutoSky R2, 2 MHz, 435.25 MHz, H.265, 25 s each, MER 24 dB: QPSK, 16-QAM and 64-QAM at 1/3 and 2/5 and
  256-QAM 1/3: 0 bad blocks. 13 frames were skipped with 256-QAM, and 2 broke at the start of 64-QAM 1/3.
- LibreSDR to the TBS 5530: 6 MHz QPSK 1/3 and 16-QAM 2/5 with time interleaving, 1.7 MHz 16-QAM 1/3 and QPSK 2/5
  without: 0 continuity errors after the lock, H.265 found. The tuner was set to plain DVB-T2.
- QPSK 1/3 carries 0.97 Mbit/s at 2 MHz. The smaller H.265 test program for it had 0.5 Mbit/s.
- Not measured: how much weaker a signal may be in practice.

**Hardware decoder** (16 Dec 2026, issue 52, [hardware_decoder.md](hardware_decoder.md)). The first run on a board of the
FPGA file with the DVB-T2 decoder: LibreSDR RX1, signal from the PlutoSky R2 TX2 at -10 dB, 435.25 MHz, H.265 at
0.5 Mbit/s and null packets, MER 21 to 22.5 dB. The counts run from the lock to a moment before the carrier goes off.

| Mode | Frames | Blocks | Bad blocks, broken or skipped frames |
|---|---|---|---|
| 2 MHz 16-QAM 2/3 | 264 | 6619 | 0 |
| 6 MHz QPSK 1/2; 2/3 | 489; 284 | 19048; 11083 | 0 |
| 6 MHz 16-QAM 3/5; 2/3; 3/4; 5/6 | 480; 361; 336; 344 | 37951; 28512; 26527; 27164 | 0 |
| 6 MHz 64-QAM 2/3; 3/4; 5/6 | 280; 440; 448 | 33355; 52326; 53286 | 0 |
| 6 MHz 256-QAM 1/2; 3/5; 2/3 | 480; 480; 472 | 76351; 76308; 75059 | 0 |
| 6 MHz 64-QAM 2/3, guard 1/16 PP5; 1/8 PP3; 1/4 PP1 | 488; 472; 488 | 57076; 51497; 45396 | 0 |
| 6 MHz 256-QAM 2/3, 100 s of a longer run | 2128 | 338372 (2374004 packets) | 0 |

- The receive daemon needs 27 to 36 % of one processor at 6 MHz. In software one thread alone needed 90 % with QPSK, and
  16-QAM lost 13 % of the frames.
- The longer run was left on until its 285 s were over. After the carrier went off the counters showed 8 broken frames and
  5 bad blocks; they were not watched at that moment, so when these came is not known.
- A mode the decoder cannot do goes to the software: 6 MHz 16-QAM with time interleaving, where the software was too slow
  (147 of 284 frames broken).
- With the same FPGA file: DVB-T reception at 6 MHz 16-QAM 2/3, 213649 packets, 0 bad. Transmitting to the PlutoSky R2:
  2 MHz DVB-T2 16-QAM 2/3, 220 frames, 0 bad blocks; 6 MHz DVB-T 16-QAM 2/3, 80640 packets, 0 bad; no underruns, also
  in 6 MHz DVB-T2 64-QAM 2/3.
- This file has no Maia SDR core.

The PlutoSky R2 with its own decoder file, receiving on RX2 from the LibreSDR TX1 at -10 dB, 435.25 MHz, MER about 22.7 dB:

| Mode | Blocks | Bad blocks |
|---|---|---|
| 6 MHz QPSK 2/3; 16-QAM 2/3 | 15749; 25286 | 0 |
| 6 MHz 64-QAM 2/3; 5/6 | 37829; 48882 | 36; 255 |
| 6 MHz 256-QAM 3/5; 3/4 | 67405; about 56000 | 87; about 460 |
| 2 MHz 64-QAM 5/6; 256-QAM 2/3 | 18012; 17248 | 0 |

- The bad blocks came in bursts of 11 to 27 together with a dip of the MER to 15 to 17 dB. The same dip shows in DVB-T, so
  it is not the decoder: see the next points.
- Longer runs in the same direction (image of 56d3472, H.265 720p at 3.2 Mbit/s and null packets, 272 to 274 s each, from
  the lock to the end), MER about 23 dB. No broken or skipped frame within a run, no underrun at the transmitter:

  | Mode | Blocks | Bad blocks | Packets not delivered |
  |---|---|---|---|
  | 6 MHz 16-QAM 2/3, two runs | 337125; 337376 | 1; 3 | 1; 10 |
  | 6 MHz 64-QAM 2/3 | 505755 | 93 | 630 |
  | 6 MHz 256-QAM 2/3 | 656155 | 1784 | 12175 |

- At 64-QAM and 256-QAM the picture is disturbed now and then at this bench. The bursts come about every 31 s with 64-QAM 2/3 and every 20 s with 256-QAM 2/3, for a fraction of a second, with a dip of
  the MER. They are plain LDPC failures: no overrun and no lost record in the FPGA.
- The transmitter is not the cause: the TBS 5530 recorded 150 s of the same 256-QAM transmission, while the PlutoSky R2
  had its bursts, with 4 continuity errors, all in the first 0.2 % of the recording.
- Tried on the PlutoSky R2 with 256-QAM 2/3, and the bursts stayed: a fixed receive gain of 40 dB, the DC offset and
  quadrature tracking of the AD9363 off one by one and together, a frequency offset of 408 Hz, 1227 Hz and about 0 (by way
  of `xo_correction`), and, with 64-QAM, the Dashboard closed.
- **The cause is other transmitters near 433 MHz**, found with DVB-T 6 MHz 64-QAM 2/3 and the normal FPGA file, where the
  same bursts show as jumps of the Reed-Solomon corrections:
  - With nothing of ours on the air both boards hear a short two-tone signal on 432.94 and 433.05 MHz, often 30.7 s
    apart, as a wireless sensor sends. It is inside a 6 MHz channel on 435.25 MHz and outside a 2 MHz one.
  - Both also hear a carrier of 0.1 to 0.2 s every 17 to 24 s. Its place in the spectrum depends on the board and on the
    tuning, so it is probably far from the channel and folded in by the receiver. Its real frequency is not known.
  - Reception and spectrum logged together for 180 s on the PlutoSky R2: each of the 6 two-tone signals and 9 carriers
    falls together with a jump of the corrections or with damaged packets (20 of 2223041 in all).
  - The LibreSDR receiving its own transmission in the run before, with the same bursts at the PlutoSky: 2518495 packets, 0 corrections, so what it sends is clean.
  - The DVB-T2 runs were not logged with the spectrum; that their bursts have the same cause follows from the intervals.
  - A remedy is a channel without such signals, a filter or a better antenna position, or a stronger signal. DVB-T2 time
    interleaving may help, but the hardware decoder does not do it. None of this was tried.
- The Dashboard card for the choice of the FPGA file, on the PlutoSky R2 itself (port 8089): it shows the decoder in use,
  both buttons change the choice, and it asks for the restart.
- The installed image, started normally with the decoder chosen (`dvbt_t2fpga on`): PlutoSky R2 to LibreSDR, 6 MHz
  256-QAM 2/3, H.265 720p, 258 s: 4048 frames, 643548 blocks, 4515105 packets, 0 bad.
- A damaged decoder file: the board restarted by itself, came up with the normal FPGA file and reported `failed`.

## 7. Not verified

- A board that receives on 1265 MHz while it transmits on 435.25 MHz on the neighbouring connector: MER 6 dB instead
  of 26 on the PlutoSky R2, in DVB-T as well (issue 18). The LibreSDR repeater above is not affected.
- 10-minute runs with a weak signal.
- H.265 from OBS.
- The hardware decoder with weak signals.
- A remedy for the short interference near 433 MHz in a 6 MHz channel on 435.25 MHz (section 6, hardware decoder).
- Set-top boxes and any commercial receiver other than the TBS 5530.

## 8. Projects this builds on

GNU Radio (gr-dtv), gr-dvbt2, OnAir / zynqrx, the WW7ATS DVB-T project, tezuka_fw, Maia-SDR, Analog Devices and
FFmpeg. Who did what: [app/dvbt/CREDITS.md](../../app/dvbt/CREDITS.md).
