# DVB-T2 and H.265: implementation plan for issue 5

Status: plan only (13 Dec 2026). No firmware, FPGA or daemon change has been
made for it, nothing was built, and no board was contacted.

This is the phased plan for cpicoto/tezuka_fw issue 5, "Add DVB-T2 and H.265
(HEVC) handling", on branch `feat/plutoskyr2-dvbt`. It has three companions
in this folder:

| File | What it is |
|---|---|
| `dvbt2_port_plan.md` | The detailed DVB-T2 design study of 10 Dec 2026: block-by-block transmit and receive chains, bit rates, the LDPC throughput table, API fields. This plan does not repeat it; section numbers below such as "port plan 6.1" point into it. |
| `validation_plan.md` | How each phase is proven: USRP B210 captures and replay, and commercial DVB-T2 receivers. |
| `issue_5_update.md` | The text put into the GitHub issue, and the list of sub-issues (issues 33 to 54). |

Every statement is one of three kinds, and the text says which:

- **Decided**: settled by the user, or fixed by the hardware or the standard.
- **Recommended**: my proposal, to be confirmed by the user or by a measurement.
- **Unknown**: not known today; the plan names the step that finds out.

Figures carry their basis: [repo] read in this tree, [given] supplied with
the task by the session that owns the boards, [std] ETSI EN 302 755 V1.4.1,
[pub] a published third-party figure with its source in section 11, [est] my
own estimate, not measured.

## 1. Summary

| Question | Answer | Kind |
|---|---|---|
| Order of work | H.265 first (no FPGA change), then T2 transmit, then T2 receive | Decided (issue 5) |
| Who receives T2 | The user's own boards for now; commercial T2 receivers serve as a check of the transmitter | Decided (user, 11 Dec, port plan 13) |
| First T2 receive target | 2 MHz, weak-signal modes | Decided (user, 11 Dec) |
| Profile | T2-Base, single PLP, SISO, 2K FFT, 16k FEC frames | Recommended |
| T2-Lite | Later, as signalling plus two code rates on the same hardware | Recommended |
| Bands and bandwidths | 70 cm and 23 cm; 6 MHz (standard), the scaled "2 MHz" (not standard) and standard 1.7 MHz | Decided (user, 13 Dec); how 1.7 MHz is clocked is still to be tried on a board |
| Transmit architecture | Coding and framing in the daemon, IFFT and guard interval in the existing FPGA core | Recommended |
| Receive architecture | Front end in the FPGA, LDPC in software on the ARM first | Recommended |
| Does a hardware LDPC decoder fit a Zynq-7020 next to the DVB-T receiver | No, by estimate. It needs a second bitstream that drops the DVB-T hardware receive FEC | Recommended, and Unknown until synthesized |
| Does software LDPC keep up | At 2 MHz QPSK probably; at 2 MHz 16-QAM only with a good signal; at 6 MHz no | Unknown until measured in phase T0 |
| Boards that run T2 | PlutoSky R2 and LibreSDR (Zynq-7020), transmit and receive. The Pluto+ (Zynq-7010) stays DVB-T only | Decided (user, 13 Dec) |
| H.265 and the HiDes receivers | The HV-120 decodes MPEG-2 and H.264 only, by its documentation: an H.265 program will show no picture on it. H.265 is therefore a per-transmission choice, not a new default | Decided by the hardware, pending a test on the user's unit |
| Existing T2 code in `app/zynqrx` | A usable FEC library (LDPC with a NEON decoder, BCH, interleavers, demapper); not a receiver | Assessed in section 3 |

The one result that changes the earlier study: the tree already contains a
tested software LDPC decoder for exactly these codes, written for this CPU.
The software receive back end therefore starts from working code, and the
phase T0 throughput measurement is a build and a benchmark, not a
development task.

## 2. Where we start

### 2.1 Boards

| Board | Address | FPGA | DVB-T today | Role |
|---|---|---|---|---|
| PlutoSky R2 | 192.168.1.158 | Zynq-7020 | receive + transmit, hardware FEC | the user's on-air station |
| LibreSDR | 192.168.1.156 | Zynq-7020 | receive + transmit, hardware FEC | bench repeater |
| Pluto+ | 192.168.1.130 | Zynq-7010 | transmit only, FEC in software | transmit only |

### 2.2 FPGA utilisation

Two sets of figures exist and they do not agree exactly. Both are totals;
neither splits the DVB-T cores from the rest of the design.

| Board | [given] with this task | [repo] last figures written in the tree |
|---|---|---|
| PlutoSky R2 | about 74 % LUT | 77.7 % LUT, 93 BRAM tiles (66.4 %), DSP 85.0 % (187 of 220), WNS +0.100 ns, WHS +0.015 ns |
| LibreSDR | about 80 % LUT, 175 DSP, 90 BRAM tiles | 83.8 % LUT, 93 BRAM tiles, DSP 90.5 % (199 of 220), WNS +0.111 ns, WHS +0.011 ns |
| Pluto+ | 84 % LUT | 14 016 LUT of 17 600 (80 %), 77 of 80 DSP, 54.5 of 60 BRAM |

[repo] sources: `fpga/dvbt/docs/qam_rx_port_plan.md` (the 4-bit Viterbi
builds, last table) and `fpga/dvbt/docs/vivado_integration.md` (Pluto+).
The difference is probably the receiver changes under review this week
(pull requests 7, 8, 28, 30, 32); I did not check which build each figure
belongs to. **Unknown**, and the first task of phase T0: one utilisation
report per board from the bitstream that is actually installed, with the
per-block split from `fpga/dvbt/scripts/fpga_util_hier.tcl`.

What both sets agree on:

- A Zynq-7020 has 53 200 LUT, 220 DSP and 140 BRAM tiles. At 74 to 84 %
  LUT, 9 000 to 14 000 LUT are unused, but timing is met by only 0.1 ns,
  so not all of that is usable. The earlier study takes about 88 % as the
  ceiling [est], which leaves 2 000 to 7 500 LUT for new logic.
- DSP is the scarce resource on the LibreSDR (21 to 45 free).
- The Pluto+ has 2 800 to 3 600 LUT, 3 DSP and 5.5 BRAM tiles free. Nothing
  that needs a multiplier or a memory fits there.

### 2.3 Software and tools already in the tree [repo]

- DVB-T 2K cores, QPSK to 64-QAM, Viterbi and Reed-Solomon in hardware
  (`fpga/dvbt/rtl`), with Verilator benches and the gr-dtv reference flow
  (`fpga/dvbt/sim/grdtv`: `grdtv_tx.py`, `grdtv_rx.py`,
  `make_qam_vectors.py`, `run_phase0.sh`).
- Daemons `dvbt_tx_daemon` and `dvbt_rx_daemon` (`app/dvbt/src`), the
  repeater multiplexer `dvbt_mux.h`, and since commit feaccde remote
  receivers as extra services.
- ffmpeg on the image, cut down to what the daemons use
  (`configs/plutoskyr2_dvbt_defconfig`). It already has the HEVC parser,
  the HEVC decoder and the bitstream filters `hevc_mp4toannexb` and
  `hevc_metadata`. It has no HEVC encoder, and no SRT protocol.
- The transmit daemon starts ffmpeg (as `ffmpeg_remux`) with H.264-only
  bitstream filters hard-coded in two places:
  `h264_mp4toannexb,h264_metadata=...` for RTMP ingest and
  `h264_metadata=...` for the browser path (`dvbt_tx_daemon.c`, the two
  `execl` calls). An HEVC stream cannot pass through these as they are.
- The multiplexer already treats stream type 0x24 (HEVC) as video
  (`mux_is_video()`), and copies the input's stream type to the output PMT.
- Test cards (`test_pattern.ts`, `test_smpte.ts`, `test_motion.ts`, and the
  aux card `app/dvbt/assets/aux_testcard.ts`) are H.264 files made on a PC
  by `tools/make_testcards.py` with libx264. The board never encodes video.
- The receiver page decodes video in the browser; the transmit page's
  browser camera path uses an H.264 encoder compiled to WebAssembly
  (`app/dvbt/wasm_h264`).

## 3. The DVB-T2 code already under `app/zynqrx`

Nobody had assessed these files. I read the headers and the structure of
the sources; I did not build or run them (this task builds nothing).

`app/zynqrx` is a DVB-S / DVB-S2 software demodulator for the Zynq's two
Cortex-A9 cores. Its README says it was cut out of a larger project,
"OnAir" (branch `dvb-arm`, commit 444d411), and reduced to the DVB-S/S2
receiver. It is GPL-3.0. The T2 files came along because DVB-S2 and DVB-T2
share their LDPC and BCH codes.

| File | Contents | State in this tree |
|---|---|---|
| `include/dect2/ldpc.h`, `src/ldpc.cpp` | LDPC for the 360-fold quasi-cyclic DVB codes: encoder; a plain min-sum decoder; a layered float decoder; a layered 8-bit decoder with a NEON kernel for 32-bit ARM (16 checks per vector); early stop, a stall test for frames that will not converge, a per-frame time limit | **Complete, and in use** by the DVB-S2 receiver |
| `include/dect2/t2fec.h`, `src/t2fec.cpp` | T2 data path: BCH encode and decode for both frame sizes; bit interleaver (parity and column twist) as index maps; QAM mapping and soft demapping for QPSK to 256-QAM, with and without rotation and cyclic Q delay, plus an exact reference demapper; cell and time interleaver, both directions; baseband scrambler; BBHEADER build and parse (normal and high-efficiency mode); CRC-8 | **Complete** (637 lines). The DVB-S2 receiver uses the LDPC and BCH parts; the T2-only parts (interleavers, rotated demapper) are compiled but nothing in this tree calls them |
| `include/dect2/t2fec_tables.h`, `src/t2fec_tables.cpp` | 14 LDPC address tables (six 64k rates; eight 16k rates including the T2-Lite 1/3 and 2/5), column-twist and demultiplexer tables, constellations, BCH polynomials. The file header says they were extracted from the gr-dvbt2 transmitter | **Complete** |
| `include/dect2/t2.h` | P1 carrier set, S1 and S2 patterns, FFT modes, guard intervals, sample rate per bandwidth including 1.7 MHz | **Header only**: no source file defines these tables here |
| `include/dect2/t2l1.h` | L1-pre and L1-post: fields, packing, CRC-32, the L1 FEC chain, encoder and decoder, P2 cell distribution | **Header only** |
| `include/dect2/t2pilots.h` | Pilot map for every FFT size and pattern PP1 to PP8, P2 and frame-closing symbols, tone reservation, pilot values | **Header only** |
| `include/dect2/t2gen.h` | A complete T2 frame generator (P1, P2, data symbols, real payload through the FEC chain) | **Header only** |
| `include/dect2/dvbt.h`, `src/dvbt.cpp` | A software DVB-T chain (2K and 8K, hierarchical modes), both directions | Complete; plain C++ on this CPU, described as slow |

What it is not: there is no T2 receiver here. P1 detection, symbol timing,
channel estimation, the frequency de-interleaver, the frame de-mapper and
the receiver loop are missing, and four headers describe code that was not
copied. The headers show that the parent project has all of it (generator,
L1, pilots). A project of that name is public under GPL-3.0-or-later
[pub, README read on a fork, section 11]: its README describes automatic
DVB-T2 reception including T2-Lite, short FEC frames and 1.7 MHz, and a
command-line decoder that reads IQ files. **Unknown**: whether the public
tree matches the commit `app/zynqrx` was cut from, and whether it handles
2K at 6 MHz. Checking both is a half-day task in phase T0; the commit
history of `app/zynqrx` is by F5OEO, the upstream author of this
firmware, who can be asked (open question 8).

Verdict:

- **As a software receiver: no.** About the second half of a T2 receiver
  is present (everything after the frame de-mapper), none of the first.
- **As the FEC library for the daemons: yes, and this is the main use.**
  The LDPC decoder is the expensive part of the software back end, and it
  exists, tuned for this CPU, with the right tables for all six T2-Base
  16k rates and the two T2-Lite ones. BCH, both interleavers, the demapper
  and baseband framing are also there. This replaces most of the code the
  earlier study expected to write for `dvbt2_tx.h` and `dvbt2_rx.h`.
  It is C++20 and the daemons are C, so it is linked as a library behind a
  small C interface or run as a helper process; that is a phase T0 choice.
- **As a reference model: partly.** Its tables come from gr-dvbt2, so it is
  not independent of gr-dtv on table content. Its algorithms are
  independent code, which makes it a useful second opinion for the
  interleavers and the demapper once it is checked against gr-dtv.
- It settles one open point of the earlier study: `dvbs_ldpc_tables.cpp`
  states that the DVB-S2 and T2 tables are identical except normal 2/3 and
  short 3/5.

A measured data point comes with it [repo, `app/zynqrx/README.md`]: on the
Zynq the whole DVB-S2 receiver decodes QPSK 2/3 at 0.5 Msym/s (1.0 Mbit/s
of coded bits) "at the edge of real time" on two cores, 0.5 dB above
threshold, and LDPC is named as one of five main costs, below the 22 % and
19 % of the two largest. If LDPC is at most 19 % of 2.6 CPU-seconds per
Msym/s, the decoder handles at least 4 Mbit/s of coded bits per core near
threshold [est, derived from those two figures; the README does not state
the LDPC share]. That is consistent with the earlier study's 2 to 5 Mbit/s
guess and is the number phase T0 replaces with a measurement.

## 4. Decisions that gate feasibility

Details and standard references are in the port plan, sections 2 and 6.

### 4.1 Profile: T2-Base, with T2-Lite later

- **Recommended: T2-Base** (P1 signals T2_SISO), built so that T2-Lite is
  an addition and not a second design.
- T2-Lite is a subset of T2 for low-power receivers: 16k FEC frames only,
  two extra low code rates (1/3 and 2/5), and a ceiling of 4 Mbit/s on the
  transport stream [std Annex I]. Our hardware choice (2K, 16k) is legal in
  both profiles. T2-Lite then costs two LDPC tables, which are already in
  `t2fec_tables.cpp`, two demultiplexer tables, and the other P1 code.
- Why not T2-Lite first: the 4 Mbit/s ceiling excludes most 6 MHz modes,
  and whether a given consumer receiver accepts a T2-Lite-only signal is
  **Unknown** (validation plan, part 2).

### 4.2 FFT size: 2K only

- **Recommended: 2K.** It has the same 1 705 carriers and the same four
  guard intervals as DVB-T 2K, so guard-interval sync, both FFT cores, the
  guard-interval inserter and the x3 filters carry over unchanged.
- Any other size needs a second FFT configuration, which costs DSP and
  block RAM that the LibreSDR does not have. 1K is not allowed in T2-Lite.
- Cost: consumer broadcasts use 8K to 32K, so 2K is the least exercised
  mode in consumer receivers. It is in the standard and in the DVB
  verification streams (VV010-2KFFT), but whether every box handles it is
  **Unknown** until tested.

### 4.3 Bandwidths

T2 uses the DVB-T sample-rate rule, 8/7 of the channel width, for 5 to
8 MHz; 1.7 MHz has its own rate, 131/71 MS/s [std Table 65].

| Channel | Sample rate | On our boards | Standard T2? | Consumer receiver |
|---|---|---|---|---|
| 6 MHz | 48/7 MS/s | as today, full duplex | yes | should lock (the user is in a 6 MHz country, most boxes are sold for 7 and 8 MHz: check per model) |
| "2 MHz" | 16/7 MS/s | as today (x3 filters), full duplex | **no** | will not lock: no receiver offers 2 MHz |
| 1.7 MHz | 131/71 MS/s | AD936x at 3 x 131/71 with the existing x3 filters; duplex only with another 1.7 MHz channel [est, not tried] | yes | only receivers whose chip and firmware offer 1.7 MHz |
| 5, 7, 8 MHz | 40/7, 8, 64/7 MS/s | simplex, AD936x rate changed | yes | yes |

- **Decided**: the scaled 2 MHz mode is the working mode between the
  user's boards (answer of 11 Dec).
- What "2 MHz is not a T2 bandwidth" means in practice: a 2 MHz T2 signal
  from this firmware is a 6 MHz T2 signal clocked three times slower. It
  is 1.90 MHz wide with carriers 1 116 Hz apart. Only an SDR-based
  receiver (another board, or a capture) can decode it. Commercial
  receivers can check the transmitter only at 6 MHz, or at 1.7, 5, 7 or
  8 MHz. The validation plan uses a capture replayed three times faster to
  put the very same samples in front of a commercial receiver.
- **Recommended**: 6 MHz and scaled 2 MHz in the first transmit version.
  Standard 1.7 MHz only if a receiver the user owns takes it; it is a
  clock-plan change in the daemon, to be tried on a board, with no RTL.

### 4.4 PLPs, constellations, code rates for a first version

| Item | First version | Kind |
|---|---|---|
| PLPs | one, transport stream input, normal mode | Recommended (the gr-dtv reference transmitter has the same limit) |
| Antennas | SISO | Recommended |
| FEC frame | 16k (16 200 bits) | Recommended: a 64k decoder needs four times the memory |
| Code rates | 1/2, 3/5, 2/3, 3/4, 4/5, 5/6 | Recommended |
| Constellations, transmit | QPSK, 16-QAM, 64-QAM, 256-QAM | Recommended (software mapping, no cost) |
| Constellations, receive | QPSK and 16-QAM in the software back end; 64-QAM and 256-QAM only with the hardware back end | Recommended |
| Rotation | off by default; transmit can enable it; receive in software only | Recommended |
| Guard interval and pilots | GI 1/32 with PP4 as default; the other 2K pairs selectable | Recommended |
| Time interleaver | off, or one FEC block per interleaver block | Recommended; consumer-receiver acceptance **Unknown** |
| Frame length | about 60 ms (200 symbols at 6 MHz, 60 at 2 MHz) | Recommended, for fast lock after key-up |
| Not planned | MISO, multiple PLPs, FEF, TFS, PAPR reduction, 64k frames, FFT sizes other than 2K | |

### 4.5 The LDPC decoder: does it fit, does it keep up

This decides whether T2 receive exists at all, so it is stated per option.
Rates the decoder must take in (coded bits, port plan 2.4): 3.3 / 6.7 /
10 Mbit/s at 2 MHz and 10 / 20 / 30 Mbit/s at 6 MHz for QPSK / 16-QAM /
64-QAM.

| Option | Covers | Cost | Fits Zynq-7020? | Fits Zynq-7010? | Basis |
|---|---|---|---|---|---|
| A. Software on the ARM (`ldpc.cpp`, 8-bit NEON) | 2 MHz QPSK; 2 MHz 16-QAM with a good signal | 0 LUT; most of one CPU core near threshold | yes, no FPGA change for the decoder | no receiver on this board | [est] from [repo] figures, section 3 |
| B. Hardware, 15 lanes at 100 MHz | all of 2 MHz; 6 MHz to 16-QAM at full iterations, 64-QAM with fewer | 4 000 to 7 000 LUT, 12 to 20 BRAM, no DSP, plus about 1 500 to 2 000 LUT for demapper and de-interleaver | not next to the DVB-T receive FEC; yes in a second bitstream without it | no | [est], port plan 6.1; no decoder was synthesized |
| C. Hardware, 30 lanes | 6 MHz to 256-QAM | 7 000 to 12 000 LUT, 14 to 24 BRAM | only if the second bitstream has the room | no | [est] |
| D. Fully parallel | far more than needed | 40 000 LUT or more | no | no | [est] |

Plain statements:

- Every hardware figure in that table is a guess built on totals. No
  decoder has been synthesized for these devices and the tree has no
  per-block utilisation of today's bitstreams. Section 11 lists published
  third-party sizes as a sanity check; they are for other decoders and
  other devices.
- With today's bitstream at 74 to 84 % LUT and 0.1 ns of slack, option B
  does not fit beside the DVB-T receiver on either Zynq-7020 [est].
  Removing the DVB-T hardware receive FEC (Viterbi, Reed-Solomon, the
  Forney de-interleaver) frees the room; how much exactly is **Unknown**
  until the per-block report of phase T0.
- The Zynq-7010 cannot hold any T2 receiver. It cannot hold the DVB-T one.
- Option A needs no FPGA resources for decoding but shares two CPU cores
  with the transmit coding, the multiplexer, ffmpeg and the web server. A
  T2-to-T2 repeater in software is the worst case and may not hold.

### 4.6 Options, and the recommendation

| Option | What it is | For | Against |
|---|---|---|---|
| 1. Transmit only first | T2 transmit in today's bitstream on all three boards | small FPGA change (400 to 800 LUT, no DSP, no BRAM [est]); useful alone with commercial receivers; gives the signal source for everything after | no T2 link between boards yet |
| 2. Software LDPC on the ARM | FPGA front end, decoding in the daemon | reuses `ldpc.cpp`; matches the 2 MHz-first answer; no second bitstream if the front end fits | 2 MHz QPSK, perhaps 16-QAM; front end is 3 500 to 6 000 LUT and 6 to 14 DSP [est], tight on the LibreSDR |
| 3. Separate `dvbt2` bitstream | hardware LDPC in place of the DVB-T hardware receive FEC, chosen at boot | the only way to 6 MHz T2 receive | a reboot to change standard; a T-in / T2-out repeater still works, T2-in at 6 MHz needs this bitstream; the highest-risk work |
| 4. One bitstream, core selected at run time | both hardware receivers present | best to use | does not fit by estimate; re-examine with real numbers |
| 5. Bought IP core | a commercial T2 demodulator or LDPC core | saves the riskiest work | licence cost and a licence that does not fit a GPL firmware; no vendor publishes sizes for 7-series, and the one full-rate DVB-S2 decoder with public figures (section 11) is about 42 000 LUT, most of the device |

**Recommended path: 1, then 2, then decide on 3.** Transmit first on all
boards. Then the receive front end with software LDPC for 2 MHz, in
today's bitstream if the phase T0 report shows it fits, otherwise in a
first `dvbt2` bitstream. The hardware decoder is a separate decision,
taken only if 6 MHz receive is wanted and after an out-of-context
synthesis of the decoder alone.

## 5. Phases

Each phase lists what must be true to start (entry) and what must be shown
to finish (exit). "Board step" means a step that needs the user's yes in
the window of the session doing it, and the user's OK before any
transmitter keys. Effort is focused working time, [est] throughout.

### Phase H: H.265 pass-through (1 to 2 weeks, no FPGA change)

Entry: none. It can start now and does not touch the FPGA work under
review.

| Step | Work |
|---|---|
| H1. Ingest and PMT | Find the video codec of an incoming stream and choose the ffmpeg bitstream filters to match (`hevc_mp4toannexb`, `hevc_metadata=aud=insert`), in place of the hard-coded H.264 ones. RTMP carries HEVC only as "enhanced RTMP": OBS Studio has sent HEVC that way since 29.1 (at first to YouTube only), and ffmpeg gained it during 2023 (patches for the FLV side in June, the RTMP protocol side in September). Whether the image's ffmpeg accepts it on its listening RTMP port, and which OBS versions offer it for a custom server, is **Unknown** and is the first thing to test on a PC build with the same options. MPEG-TS over UDP or TCP on port 5000 needs no container change. PMT stream type 0x24 on output. SRT is asked for in the issue but ffmpeg on the image has no SRT protocol: adding it enlarges the image and the network-facing code, so it is a separate yes/no (open question 7). |
| H2. Test cards | `tools/make_testcards.py --codec hevc` (libx265 on the PC): the three transmit cards and the aux card as H.265, same PIDs and rates, plus low-rate versions for the modes H.265 makes possible (for example 1.0 Mbit/s). Selection in the API and pages. The board does not encode: a Cortex-A9 cannot encode HEVC in real time, and no encoder is on the image. |
| H3. Repeater multiplexer | Host tests in `app/dvbt/test` with an HEVC program: PCR/PTS mapping, the directory table, default-audio ordering, aux video on 0x641/0x644 with an HEVC input, a mix of H.264 and HEVC services, remote-receiver feeds carrying HEVC. |
| H4. Pages | Show the codec on the receiver, repeater and Dashboard pages; detect whether the browser can decode HEVC and say so; fall back to stream statistics. Optional: a still picture every few seconds made on the board with the HEVC decoder that is already in ffmpeg (CPU cost **Unknown**, measure before promising it). The browser camera path stays H.264. |
| H5. Receivers | Find out which receivers in use decode HEVC, and write it down (validation plan, tests H1 to H3). The HiDes HV-120 is documented as MPEG-2 and H.264 only, so the pages must warn before an H.265 program goes out on a channel that HiDes receivers watch. |

Exit:

- Host: the daemon's ingest tests pass with H.264 and HEVC inputs on every
  input path; the multiplexer tests pass with HEVC; no change in the
  H.264 results.
- Board step: an HEVC stream from OBS or ffmpeg is transmitted over DVB-T
  and decoded by one HEVC-capable receiver, 10 minutes with 0 bad packets;
  an H.264 stream still behaves as before; the repeater passes an HEVC
  program with the aux card.
- Documented: which receivers decode HEVC and which do not.

Risk: low. The open points are the RTMP variant and receivers that take
DVB-T but have only an H.264 decoder.

#### Phase H status (13 Dec 2026, branch `feat/dvbt2`)

Host side written and tested; nothing loaded on a board.

- Only the RTMP input needed a codec decision: every other input (TS on
  port 5000, test card files, aux input, feeds, repeater) never passes
  through ffmpeg, and the multiplexer already carried stream type 0x24
  and copies the descriptors.
- RTMP: ffmpeg needs its bitstream filter before it has seen the
  publisher, and the wrong one makes it exit. The daemon starts with the
  last publisher's codec (H.264 at boot), reads the codec from ffmpeg's
  log and restarts once with the other chain
  (`hevc_mp4toannexb,hevc_metadata=aud=insert`). A publisher that changes
  codec has to connect twice. The H.264 chain is unchanged.
- `app/dvbt/src/dvbt_codec.h` reads the codec from the PAT and PMT of the
  transmitted (and received) stream. New status fields: `video_codec`,
  `video_stream_type`, `video_pid`, `hevc_on_air`, `rtmp_codec` on the
  transmitter, the first three on the receiver, `es[].codec` in the mux
  status, `pids.video_codec` and `pids.aux_video_codec` on the repeater.
- Pages: codec display, a statistics fallback when the browser cannot
  decode HEVC, a warning that the HiDes HV-120 is H.264 only.
- `tools/make_testcards.py --codec hevc` (also `--aux`, `--muxrate`);
  HEVC cards get their own file names and are not in the repository.
- Checks: `make test` in `app/dvbt` passes, with two new tests
  (`tb_codec` 41 checks, `tb_mux_hevc` 257 checks: PMT, PCR and PTS of
  HEVC programs, aux hand-over between codecs, mixed services, overload,
  codec change). On the PC, ffmpeg 6.1.1 took HEVC over RTMP on its
  listening port with the daemon's argument list, and libx265 cards went
  through the mux code with no continuity or decode error.
- Not checked: the daemon's own RTMP thread (the restart was exercised in
  a copy of its loop), the ffmpeg of the image, the daemons on ARM, OBS
  as publisher, any real receiver. Validation tests H1 to H3 are open.

### Phase T0: T2 reference chain, measurements, decisions (1.5 to 2.5 weeks)

Entry: none for the PC work; the per-block utilisation report needs the
Vivado machine free and the receiver pull requests settled, so that the
figures describe the bitstream that will be extended.

Work (port plan 9, phase 0, with these changes):

- gr-dtv T2 transmitter script, Python reference model, golden vectors,
  as in `fpga/dvbt/sim/grdtv`.
- Build `app/zynqrx`'s `ldpc.cpp` and `t2fec.cpp` on the host; check the
  encoder, interleavers and mapper bit-exact against gr-dtv dumps. This
  both validates the library and gives the second reference.
- Try the public OnAir command-line decoder on a gr-dtv file in the
  first-version mode (2K, 16k frames, 48/7 MS/s). If it decodes, it is
  the independent reference decoder for every capture test.
- Board step, RF muted: decoder throughput for the six 16k rates at
  threshold and at threshold plus 3 dB, with the daemons running;
  transmit-chain cells per second; DMA at the symbol-mode data rate.
- Utilisation report per board with the per-block split.
- A first cabled test with a gr-dtv signal from the B210 into the
  commercial receivers the user has (validation plan, test S0). This needs
  no firmware and answers the receiver questions before any is written.

Exit: the reference chain decodes every first-version mode; the three
measurements and the utilisation split are written into this document in
place of the estimates; the decisions of section 4 are confirmed or
changed with the user; the receivers' behaviour at 2K, 16k, 6 MHz and
short frames is known. Nothing ships.

Risk: low.

#### Phase T0 status (13 Dec 2026, branch `feat/dvbt2`)

Done on the PC (WSL, GNU Radio 3.10.9.2), nothing on a board:

- `fpga/dvbt/sim/grdtv/grdtv_t2_tx.py`: the gr-dtv T2 transmitter for the
  first-version mode (2K, 16k frames, one PLP, the six code rates, four
  constellations, the 2K guard interval and pilot pairs, rotation and time
  interleaver optional). It writes every stage of the chain to files.
- `fpga/dvbt/sim/grdtv/t2_fec_check.cpp`: `app/zynqrx`'s T2 library, built
  on the host, against those files. Mode adaptation, BB scrambler, BCH,
  LDPC, bit interleaver, mapper and cell/time interleaver equal gr-dtv's
  output bit for bit. With noise added about 2 dB above threshold, the
  library's receive direction (cell de-interleaver, demapper, 8-bit LDPC
  decoder, BCH) returns every BB frame.
- `app/dvbt/src/dvbt2_frame.h`: our frame builder, a C header in the style
  of `dvbt_tx_fec.h`, for the transmit daemon. From the PLP cells of one
  T2 frame it makes the L1-pre and L1-post signalling (fields, CRC-32,
  BCH, 16200-bit LDPC, shortening, puncturing, mapping), the frame of
  cells with the L1 cells spread over the 8 P2 symbols and the dummy
  cells, the frequency interleaver, the 1705 carriers of each symbol with
  P2, scattered, continual and edge pilots (the input of the IFFT), and
  the P1 symbol. 2K, SISO, one PLP, no PAPR reduction; it does not depend
  on `app/zynqrx`.
- `fpga/dvbt/sim/grdtv/t2_frame_check.cpp`: that header against the stage
  files. L1-pre, L1-post, frame mapper and frequency interleaver equal
  gr-dtv's cell for cell; the symbols after pilot insertion (through an
  IFFT in the check; the FPGA has its own), the guard interval and P1
  agree with gr-dtv's samples to 8e-7, which is single precision rounding
  in gr-dtv's IFFT.
- `app/dvbt/src/dvbt2_tx.h` and `dvbt2_tx.cpp`: the whole software
  transmit chain behind a C interface for the daemon. One call per T2
  frame takes the transport stream bytes of that frame and returns its
  cells in transmission order: BB frames in normal mode, BB scrambler,
  BCH, LDPC, bit interleaver, mapper, rotation, cell and time interleaver
  (the `app/zynqrx` library), then the frame builder.
  `fpga/dvbt/sim/grdtv/t2_tx_check.cpp` feeds it the transport stream
  gr-dtv was given and compares with gr-dtv's cells after its frequency
  interleaver: equal, with no difference at all, in every case. It
  cross-compiles for the Zynq with the board SDK (not run there).
- `app/dvbt/src/dvbt2_rx.h` and `dvbt2_rx.cpp`: the software receive back
  end, the counterpart of `dvbt2_tx.h`. `dvbt2_rx_l1()` decodes L1-pre and
  L1-post from the cells of the 8 P2 symbols and returns the whole
  configuration; `dvbt2_rx_frame()` takes the equalized cells of a frame
  to 188-byte packets (frequency de-interleaver, frame de-mapper, cell
  and time de-interleaver, soft de-mapper, LDPC, BCH, BB frames).
- `fpga/dvbt/sim/grdtv/t2_rx_model.cpp`: a reference receiver for
  simulation around that back end (P1 search by correlation, FFT, channel
  from the P2 pilots). Given only gr-dtv's samples it finds the guard
  interval, reads the mode from the L1 signalling and returns the
  transport stream gr-dtv was fed, byte for byte, in every case, clean
  and with white noise. This is the model the transmit core's output is
  to be judged with in phase T1. With `--track` (14 Dec 2026) it also
  takes captures: a carrier offset of up to 12 carrier spacings, a
  sample clock tens of ppm off, any level, 16-bit samples (`--cs16`).
  Tested only on our own samples impaired by `t2_impair.py` (six cases
  in the matrix, down to 4 dB SNR); no real capture has been through it,
  and it expects the T2 sample rate and a channel that does not change
  within a frame.
- `fpga/dvbt/sim/grdtv/t2_tx_model.cpp`: transport stream to samples with
  our chain and no GNU Radio; its samples equal gr-dtv's to 6e-7.
- `fpga/dvbt/sim/grdtv/run_t2_phase0.sh` runs all of it over 46 cases: 24
  constellation and rate pairs, rotation for each constellation, time
  interleaver with 1 and 3 blocks, the 200-symbol frame of the plan, the
  six 2K guard interval and pilot pairs (four of them with a frame
  closing symbol), L1-post in QPSK, 16-QAM and 64-QAM, and four
  loop-backs of our transmitter into our receiver for the options gr-dtv
  does not make. Result: 46 passed, 0 failed. The checks do fail when
  they should (one bit or one cell changed in a dump; a wrong code rate
  in the L1-post; noise 3 dB below threshold; a damaged P2 symbol).

What this settles: the library is usable as the coding half of the
transmit daemon and as the software back end, for every 16k mode of the
plan, and the whole transmit chain from transport stream to samples now
exists in our code and equals gr-dtv's. What it does not:

- Equal to gr-dtv is not the same as accepted by a receiver. No
  independent decoder has seen the signal yet: the OnAir decoder trial
  and test S0 (TBS5530, set-top boxes) are not started.
- Where the header departs from gr-dtv there is no outside reference:
  T2 version 1.2.1 and 1.3.1 in the L1-pre (gr-dtv writes 1 for what it
  calls 1.3.1) and L1-post scrambling. The loop-backs show only that our
  transmitter and our receiver agree with each other on them. High
  efficiency mode is not built; both sides refuse it.
- Our receiver decoding gr-dtv's signal is a second witness for gr-dtv's
  side of the standard only as far as the two share nothing: the LDPC and
  BCH tables of `app/zynqrx` come from the same lineage as gr-dtv's, and
  the L1 tables in `dvbt2_frame.h` were taken from gr-dtv's source.
- The chain has not been timed on the Zynq. On the PC, one thread, a
  frame of 8 + 200 symbols (64.4 ms of signal at 6 MHz, 193 ms at 2 MHz)
  takes 9.3 ms to build in QPSK 1/2 and 13.5 ms in 16-QAM 2/3. That is
  only 5 to 7 times faster than real time at 6 MHz on a desktop
  processor, and a Cortex-A9 is far slower than that, so 6 MHz on the
  Zynq is in doubt until measured and the chain will need optimising
  (the bit interleaver and mapper work a bit at a time today). `t2_tx_check
  - --bench N` is the benchmark to run on a board with RF muted.
- The decode side has no Zynq figure either (the PC does about 40 Mbit/s
  of coded bits per thread in QPSK 1/2 at 3 dB); the utilisation split
  and the board benchmarks are not started.

Frame figures of the first-version mode at 6 MHz, GI 1/32, PP4, from the
reference transmitter: a frame of 8 P2 and 200 data symbols lasts 64.4 ms
and carries 40 FEC blocks in QPSK (4.32 Mbit/s at rate 1/2) or 80 in
16-QAM (13.1 Mbit/s at rate 2/3).

### Phase T1: T2 transmit (2 to 3 weeks)

Entry: T0 exit; symbol-mode word format chosen; the ARM transmit chain
measured fast enough for at least 2 MHz.

Work: transmit coding and framing in the daemon on top of the FEC
library; L1 signalling; "symbol mode" input and the P1 record in
`dvbt_tx_core.v`; the `standard` field and the `t2` object in the API,
presets and pages; a rate function shared by the daemon and the pages;
bitstreams for the three boards.

Exit:

- Simulation: the daemon's chain bit-exact against gr-dtv in every mode;
  the transmit core's output decodes in the reference model at every
  guard interval, 6 and 2 MHz; all DVB-T checks unchanged.
- Three bitstreams meet timing; utilisation deltas recorded.
- Board steps: validation plan tests B1 to B4 (B210 capture decodes) and
  S1 to S6 (a commercial receiver plays the test card at 6 MHz); 10
  minutes without underrun at the highest supported mode; a DVB-T in,
  T2 out repeater runs.

Risk: low to medium: ARM throughput at 6 MHz, and commercial receivers'
tolerance for 2K, short frames and no time interleaving.

Ships as: T2 transmit on all three boards.

#### Phase T1 status (13 Dec 2026, branch `feat/dvbt2`)

The FPGA part is written and passes in simulation. The daemon part is
written and builds, and was run on the PC without an FPGA; its transmit
path has never run.

- `fpga/dvbt/rtl/dvbt_tx_core.v`, `dvbt_tx_axi.v`: symbol mode behind
  `CTRL[14]`, announced by `CAP_VER` bit 6. Word format and levels are in
  `fpga/dvbt/docs/t2_symbol_mode.md`; the packing functions are in
  `app/dvbt/src/dvbt2_symword.h`.
- Change from the port plan: P1 is not a raw time-domain record. The
  record carries the P1 spectrum at half scale and the core runs it
  through the IFFT as one more symbol, without guard interval, doubled at
  the read-out. A raw path would have needed a second read port on a
  block RAM or would depend on the unknown latency of the Xilinx IFFT.
  The cost is a P1 exact to about 1 LSB (-67.8 dB) instead of bit exact.
  `FFT_CFG` stays at its DVB-T value.
- `fpga/dvbt/sim/run_checks.sh`: ALL PASS, including 24 new symbol mode
  cases (four guard intervals at 1x and x3, windows, gaps and
  back-pressure, a DMA stop in mid frame, stray and missing records,
  through the AXI registers, against gr-dtv's samples). Error vector
  -73.4 dB at 1x and -70.8 dB at x3. The DVB-T results are unchanged.
- The exit criterion in simulation is met for one mode: the core's
  output samples (16-QAM 2/3, GI 1/32, 1x and x3), given to
  `t2_rx_model` with only a P1 search, return gr-dtv's transport stream
  byte for byte, clean and with noise 12 dB down.
- Not done: synthesis, utilisation and timing (the logic is counted from
  the source at about 23 flip-flops and 130 to 200 LUT, no DSP, no block
  RAM); the real Xilinx IFFT (rounding, overflow on the P1 spectrum,
  latency: the bench model is exact); anything on a board. The DMA must
  carry 22 MB/s at 6 MHz, and the core buffers only about 2 ms.
- Stale since this change: the transmit register map in
  `fpga/dvbt/docs/vivado_integration.md` and `fpga/dvbt/README.md`.
- `app/dvbt/src/dvbt2_mod.h`: the modulator the daemon calls. Packets in
  one by one, the DMA words of a whole T2 frame out when its last byte
  arrives. It picks the frame for a bandwidth (pilot pattern by guard
  interval, data symbols for about 64 ms, as many FEC blocks as fit) and
  gives the exact transport stream rate. `t2_mod_check` reads its words
  as the core does and `t2_rx_model` decodes them: five modes from 1 to
  8 MHz in `run_t2_phase0.sh`, which now passes 57 of 57.
- `dvbt_tx_daemon.c`: a `standard` setting (`dvbt` / `dvbt2`) with
  `t2_modulation`, `t2_rate`, `t2_pp`, `t2_frame_ms` on
  `POST /api/tx/start`, saved with the RF preferences; bandwidth and
  guard interval are shared with DVB-T. The rate function returns the T2
  rate, so the multiplexer and the status follow. At key-up in T2 the
  daemon sets `CTRL[14]`, opens 8 DMA blocks of about 10 ms and cuts the
  word stream into them. A bitstream without `CAP_VER` bit 6 is refused
  with a message. Status: `standard` and a `t2` object.
- `tx_standalone.html`: standard selector with T2 constellation and code
  rate; the T2 rate is shown once the daemon reports it.
- Build: the daemon now links C++ (`dvbt2_tx.cpp` and three sources of
  `app/zynqrx`); `package/dvbt` passes `CXX` and the path and depends on
  a C++ toolchain. Cross-compiled with the SDKs of `plutoskyr2_dvbt` and
  `libre_dvbt`; no image was built.
- Checked on the PC only: `make test` passes; the daemon, started without
  an FPGA, takes the T2 settings, reports the rate (21.71 Mbit/s for
  64-QAM 3/4 at 6 MHz), saves and restores them, refuses key-up for lack
  of the T2 bitstream and goes back to DVB-T.
- Speed (14 Dec 2026): the library's BCH and LDPC encoders work a bit at
  a time and were most of the transmit time. `dvbt2_tx.cpp` now has a
  byte-wise BCH and an LDPC encoder on 360-bit words, checked against the
  library at every open (it falls back to the library if they differ,
  and `t2_tx_check` fails if that happens), and the word packing no
  longer rounds in double precision. Output unchanged: the matrix still
  passes 51 of 51 and the transmit core bench still passes. On the PC,
  one thread, a 64 ms frame at 6 MHz now takes 5 to 9 ms (QPSK 1/2 to
  256-QAM 5/6), from 10 to 28 ms. What is left is mostly per cell (five
  passes over the frame's cells in floating point), not per bit; if the
  Zynq needs more, the next steps are to carry the cells as 16-bit words
  from the mapper on, and to use the second core.
- `app/dvbt/test/dvbt2_bench.cpp`, built as `dvbt2_bench` and installed
  in `/usr/bin` of the DVB-T images: times the transmit chain and the
  software receive back end for all 24 modes as a share of real time, on
  whatever processor it runs on, with no FPGA and no RF. This is the
  measurement of sub-issue 41; it has only been run on the PC, where the
  transmit chain needs at most 14 % of one core at 6 MHz and the receive
  back end 20 to 80 % for most modes (more for 256-QAM at low rates,
  where its noise margin is too small).
- Leftovers of sub-issues 45 and 50 (14 Dec 2026): in T2 the NIT of the
  multiplexer carries a T2_delivery_system_descriptor (long form, one
  cell, centre frequency) under the L1 NETWORK_ID; session record, access
  log and presets carry the standard; `GET /api/tx/modes` lists the modes
  and rates of a standard; the repeater page has an output standard
  control (input stays DVB-T, the multiplexer adapts the rate); the
  webcam page shows the standard and never changes it; a frequency
  change in T2 forces a new key-up. New host test `tb_si_t2`. Checked on
  the PC only: host tests, daemon without FPGA, pages in a browser with
  T2 support faked. No receiver has read this NIT.
- Receive front end, sub-issue 47, simulation part (14 Dec 2026):
  `rtl/dvbt2_rx_core.v` (decimator, `dvbt2_p1_detect.v`, `gi_sync.v` in a
  new T2 frame mode, external 2K FFT, `dvbt2_eq.v`) sends one record of
  1706 words per symbol: the carriers divided by a channel estimate made
  from the P2 pilots, with a channel power byte each. Software
  (`dvbt2_rxword.h`) fits one complex factor and a phase slope per symbol
  from its pilots; the per-symbol correction was moved out of the FPGA
  because sample clock drift within a frame broke it there. Details and
  proposed registers: `fpga/dvbt/docs/t2_rx_front_end.md`.
  `run_checks.sh` section 8 (41 lines; 113 in all, all passing, DVB-T
  lines unchanged): 8 modes clean, noise, frequency and timing offset,
  echoes, 20 ppm clock error, gr-dtv samples; loss against `t2_rx_model`
  at most 0.5 dB. Limits: P1 is detected, not decoded (software sets the
  guard interval and whole-carrier offset); the channel must hold still
  for a frame; only 32-symbol frames were tested; not wired into
  `dvbt_rx_axi.v`, not synthesized (about 23 multipliers by source count,
  tight on LibreSDR), not on a board.
- Receive software, sub-issue 48, host part (14 Dec 2026):
  `app/dvbt/src/dvbt2_demod.h` takes the front end's word stream in
  pieces of any size and gives out whole 188-byte packets: record
  search, pilot fit, L1 on the P2 symbols of every frame, change of
  mode, loss of the mode after 8 frames without L1, packet alignment,
  status counters. `test/dvbt2_demod_check.c` runs it on words recorded
  by the bench (`tb_t2_rx_core --rec`); in `run_checks.sh`: three modes
  back to back with junk between, 16 frames, 3 mode changes, output
  equal to the transmitter's input. The receive daemon has a DVB-T2
  mode (`rx_t2_run` in `dvbt_rx_daemon.c`): `standard` in
  `POST /api/config` (or `-2`), CTRL bit 16 and registers 0x4C to 0x5C
  when CAP_VER bit 7 is set, its own DMA block size, the search (next
  guard interval while the correlator does not lock, then whole carriers
  of offset 0, +1, -1 ... 3 either way while L1 does not decode), loss
  of signal, `standard` and a `t2` object in `/api/status`, and a
  Standard control with L1 read-out on the receiver page. Tested on the
  PC only, with `-2 -i` on words recorded from the bench: output equal
  to the transmitter's input, status fields correct. Never run against
  the FPGA. The registers are in `dvbt_rx_axi.v` (simulation):
  `ENABLE_T2` parameter, CTRL bit 16, CAP_VER bit 7 (0x000700FF),
  0x4C to 0x5C; the T2 blocks share the decimator, `gi_sync` and the FFT
  with DVB-T, and a change of mode resets the core by itself.
  `tb_t2_rx_axi.cpp` (section 9 of `run_checks.sh`, 130 lines in all,
  all passing) drives the wrapper over AXI-Lite and decodes its DMA
  words with `dvbt2_demod.h`, including DVB-T, then T2, then DVB-T in
  one run. Not synthesized: `ENABLE_T2` defaults to 1, about 23
  multipliers by source count, which may not fit the LibreSDR
  (`DVBT_RX_ENABLE_T2=0` in the build environment leaves them out). Known
  limits: decoding is in the DMA thread, so a mode the processor cannot
  keep up with loses records and drops frames; the standard is not
  saved over a restart; no last-good memory of guard interval and
  offset.
- Sub-issue 53, host part (14 Dec 2026): in DVB-T2 at 1.7 MHz the
  modulator and the transmit daemon use the standard's sample rate,
  131/71 MHz (the AD9363 at 3 x that, 5.535211 MS/s, with the x3
  filter); DVB-T at 1.7 MHz keeps 8/7 x 1.7. One matrix case. Not tried
  on a board; the receive side at 1.7 MHz is not done.
- Receive back end on two cores (14 Dec 2026): `dvbt2_rx_set_threads`
  shares the FEC blocks of a frame (demapper, LDPC, BCH) over threads;
  the receive daemon uses the processors there are (two on the Zynq),
  `dvbt2_bench --threads N` times it. Output identical with 1, 2 and 4
  threads. On the PC two threads take 25 % of real time where one takes
  45 % (16-QAM 2/3, 6 MHz).
- Receive without losing frames (issue 60, 14 Dec 2026). The receiver did
  everything in one thread, one step after the other: words out of the
  uncached DMA memory one by one, pilot fit, L1 of every frame, then the
  whole frame's FEC blocks. While a frame was decoded nothing was received.
  Now the FEC blocks are decoded in a thread of their own with up to 4
  frames waiting (`dvbt2_demod_set_async`); records are copied out of the
  DMA memory whole; L1 goes through its decoder only when its cells differ
  from those of a frame before; pilot fit, QPSK and 16-QAM demapper and the
  LDPC input are loops for the vector unit, without divisions (the
  Cortex-A9 has no divider) and without branches on the random signs.
  A decoder that is too slow now skips whole frames (`frames_skipped`)
  and one gap in the words costs one frame (`resyncs`).
  `test/dvbt2_rx_load.cpp` (in `make test`) plays a signal through a model
  of the DMA at a multiple of its speed. On two processors of the PC,
  without AVX2, times the speed of the signal, before and after:
  1.7 MHz QPSK 2/3 20 and 60, 2 MHz QPSK 2/3 16 and 46, 2 MHz 16-QAM 2/3
  11 and 20. On the LibreSDR: 2.0, 1.5 and 1.2 times. Over the air, from
  the PlutoSky R2: 0 of 2191 frames lost at 2 MHz QPSK, 3 of 2299 at
  2 MHz 16-QAM, 0 of the last 3800 at 1.7 MHz QPSK.
- Open in the daemon: the T2 path from key-up to DMA has never executed.
  A frame is modulated in one burst on the real-time thread while the DMA
  queue (80 ms) drains, so the burst must stay well under that; on the PC
  it is 9 to 14 ms per 64 ms frame, on the Zynq unknown. In mux mode the
  NIT still carries the DVB-T delivery descriptor. The session log and
  the presets name the DVB-T modulation. The repeater and camera pages
  have no T2 control (they leave the standard as set).

### Phase T2: T2 receive, front end with software LDPC (3 to 4 weeks)

Entry: T1 exit (it is the signal source); measured decoder throughput of
at least 3.3 Mbit/s coded with the daemons running (2 MHz QPSK); the
utilisation report shows where the front end goes (today's bitstream or a
first `dvbt2` one).

Work: P1 detection; guard-interval sync that coasts through P1; a T2
variant of the pilot equalizer; cell records over DMA; L1 decoding, frame
de-mapping and frequency de-interleaving in the daemon (the parts the
library lacks), then the library's de-interleavers, demapper, LDPC and
BCH; `standard`, the `l1` status object, lock stages and counters in the
receive daemon and page.

Exit:

- Simulation: gr-dtv's and our transmitter, QPSK and 16-QAM, all rates
  and guard intervals; cells equal to the integer model; thresholds within
  1.5 dB of the standard's figures.
- Board steps: validation plan tests R1 to R6 (B210 as reference
  transmitter); 2 MHz QPSK 1/2 and 3/4 between two boards for 10 minutes
  with 0 bad packets; CPU load recorded; DVB-T reception and the repeater
  unaffected.

Risk: medium: new DSP in a design at 85 to 90 % DSP use, and CPU budget.

Ships as: T2 receive at 2 MHz on the two Zynq-7020 boards.

### Phase T3: hardware LDPC back end (4 to 6 weeks, only if 6 MHz receive is wanted)

Entry: the user asks for 6 MHz T2 receive; a go/no-go gate passed first:
the decoder alone synthesized out of context for the Zynq-7020 with its
size and speed measured.

Work and exit: port plan 9, phase 3. The `dvbt2` bitstream replaces the
DVB-T hardware receive FEC with the T2 one; the image, updater and
Dashboard learn to select a bitstream.

Risk: high: fit and timing are both uncertain until built.

#### Phase T3 status (14 Dec 2026, branch `feat/dvbt2`)

The gate of sub-issue 51 is passed for the decoder alone.
`fpga/dvbt/rtl/dvbt2_ldpc_dec.v` (layered normalised min-sum, 40 of the
360 checks of a layer in parallel, six 16k rates selectable at run time,
6-bit LLRs in, bytes out) was placed and routed out of context for
xc7z020clg400-1 with Vivado 2023.2 at an 8.5 ns clock: 6201 LUT, 5635
flip-flops, 27.5 block RAM tiles, no DSP, timing met with 0.454 ns to
spare (about 124 MHz). At 100 MHz it does 22 or more iterations on every
frame of 256-QAM at 6 MHz (about 42 Mbit/s coded); at the existing
50 MHz FEC clock it does not (10 to 13). Loss against the software float
decoder at 20 iterations: at most 0.15 dB at a frame error rate of 1e-2
(integer model, bit-exact with the RTL; BPSK with white noise).
`sim/run_t2_ldpc.sh` checks the tables, lint, and the RTL against the
model bit for bit; `run_checks.sh` section 10 runs it without the frame
error rate step. Details: `fpga/dvbt/docs/t2_ldpc_decoder.md`.

What it means: next to the whole DVB-T design the LUTs are too tight
(LibreSDR about 94 %, PlutoSky R2 about 89 % before the demapper and
de-interleavers), so the decoder belongs in the separate `dvbt2`
bitstream, as planned. Not done: integration (a clock of about 100 MHz,
two FIFO crossings, the demapper and de-interleaver in front), a
bitstream, a board. The -1 speed grade was used; out-of-context timing
has no neighbours.

The chain in front of the decoder exists in simulation (sub-issue 52,
`fpga/dvbt/rtl/dvbt2_rx_be.v`, `fpga/dvbt/docs/t2_rx_back_end.md`):
per-symbol correction with a phase slope term, data cell extraction,
frequency de-interleaver, frame de-mapper and cell de-interleaver folded
into the write address of one cell memory, soft demapper and bit
de-interleaver writing straight into the decoder (which gained a
random-access LLR port), LDPC on its own clock. Software keeps L1 (from
the P2 records, passed on unchanged), writes the mode into the back end,
and does BCH, de-scrambling and de-framing on records of kLdpc bits.
`sim/run_t2_be.sh` (54 lines, all passing; section 11 of
`run_checks.sh`) checks the tables and maps against the software exactly,
each block against its model, and the whole chain to a transport stream
equal to the transmitter's input: eight modes QPSK to 256-QAM, noise,
20 ppm sample clock error, carrier offset, echo. Loss against the
all-software chain: 0 dB at QPSK 1/2 and 64-QAM 3/4, 0.25 dB at 256-QAM
3/4 (one noise realisation per point). Out of context on xc7z020-1,
without the decoder: 3518 LUT, 2582 flip-flops, 13.5 block RAM tiles,
20 DSP, timing met at 16 ns and 10 ns. With the decoder that is about
9700 LUT, 41 tiles and 20 DSP for the back end.

Not done: the AXI registers and the DMA mux in `dvbt_rx_axi.v`, the
100 MHz clock, constraints for the two new FIFO crossings, the software
side (a parser for the 0xD2B records and the BCH tail of
`dvbt2_rx_frame` as a function of its own; the bench has a copy), a
bitstream, a board. Limits: no rotated constellations (those stay on the
software path), time interleaving off or one FEC block per TI block,
rates 4/5 and 5/6 not run through the whole chain.

Since then (15 Dec 2026) the first two of those exist. The wrapper has
the back end behind `ENABLE_T2_BE` (default 0): input `dclk`, registers
0x60 to 0x78, CAP_VER bit 8 (0x000801FF), the change between symbol
records and the back end's stream made between records;
`tb_t2_rx_axi_be.cpp` is section 12 of `run_checks.sh` (210 lines in
all, all passing, the earlier 189 unchanged). The software side is
`dvbt2_demod_be.h` and `dvbt2_rx_block` (the BCH tail shared with the
frame decoder), tested on recordings of the RTL chain
(`app/dvbt/test/dvbt2_demod_be_rec.sh`, 7 lines), and the receive daemon
enables the back end once it is locked on a mode the hardware can do,
falling back to software otherwise. The daemon's register definitions
were compared with the wrapper's table but the two have never run
together. The tcl and xdc changes have not been read by Vivado.

First bitstreams with DVB-T2 (14 Dec 2026, Vivado 2023.2, sources dd622f1,
`ENABLE_T2=1`, `ENABLE_T2_BE=0`, hardware DVB-T FEC on; run on both boards the
same day and committed as their `dvbt.xsa`, see `verified_results.md`):

| Board | LUT | Block RAM tiles | DSP | WNS | WHS |
|---|---|---|---|---|---|
| LibreSDR | 44484 (83.6 %) | 102 (72.9 %) | 200 (90.9 %) | +0.152 ns | +0.036 ns |
| PlutoSky R2 | 41266 (77.6 %) | 102 (72.9 %) | 188 (85.5 %) | +0.100 ns | +0.029 ns |

Both meet timing, so the T2 receive front end fits on the LibreSDR too.
The hardware back end does not fit beside the DVB-T receiver (it needs
20 DSP and 41 tiles; the LibreSDR has 20 and 38 left): it stays for a
separate `dvbt2` bitstream, which exists since 15 Dec 2026 (without the
Maia core) and ran on the LibreSDR on 16 Dec: see
[hardware_decoder.md](hardware_decoder.md). On the LibreSDR design `report_exceptions`
shows the transport stream FIFO rule of `dvbt_cdc.xdc` applied, and the
`dclk` connection of `integrate_dvbt_rx.tcl` ran.

### Phase T4: completion (2 to 3 weeks, by need)

T2-Lite signalling and rates 1/3 and 2/5; standard 1.7 MHz; rotation in
the receiver; automatic standard detection; user documentation.

### Order and totals

H and T0 can run in parallel: they share no files. T1, T2 and T3 are in
series. About 5 to 8 weeks to H.265 and a shipped T2 transmitter; about
8 to 12 weeks to T2 receive at 2 MHz; 14 to 20 weeks if the hardware
decoder is built. These are estimates for focused work and were not
derived from any schedule.

## 6. What changes where

| Area | Phase H | Phase T1 | Phase T2 | Phase T3 |
|---|---|---|---|---|
| `app/dvbt/src/dvbt_tx_daemon.c` | codec detection, filters | T2 chain, `standard` | - | - |
| `app/dvbt/src/dvbt_rx_daemon.c` | codec in status | - | T2 back end, `l1` | back-end selection |
| `app/dvbt/src/dvbt_mux.h`, tests | HEVC tests | rate function | - | - |
| `app/dvbt/web`, `Dashboard` | codec display | standard selector | L1 panel | bitstream selector |
| `tools/make_testcards.py`, assets | HEVC cards | - | - | - |
| `fpga/dvbt/rtl` | none | symbol mode in the TX core | P1, sync, T2 pilots, cell output | demapper, de-interleaver, LDPC |
| `fpga/dvbt/sim` | none | T2 benches | T2 benches | T2 benches |
| FEC library (from `app/zynqrx`) | none | encoder side | decoder side | golden model |
| Bitstreams | none | 3 | 2 | 2 (`dvbt2`) |

The FPGA files of phases T1 to T3 are the ones the receiver pull requests
are changing now. T1 should start from the branch after those are merged.

## 7. Resource estimates in one place

All [est] unless marked. LUT / DSP / BRAM tiles.

| Addition | Size | Boards |
|---|---|---|
| H.265 | none | all |
| T2 transmit, symbol mode | 400 to 800 / 0 / 0 | all three, including the Zynq-7010 |
| T2 receive front end (P1, pilots, cell output) | 3 500 to 6 000 / 6 to 14 / 5 to 8 | Zynq-7020 only; tight on the LibreSDR |
| T2 hardware back end, 15 lanes | 5 500 to 9 000 / 0 / 20 to 28 | Zynq-7020, second bitstream |
| Freed by dropping the DVB-T hardware receive FEC | **Unknown** | phase T0 report |

For scale [repo, `doc/fpga_usage.md`]: the DVB-S2 encoder in the stock
design takes 4 888 LUT and 16 BRAM tiles, and the whole DVB-T receive core
with its FFT about 20 400 LUT (`doc/plutoplus_dvbt.md`).

## 8. Risks

1. LDPC decoder fit and timing on the Zynq-7020 (phase T3). Held back
   behind a synthesis gate; software decoding first.
2. No per-block utilisation today; two sets of totals that differ.
   First task of T0.
3. Commercial receivers may reject 2K, 16k frames, short frames, no time
   interleaving, or 6 MHz. Tested with a gr-dtv signal in T0, before any
   firmware is written.
4. ARM budget: transmit coding at 6 MHz, receive decoding at 2 MHz, the
   multiplexer and ffmpeg on two cores. Measured in T0 and T2.
5. DSP and timing margin for the receive front end on the LibreSDR.
6. The receive reference is our own model; gr-dtv has no T2 receiver.
   Mitigated by the FEC library as a second implementation, the DVB
   verification streams, and commercial receivers.
7. HEVC over RTMP depends on the ffmpeg version on the image and on the
   sender using enhanced RTMP. HEVC over DVB-T is invisible to HiDes
   receivers, which are the installed base.
8. Collisions with the receiver pull requests and the multiplexer work
   now in flight on the same files.
9. Licences: gr-dtv and `app/zynqrx` are GPL-3.0 and `package/dvbt` is
   GPL-3.0+ (`package/dvbt/dvbt.mk`), so linking the library into the
   daemons is compatible. A bought IP core would not be.

## 9. Open questions for the user

1. Which boards must run T2, and in which direction: T2 transmit on all
   three, T2 receive on the PlutoSky R2 and the LibreSDR? Is the Pluto+
   in scope for T2 transmit?
2. Which commercial T2 receivers do you own (make and model), and are you
   willing to buy one or two reference receivers from the shortlist in the
   validation plan?
3. Bands and bandwidths for T2: 70 cm and 23 cm, 2 and 6 MHz as today? Is
   standard 1.7 MHz of interest, given that it is the narrow mode
   commercial receivers can decode?
4. Is a second bitstream (`dvbt2`, selected at boot) acceptable on the
   Zynq-7020 boards if 6 MHz T2 receive is wanted later?
5. Is 256-QAM wanted on transmit?
6. May phase T0 run CPU and DMA benchmarks on a board with RF muted, and
   on which board?
7. H.265 ingest: is SRT needed, or are RTMP and MPEG-TS over UDP/TCP
   enough?
8. May the public OnAir project (the parent of `app/zynqrx`, GPL-3.0)
   be used as a source for the missing T2 pieces (generator, L1, pilots)
   and as an independent decoder for captures? Do you want its author
   asked which commit matches the copy in this tree?
9. Where should these documents live: committed under `doc/dvbt2/` on a
   branch, with the issue linking to them?

## 10. Answers from the user (13 Dec 2026)

Given in this session's window. Where they differ from the text above,
they take precedence; sections 4 to 7 still describe the three-board
option for reference.

| Question | Answer | Effect |
|---|---|---|
| 1. Boards | The two Zynq-7020 boards only | No T2 work on the Pluto+: two bitstreams per phase instead of three, and the transmit chain need not fit the Zynq-7010. Phase T1's exit criteria apply to the PlutoSky R2 and the LibreSDR |
| 2. Receivers owned | A TBS5530 USB box (Sony CXD2878; the vendor lists T2 and T2-Lite, 1.7 to 8 MHz, FFT 1K to 32K) and set-top boxes (make and model not given yet) | Test S0 starts with the TBS5530 (validation plan 9.2a); the set-top box models are still needed to know chip, bandwidth menu and HEVC support |
| 2. Purchase | A Linux USB tuner and an HEVC set-top box with manual tuning | Validation plan 9.2, ranks 1 or 2 and 4 or 5 |
| 3. Bands and bandwidths | 70 cm and 23 cm, 2 and 6 MHz, plus standard 1.7 MHz | Standard 1.7 MHz moves from phase T4 into phase T1 for transmit (clock plan of section 4.3, to be tried on a board) and into phase T2 for receive. Test S9's 1.7 MHz part moves to T1 with it |
| PlutoSky R2 amplifier | Under 1 W | About 80 dB of total attenuation for the cabled bench (validation plan, section 2) |
| 23 cm downconverter | There is one (model not given) | Test S8 uses it |
| 9. Documents | Committed under `doc/dvbt2/` on branch `doc/issue-5-dvbt2-hevc-plan` and pushed; issue 5's body replaced by the tracking text with links | Done on 13 Dec |

Still open: questions 4 to 8 of section 9, the make and model of the
set-top boxes, and the downconverter's model and local-oscillator
frequency.

## 11. Sources

Read for this plan:

- Issue cpicoto/tezuka_fw 5.
- This tree at feaccde: `app/zynqrx` (README, headers under
  `include/dect2`, `src/ldpc.cpp`, `src/t2fec.cpp`,
  `src/t2fec_tables.cpp`, Makefile), `app/dvbt/src` (ingest and
  multiplexer code), `configs/plutoskyr2_dvbt_defconfig`,
  `tools/make_testcards.py`, `fpga/dvbt/README.md`, `fpga/dvbt/docs`,
  `fpga/dvbt/sim/grdtv`, `doc/plutoskyr2_dvbt.md`, `doc/libre_dvbt.md`,
  `doc/plutoplus_dvbt.md`.
- `dvbt2_port_plan.md` in this folder, including its own source list
  (ETSI EN 302 755 V1.4.1, ETSI TS 102 831 V1.2.1, GNU Radio gr-dtv,
  drmpeg/gr-dvbt2, aicodix/ira).
- Web sources are listed with the published figures below and in the
  validation plan.

Published figures used as a sanity check (none is for our device or for
a decoder of the size we need; no published size was found for any
DVB-T2 demodulator or 16k-only LDPC decoder on 7-series parts, and no
published software LDPC speed on a Cortex-A9, A7 or A53):

| What | Figure | Source | Read or secondary |
|---|---|---|---|
| Commercial DVB-S2/S2X LDPC + BCH decoder, all rates, both frame sizes, Xilinx 7-series and others | about 42 000 LUT, 287 RAMB18; up to 290 Mbit/s at 30 iterations | <https://sworld.com.au/products/lcd01d.html> | read |
| Research LDPC decoder, DVB-T2 part, Virtex-6 | 33 839 LUT, 12 336 FF; 62 Mbit/s | <https://www.researchgate.net/publication/261495846_FPGA_prototyping_of_an_ASIP_LDPC_decoder_for_the_DVB-T2_standard> | secondary |
| Layered decoder for DVB-S2/T2/C2, Virtex-5 | 90 Mbit/s at 200 MHz, 20 iterations; size not retrieved | <https://www.researchgate.net/publication/251572918_Implementation_of_an_LDPC_decoder_for_the_DVB-S2_-T2_and_-C2_standards> | secondary |
| DVB-S2 encoder chain (phase4ground dvb_fpga), UltraScale+ | about 6 500 LUT, 20 RAMB, 64 DSP in total; LDPC encoder 1 017 LUT, BCH encoder 1 397 LUT | <https://github.com/phase4ground/dvb_fpga> | read |
| aicodix/ira, open VHDL vector decoder, with a DVB-T2 16k table for 15 lanes | no size or speed published | <https://github.com/aicodix/ira> | read |
| xdsopl/LDPC, open C++ decoder with all T2 tables and a NEON path | no ARM timing published | <https://github.com/xdsopl/LDPC> | read |
| AMD LDPC Encoder/Decoder core | 7-series listed; DVB codes not listed; price on request; evaluation licence times out | <https://www.amd.com/en/products/adaptive-socs-and-fpgas/intellectual-property/ef-di-ldpc-enc-dec.html> | read (product page) |
| DVB-T2 demodulator and LDPC/BCH decoder cores for licence | listings exist, no figures without registration | <https://design-reuse.com/sip/dvb-t2-demodulator-and-ldpc-bch-decoder-ip-52602> | read |

What these say: decoders built for 60 to 290 Mbit/s and 64k frames take
34 000 to 42 000 LUT, most of a Zynq-7020. Our need is 3 to 30 Mbit/s
with 16k frames only, which should be several times smaller, but nobody
has published such a design. The 4 000 to 7 000 LUT of option B stays an
estimate until the synthesis gate of phase T3.

Other sources:

- OnAir (parent of `app/zynqrx`), README on a public fork:
  <https://github.com/bellx2/OnAir>
- HEVC over enhanced RTMP: OBS Studio 29.1
  (<https://www.phoronix.com/news/OBS-Studio-29.1>), ffmpeg RTMP commit of
  September 2023
  (<https://ffmpeg.org/pipermail/ffmpeg-cvslog/2023-September/138697.html>)
  and FLV demuxer patch of June 2023
  (<https://lists.ffmpeg.org/pipermail/ffmpeg-devel/2023-June/310362.html>);
  search summaries only.
- HiDes HV-120 codecs: see the validation plan, section 13.

Not verified:

- Nothing here was built, synthesized, simulated or run.
- Every size, speed and effort figure marked [est].
- Which build the two sets of utilisation totals belong to.
- The LDPC share of the CPU time in the `app/zynqrx` measurement.
- The ffmpeg version on the image and its enhanced RTMP support (the
  Buildroot tree was not read).
