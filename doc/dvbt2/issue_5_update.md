# Issue 5: proposed text and sub-issues

Part A was put into issue 5 as its body on 13 Dec 2026 at the user's
request. The sub-issues of part B were created the same day as issues
33 to 54, in table order (row 1 is issue 33, row 22 is issue 54), and are
linked from issue 5 as its sub-issues.

How Markdown "attachments" work on GitHub: an issue can carry uploaded
files, but an uploaded `.md` is a download, not a readable page, and it
does not follow later edits. The usual way is to commit the documents and
link to them from the issue. The text below assumes they are committed
under `doc/dvbt2/` on branch `doc/issue-5-dvbt2-hevc-plan`; change the
branch in the links to `feat/plutoskyr2-dvbt` once it is merged there.

There are two ways to use the text: replace the issue body with part A
(the issue becomes the tracking issue), or keep the body and post part A
as a comment. I recommend replacing the body, because the checklist in the
current body is superseded by the sub-issues.

---

## Part A: issue body

Title (unchanged): Add DVB-T2 and H.265 (HEVC) handling

```markdown
Add H.265 (HEVC) handling to the DVB-T firmware (`feat/plutoskyr2-dvbt`), and DVB-T2 transmission and reception on the two Zynq-7020 boards (PlutoSky R2 and LibreSDR). The Pluto+ (Zynq-7010) stays DVB-T only.

This is the tracking issue. The work is planned in three documents:

- [Implementation plan](https://github.com/cpicoto/tezuka_fw/blob/doc/issue-5-dvbt2-hevc-plan/doc/dvbt2/implementation_plan.md): phases with entry and exit criteria, the decisions that gate feasibility, resource estimates, open questions.
- [Validation plan](https://github.com/cpicoto/tezuka_fw/blob/doc/issue-5-dvbt2-hevc-plan/doc/dvbt2/validation_plan.md): USRP B210 capture and replay tests, and tests with commercial DVB-T2 receivers.
- [DVB-T2 port plan](https://github.com/cpicoto/tezuka_fw/blob/doc/issue-5-dvbt2-hevc-plan/doc/dvbt2/dvbt2_port_plan.md): the block-by-block design study behind the plan.

## Why

- DVB-T2 needs several dB less signal than DVB-T at the same bit rate (LDPC and BCH coding), which matters on weak repeater paths.
- H.265 roughly halves the video bit rate for the same picture. It leaves room in a 2 MHz channel and in the repeater multiplex, and it is what makes T2's low-rate modes useful.

## What is settled

- Order: H.265 first (no FPGA change), then T2 transmit, then T2 receive.
- T2 is for links between our own boards for now; commercial T2 receivers are used to check the transmitter.
- First T2 receive target: 2 MHz.
- Boards: PlutoSky R2 and LibreSDR. Bands 70 cm and 23 cm; 6 MHz, the scaled 2 MHz, and standard 1.7 MHz.

## What is proposed

- Profile: T2-Base, one PLP, SISO, 2K FFT, 16k FEC frames, QPSK to 64-QAM (256-QAM on transmit), code rates 1/2 to 5/6. T2-Lite later.
- 2 MHz is not a DVB-T2 bandwidth, so commercial receivers can check the transmitter only at 6 MHz or 1.7 MHz, or through a capture of the 2 MHz signal replayed three times faster.
- Transmit: coding and framing in the daemon, IFFT in the existing FPGA core. Small FPGA change.
- Receive: front end in the FPGA, LDPC in software on the ARM first (2 MHz). A hardware LDPC decoder is needed for 6 MHz; by estimate it does not fit next to the DVB-T receiver and would go in a second bitstream. It is built only if 6 MHz receive is wanted, and only after the decoder alone has been synthesized.
- The tree already has a software LDPC/BCH/interleaver library for these codes under `app/zynqrx` (from the DVB-S2 receiver); the plan reuses it.

## Phases

| Phase | Content | Ships |
|---|---|---|
| H | H.265 pass-through: ingest, PMT 0x24, test cards, repeater multiplexer, pages, receiver check | yes |
| T0 | T2 reference chain, measurements, decisions; first test of commercial receivers with a GNU Radio signal | no |
| T1 | T2 transmit at 6, 2 and 1.7 MHz | yes |
| T2 | T2 receive at 2 MHz, software LDPC, Zynq-7020 boards | yes |
| T3 | Hardware LDPC back end, second bitstream, 6 MHz receive | only if wanted |
| T4 | T2-Lite, rotation on receive, automatic standard detection, user documentation | by need |

## Sub-issues

- [ ] H.265: accept HEVC on RTMP and MPEG-TS ingest and signal stream type 0x24
- [ ] H.265: test patterns and aux test card as HEVC
- [ ] H.265: repeater multiplexer checks with HEVC programs
- [ ] H.265: show the codec and browser HEVC support on the pages
- [ ] H.265: document which receivers decode HEVC
- [ ] DVB-T2: per-block FPGA utilisation of the installed DVB-T bitstreams
- [ ] DVB-T2: gr-dtv reference chain, Python model and golden vectors
- [ ] DVB-T2: bring the `app/zynqrx` FEC library into the DVB-T build and check it against gr-dtv
- [ ] DVB-T2: measure software LDPC and transmit-chain throughput on the Zynq
- [ ] DVB-T2: first commercial-receiver test with a gr-dtv signal from the B210
- [ ] DVB-T2 TX: coding, framing and L1 signalling in the transmit daemon
- [ ] DVB-T2 TX: symbol-mode input and P1 in the FPGA transmit core
- [ ] DVB-T2: `standard` field, T2 settings and rate function in the API and pages
- [ ] DVB-T2 TX: validation with B210 captures and commercial receivers
- [ ] DVB-T2 RX: P1 detection, sync and T2 pilot equalizer in the FPGA
- [ ] DVB-T2 RX: software back end (L1, de-interleavers, LDPC, BCH) and L1 status
- [ ] DVB-T2 RX: validation with the B210 as reference transmitter
- [ ] DVB-T2 repeater: DVB-T in / T2 out and T2 in / DVB-T out
- [ ] DVB-T2 RX: hardware LDPC decoder, synthesis gate (go / no-go)
- [ ] DVB-T2 RX: hardware back end and the `dvbt2` bitstream
- [ ] DVB-T2: standard 1.7 MHz clock plan
- [ ] DVB-T2: T2-Lite and other completion items

## Open questions

See sections 9 and 10 of the implementation plan. Still open: the models of the commercial receivers, whether a second bitstream is acceptable, 256-QAM, SRT ingest.
```

---

## Part B: sub-issues

One line of scope each; the phase and the plan section say where the
detail is. "Board" marks sub-issues that end with a step on a board and
therefore need the user's OK when they get there.

| # | Title | Phase | Scope | Depends on | Board |
|---|---|---|---|---|---|
| 1 | H.265: accept HEVC on RTMP and MPEG-TS ingest and signal stream type 0x24 | H1 | Codec detection in `dvbt_tx_daemon.c`, HEVC bitstream filters in place of the hard-coded H.264 ones, enhanced RTMP check, PMT 0x24; SRT decided separately | - | yes |
| 2 | H.265: test patterns and aux test card as HEVC | H2 | `tools/make_testcards.py`, assets, card selection in the API and pages | - | yes |
| 3 | H.265: repeater multiplexer checks with HEVC programs | H3 | Host tests in `app/dvbt/test`: PCR/PTS, directory, default audio, aux video, mixed codecs, remote feeds | - | no |
| 4 | H.265: show the codec and browser HEVC support on the pages | H4 | Receiver, repeater and Dashboard pages; fallback to statistics | 1 | no |
| 5 | H.265: document which receivers decode HEVC | H5 | Test the receivers in use; write the result into the user documentation | 1 | yes |
| 6 | DVB-T2: per-block FPGA utilisation of the installed DVB-T bitstreams | T0 | `fpga_util_hier.tcl` on the two Zynq-7020 routed designs; replaces the estimates in the plan | receiver pull requests merged | no |
| 7 | DVB-T2: gr-dtv reference chain, Python model and golden vectors | T0 | `fpga/dvbt/sim/grdtv` T2 scripts, stage dumps, vectors | - | no |
| 8 | DVB-T2: bring the `app/zynqrx` FEC library into the DVB-T build and check it against gr-dtv | T0 | Host build, C interface, bit-exact checks of encoder, interleavers, mapper | 7 | no |
| 9 | DVB-T2: measure software LDPC and transmit-chain throughput on the Zynq | T0 | Benchmarks with RF muted and the daemons running | 8 | yes |
| 10 | DVB-T2: first commercial-receiver test with a gr-dtv signal from the B210 | T0 | Validation plan test S0: which receivers lock to 2K, 16k frames, 6 MHz, short frames | 7 | no (B210 only) |
| 11 | DVB-T2 TX: coding, framing and L1 signalling in the transmit daemon | T1 | BBFRAME to carriers, L1-pre and L1-post, P1 | 8 | no |
| 12 | DVB-T2 TX: symbol-mode input and P1 in the FPGA transmit core | T1 | `dvbt_tx_core.v`, `dvbt_tx_axi.v`, benches, two bitstreams | 6, 11 | no |
| 13 | DVB-T2: `standard` field, T2 settings and rate function in the API and pages | T1 | tx/start, status, presets, `/api/tx/modes`, pages | 11 | no |
| 14 | DVB-T2 TX: validation with B210 captures and commercial receivers | T1 | Validation plan tests B1 to B4 and S1 to S6 | 12, 13 | yes |
| 15 | DVB-T2 RX: P1 detection, sync and T2 pilot equalizer in the FPGA | T2 | Front end, cell records over DMA, benches, bitstreams | 6, 12 | no |
| 16 | DVB-T2 RX: software back end and L1 status | T2 | L1 decode, frame de-mapper, frequency de-interleaver, library back end, `l1` object, lock stages | 9, 15 | no |
| 17 | DVB-T2 RX: validation with the B210 as reference transmitter | T2 | Validation plan tests R1 to R6, board-to-board link | 16 | yes |
| 18 | DVB-T2 repeater: DVB-T in / T2 out and T2 in / DVB-T out | T1, T2 | Standards per side, headroom check, latency and keying | 13, 16 | yes |
| 19 | DVB-T2 RX: hardware LDPC decoder, synthesis gate | T3 | Decoder alone, out of context, size and speed on the Zynq-7020; go / no-go | 6 | no |
| 20 | DVB-T2 RX: hardware back end and the `dvbt2` bitstream | T3 | Demapper, fused de-interleaver, LDPC, bitstream selection in image, updater, Dashboard | 19 | yes |
| 21 | DVB-T2: standard 1.7 MHz clock plan | T1 | AD936x at 3 x 131/71 MS/s with the x3 filters; try on a board; transmit first, receive in T2 | 12 | yes |
| 22 | DVB-T2: T2-Lite and other completion items | T4 | By need | 14, 17 | yes |

Sub-issues 1 to 5 and 6 to 10 can be worked in parallel. 19 and 20 are
created only if 6 MHz T2 receive is wanted.
