# DVB-T2 bench regression test

Repeatable over-the-air or cabled check of DVB-T2 with a commercial tuner and a
USRP B210, with the results that count as the baseline. It covers tests S0
(partly) and the 1.7 MHz part of S9 of the [validation plan](validation_plan.md).
Run it after any change to the T2 encoder, the L1 signalling, the transmit core
or the 1.7 MHz clock plan.

Last run: 14 Dec 2026, branch `feat/dvbt2` at `8b33e72`.

## 1. What is needed

| Item | Used for the baseline |
|---|---|
| Commercial tuner | TBS 5530 USB, Windows driver 2.1.0.3, set to "DVB-T/T2" with TBS's ChangeMode tool |
| Player | VLC 3.0.23 (64 bit) |
| Driver messages | Sysinternals DebugView, run as administrator |
| Signal source | USRP B210 (a clone with the 200T FPGA image), UHD 4.11, TX/RX port of RF A |
| Signal generator | Linux or WSL with GNU Radio 3.10, ffmpeg and g++ |
| Scripts | `tools/dvbt2_bench` |

**Transmitting:** every key-up needs the licensed operator's OK for the port,
frequency, width, level and time. On antennas stay inside the amateur band
(435.25 MHz at 6 MHz wide is 432.25 to 438.25 MHz). Frequencies of TV channels
are for a cable only. On a cable, use the attenuators of section 2 of the
validation plan.

## 2. Procedure

1. Make the signals. This also checks them and sends nothing:

   ```bash
   CALL=<your call sign> tools/dvbt2_bench/make_signals.sh /tmp/t2bench
   ```

   It must end with `all signals made and checked`. Copy the `.cs16` files to
   the PC with the B210.

2. Check the B210 without transmitting. The rate error must be near 0 ppm:

   ```bash
   python tools/dvbt2_bench/b210_play.py our2k_1.7.cs16
   ```

   A clone board needs `B210_FPGA=<image file>`.

3. Start DebugView as administrator with a log file. Close TBSViewer, VLC and
   anything else that uses the tuner:

   ```
   Dbgview.exe /k /v /t /l C:\bench\dbg.log
   ```

4. With the operator's OK, send one signal for about 45 s, starting at a low
   gain:

   ```bash
   python tools/dvbt2_bench/b210_play.py our2k_1.7.cs16 --transmit --mhz 435.25 --gain 72 --sec 45
   ```

5. After `ON AIR` is printed, tune the tuner from a second window:

   ```bash
   DBGLOG=/c/bench/dbg.log tools/dvbt2_bench/tbs_try.sh \
     "dvb-t2://frequency=435250000:bandwidth=1700000" /c/bench/our2k_1.7.ts 20
   ```

   Use `bandwidth=6` for 6 MHz.

6. Look at the recording: the call sign, the name of the signal and a running
   frame number are in the picture.

## 3. Pass criteria and baseline

Pass: `The DVBT2 signal Demod locked.` and `The DVBT2 signal TS locked.` within
1 s of `sony_integ_dvbt2_Tune`, and a recording with picture and sound.
Incomplete pictures before the first key frame (up to 14) are normal.

All signals are SISO, one PLP. The 2K ones are QPSK 2/3 with 16200-bit frames,
GI 1/32, PP4, no time interleaving, no rotation, T2 frames of 64 ms (6 MHz,
198 data symbols, 39 FEC blocks) and 63 ms (1.7 MHz, 46 data symbols, 9 FEC
blocks). The 8K one is 64-QAM 3/5 with 64800-bit frames, GI 1/16, PP8, extended
carriers, rotated, 3 time-interleaver blocks, high efficiency mode.

| Signal | Width | Demodulator locked after | TS locked after | Recorded by VLC | Result |
|---|---|---|---|---|---|
| `our2k` (this repository's encoder) | 6 MHz | 0.36 s | 0.37 s | 756 pictures, sound | **pass** |
| `our2k` | 1.7 MHz | 0.34 s | 0.35 s | 806 pictures, sound | **pass** |
| `gr2k` (GNU Radio, same mode) | 6 MHz | 0.34 s | 0.34 s | nothing (9 s try) | lock only |
| `gr2k` | 1.7 MHz | 0.36 s | 0.37 s | nothing, though the program was found | lock only |
| `gr8k` (GNU Radio, like a broadcast) | 6 MHz | 0.37 s | **no TS lock**, gave up after 0.8 s | nothing | open |
| `gr8k` | 1.7 MHz | not tested with the right width setting | | | open |

Why VLC recorded nothing from `gr2k` is not known. Both 2K signals are the same
to within rounding, so a difference in our encoder is not the reason.

Offline checks of the same signals (step 1), expected values:

| Check | Value |
|---|---|
| Our 2K encoder against GNU Radio, same input | -138 dB difference at both widths |
| 2K files decoded by `t2_rx_model` | all T2 frames, 0 bad FEC blocks, stream equal to the input |
| Occupied carriers | 1705 (2K), 6913 (8K) |
| 8K files | structure only: no decoder for 8K in this repository |

Levels at B210 gain 72 (bench antennas a short distance apart, 435.25 MHz):

| Where | Signal off | Signal on |
|---|---|---|
| AD936x RSSI on the LibreSDR (dB below full scale, smaller is stronger) | about 82 | 46 |
| `rflevel` in the TBS driver (its own units) | about -85800 | -66500 to -68600 |

The B210 reported 0 underruns, except 1 to 3 in three of the runs.
Its own recording of the 2K signals off the air (`--record 15`) decoded with 0
bad blocks: 1794 of 1794 at 6 MHz, 414 of 414 at 1.7 MHz. While recording, the
1.7 MHz output dropped by about 32 dB for an unknown reason: do not use
`--record` and the tuner in the same run.

## 4. Links between our own boards

Baseline of the same day. PlutoSky R2 TX2 at -10 dB to LibreSDR RX1, 435.25 MHz,
antennas, built-in test card. The B210 recordings were decoded offline with
`t2_rx_model`.

| Mode | B210 recording | LibreSDR live |
|---|---|---|
| DVB-T 2 MHz QPSK 2/3 | GNU Radio decoder: 20 of 4688 packets bad, cause unknown | MER 28 dB, 0 bad packets |
| DVB-T 6 MHz QPSK 2/3 | spectrum clean, not decoded | MER 28 dB; also received by the TBS 5530 with TBSViewer and VLC |
| DVB-T2 2 MHz QPSK 2/3 | 125 frames in a row, 0 of 1500 blocks bad | 0 bad blocks, but 27 to 29 % of the frames dropped |
| DVB-T2 2 MHz 16-QAM 2/3 | 125 frames in a row, 0 of 3125 blocks bad, 24.5 dB | 33 to 45 % of the frames dropped, MER reads 16 dB |
| DVB-T2 1.7 MHz QPSK 2/3 | 126 frames in a row, 0 of 1134 blocks bad | locked in two of three runs, 16 % of the frames dropped |

The dropped frames are from the receiver before the change for issue 60. With the
changed one (commit 4910a9b, 14 Dec 2026), which is the baseline from now on:

| Mode | On the air | Frames decoded | Skipped | Broken | Blocks bad | Processor |
|---|---|---|---|---|---|---|
| DVB-T2 1.7 MHz QPSK 2/3 | 283 s | 3969 | 0 | 10, at a retune by a client; then 0 in 3800 | 0 of 35721 | 75 % of 200 % |
| DVB-T2 2 MHz QPSK 2/3 | 140 s | 2191 | 0 | 0 | 0 of 26292 | 100 % |
| DVB-T2 2 MHz 16-QAM 2/3 | 150 s | 2296 | 3 | 0 | 0 of 57400 | 130 to 165 % |

When this is repeated, note `frames`, `frames_skipped`, `frames_broken` and
`resyncs` of `GET /api/status`: skipped = the processor is too slow, broken =
symbols lost before the program saw them. Close other clients of the receiver
first, or make sure that they do not tune it.

A change passes when no row gets worse. The target for the DVB-T2 rows is 0
dropped frames.

### PlutoSky R2 into the commercial tuner

14 Dec 2026, one run: TX2, 435.25 MHz, DVB-T2 1.7 MHz QPSK 2/3, -10 dB, the
board's own test card, antennas.

| Check | Result |
|---|---|
| Demodulator and transport stream lock | 6 of 6 tries, 0.34 to 0.38 s |
| Program and service name found | yes |
| Picture | **no**: the test card needs more than the channel carries (issue 67) |
| Signal for the whole run | **no**: it stopped after 59 s, when the board's receiver was switched to DVB-T2, while the page still said on air (issue 66) |

**Second run, same day, with the changed test card player (62.7 s on the air):**

| Check | Result |
|---|---|
| Lock | 3 of 3 tunes, 0.34 to 0.36 s |
| Picture and sound | yes: 25 s recorded by VLC, 1280x720 H.264 and MP2, 13980 packets without an error |
| Symbols sent | 54778 in 62.7 s, as expected |
| Receiver of the board switched to DVB-T2 at 61.5 s | **fail**: 15 underruns, muted 2 s later |

**Third run, same day, program version 07f7d5b (232 s on the air):**

| Check | Result |
|---|---|
| Receiver of the board switched to DVB-T2 at 15.5 s | **pass**: still on the air 217 s later |
| Underruns, stops, FPGA header and sequence errors | 0 |
| Symbols sent | 202861, 874 a second |
| Recorded by VLC on the tuner | 225 s without a break, 134550 packets without an error |

To repeat it:

1. Put the smaller cards on the board (`python tools/make_testcards.py --muxrate
   1000000 --host <board> --out cards --install`). Without them the daemon refuses this mode.
2. Expect a picture in VLC.
3. Set the board's receiver to DVB-T 6 MHz before keying. With the tuner locked,
   switch it to DVB-T2 1.7 MHz. Pass: the signal stays on, with no underruns and
   `fpga.stalls` 0. Going back to DVB-T on the air is refused (409), as it needs
   another sample clock.
4. Compare `symbols` in the session record of `/api/tx/status` with the time on
   air (1.7 MHz, GI 1/32: 874 symbols a second).

## 5. Traps found on this bench

- **1.7 MHz must be given to VLC in hertz:** `bandwidth=1700000`. The TBS driver
  converts only 4 to 8 from MHz. `bandwidth=1` and `2` are refused at once, with
  no message in VLC. 2 MHz is not a DVB-T2 width and cannot work.
- In DVB-T/T2 mode the driver tries DVB-T2 first and then DVB-T. After a failed
  try its log shows only DVB-T status.
- A tune request sent with a small program of our own (network provider, tuner
  and capture filter only) never reached the tuner, but the driver still
  answered "not locked". Check the log for `sony_integ_dvbt2_Tune` before
  believing a "no lock".
- VLC does not say whether the tuner locked. 0 bytes recorded is not proof of no
  lock. Use the driver log.
- The B210 must be plugged straight into the PC, not into a chain of hubs.
- The bench B210 sends a carrier in the middle of the channel, 5 dB under a 1.7 MHz signal at gain 72 and 1 dB under it
  at gain 50. The TBS 5530 locks all the same, our receiver does not (issue 61). Use `--lo-offset`.

## 6. Not covered yet

The LibreSDR as the source, other constellations, code rates, guard
intervals and frame lengths, time interleaving, HEVC, T2-Lite, 10 minute runs.
