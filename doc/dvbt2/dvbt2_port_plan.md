# DVB-T2 transmit and receive: port plan

Status: plan only (10 Dec 2026). No RTL, daemon or bitstream change has been
made for it. Scope: DVB-T2 next to the existing DVB-T 2K cores on the three
DVB-T images (`plutoskyr2_dvbt`, `libre_dvbt`, `plutoplus_dvbt`), issue
cpicoto/tezuka_fw#5. H.265 is in that issue too but is not planned here; it
appears only where T2 touches it (section 8.5).

The process is the one used for the 16/64-QAM receiver
(`fpga/dvbt/docs/qam_rx_port_plan.md`): reference model first, golden
vectors, RTL bench against the reference, then bitstreams, then boards.

Every figure below is marked with where it comes from:

- [repo]: read in this tree (file named).
- [std]: read in the standard text, ETSI EN 302 755 V1.4.1 (2015-07) or
  ETSI TS 102 831 V1.2.1 (2012-08), with the table or clause.
- [gr]: read in GNU Radio `main`, `gr-dtv/lib/dvbt2/`.
- [est]: my own estimate. Not measured, not from a build.
- [unsure]: from memory or a secondary source, not checked.

Section 12 lists the sources and what could not be verified.

## 1. Where we start

### 1.1 Boards and FPGA headroom

Parts are from `sysdef.xml` inside each board's `bitstream/dvbt.xsa` [repo].
Utilization is from the last build figures written down in the tree; the
"free" column is my subtraction.

| Board | Part | DVB-T cores | Used (last figure in tree) |
|---|---|---|---|
| PlutoSky R2 | xc7z020clg484-2 | RX + TX | LUT 76.9 %, DSP 187/220, BRAM 90.5/140 |
| LibreSDR | xc7z020clg400-2 | RX + TX | LUT 82.9 %, DSP 199/220, BRAM 90.5/140 |
| Pluto+ | xc7z010clg400-1 | TX only, no HW FEC | LUT 14016/17600, DSP 77/80, BRAM 54.5/60 |

| Board | Free LUT | Free DSP | Free BRAM36 | Timing (WNS / WHS) |
|---|---|---|---|---|
| PlutoSky R2 | about 12 300 | 33 | 49.5 | +0.100 / +0.049 ns |
| LibreSDR | about 9 100 | 21 | 49.5 | +0.172 / +0.032 ns |
| Pluto+ | about 3 600 | 3 | 5.5 | +0.089 / +0.049 ns |

Sources [repo]: PlutoSky R2 and LibreSDR LUT and timing from
`qam_rx_port_plan.md` section 12 (builds f3dbc6a and 136171d); their DSP and
BRAM from sections 9 and 11 (builds 658970f and b740d10, same RTL except the
guard interval fix). Pluto+ from `fpga/dvbt/docs/vivado_integration.md`
("Pluto+ (xc7z010): TX-only image"); the tree does not say whether the
Pluto+ `dvbt.xsa` now in the tree (dated 5 Dec 2026) is that same build.

Not in the tree: a per-block breakdown of the DVB-T bitstreams (how many LUT
the Viterbi, the RS decoder, pilot_eq, gi_sync and the TX FEC each take).
`doc/fpga_usage.md` has one, but for the stock DVB-S2 `plutoskyr2` design,
not for `dvbt.xsa`. `vivado_integration.md` section 1 has early estimates
for a QPSK-only receiver (5 200 LUT) that the receiver has long outgrown:
`doc/plutoplus_dvbt.md` puts the RX core with its xfft at about 20 400 LUT.
`fpga/dvbt/scripts/fpga_util_hier.tcl` produces the breakdown from a routed
checkpoint; getting it is a phase 0 task (section 9), because every
"does it fit" answer below depends on it.

With WNS at +0.1 ns and LUT at 77 to 83 %, I treat about 88 % LUT as the
practical ceiling for a build that still closes timing [est]. That leaves
roughly 5 900 LUT on the PlutoSky R2 and 2 700 on the LibreSDR for new
logic in the current bitstream, and next to nothing on the Pluto+.

### 1.2 What the DVB-T side does today [repo]

- 2K only, QPSK / 16-QAM / 64-QAM, rates 1/2 to 7/8, Viterbi + RS, GI 1/32
  to 1/4 (`fpga/dvbt/README.md`).
- RX and TX share the AD9363 sample clock, 48/7 = 6.857143 MS/s. A 6 MHz
  channel runs at 1x. A "2 MHz" channel is the same signal at one third of
  the rate (16/7 = 2.285714 MS/s) through `decim3_fir.v` / `interp3_fir.v`.
  Only 2 and 6 MHz work in full duplex; 3 to 8 MHz work in simplex by
  changing the AD9363 rate (TX `CAP_VER` bit 5).
- The daemons compute the channel rate as `fs = bw_mhz * 8/7 MHz`
  (`dvbt_muxrate_bps()` in `dvbt_tx_daemon.c`; the same formula is repeated
  in JavaScript in `web/repeater.html` and `web/tx_standalone.html`).
- The TX core has two input formats: packed symbol words built by the
  daemon's software FEC (`app/dvbt/src/dvbt_tx_fec.h`, the only mode on the
  Pluto+) and raw TS into the hardware FEC (`CTRL[13]`).
- The RX core has two output formats: 8-bit soft bits to an ARM NEON FEC
  (legacy, QPSK only) and TS from the hardware FEC on its own 50 MHz clock.
- The cores are timed with a 4-cycle multicycle on the sample clock and are
  rated to 31.25 MS/s (`vivado_integration.md`).

Both "software on the ARM" paths matter for this plan: the tree already has
the plumbing, and the precedent, for doing part of a standard in the daemon.

## 2. Profile

### 2.1 Recommendation

| Item | First version | Later, if wanted | Not planned |
|---|---|---|---|
| Profile | T2-Base (S1 = T2_SISO) | T2-Lite signalling and its rates 1/3, 2/5 | |
| FFT | 2K | | 1K, 4K to 32K |
| Guard interval | 1/32, 1/16, 1/8, 1/4 | | |
| Pilot pattern | PP4 with GI 1/32 (default); the others the table allows for 2K | | PP6, PP8 (not defined for 2K) |
| Constellation | QPSK, 16-QAM, 64-QAM; 256-QAM on TX | 256-QAM on RX | |
| Rotation | off by default; TX can turn it on | RX: in software, then QPSK / 16-QAM in HW | rotated 256-QAM in HW |
| FEC frame | 16k (Nldpc = 16 200) | | 64k |
| Code rates | 1/2, 3/5, 2/3, 3/4, 4/5, 5/6 | 1/3, 2/5 (T2-Lite) | |
| PLPs | one, TS input, normal mode (NM) | HEM | multiple / common PLP |
| Antennas | SISO | | MISO |
| Time interleaver | off, or one FEC block per TI block (2.5) | longer, in software only | |
| Extras | none | | FEF, TFS, aux streams, PAPR (TR / ACE), ISSY, null packet deletion |

Why:

- **2K.** Ktotal is 1 705 carriers, the same as DVB-T 2K [std Table 66],
  and the 2K guard intervals are exactly the four DVB-T ones (64, 128, 256,
  512 samples) [std Table 67]. `gi_sync.v`, both xfft instances, the guard
  interval inserter, the windowing and the x3 filters carry over unchanged.
  Any other FFT size means a second xfft configuration (DSP and BRAM we do
  not have) and new timing loops. 2K is valid in T2-Base and in T2-Lite
  [std I.7.1]. 1K is not allowed in T2-Lite and has 16 P2 symbols per
  frame; 2K has 8 [std Table 51].
- **16k FEC frames.** A 64k decoder needs four times the memory, and a
  64 800-bit frame at 2 MHz QPSK lasts about 20 ms on its own. T2-Lite
  allows 16k only [std I.3]. The cost is 0.2 to 0.3 dB against 64k
  [std TS 102 831 Tables 44 and 45]. Note that the 16k "1/2" code really
  has rate 4/9, "3/4" 11/15, "4/5" 7/9 and "5/6" 37/45 [std Table 6(b)].
- **T2-Base first, T2-Lite as signalling on top.** T2-Lite is a subset
  with its own S1 code and two extra low rates. It caps the TS at 4 Mbit/s
  [std I.10], which is fine for 2 MHz channels up to 16-QAM 3/4 and for
  H.265, but rules out most 6 MHz modes. So the hardware is built for
  T2-Base 2K / 16k; T2-Lite is then two more LDPC tables (B.8, B.9), two
  demux tables [std Table I.3] and the S1 code. Whether a given consumer
  receiver accepts T2-Lite is unknown [unsure].
- **Rotation off by default.** Rotated constellations gain nothing on a
  Gaussian channel and about 0.7 dB on a typical fading one
  [std TS 102 831 clause 4.5.8]. On the receive side they turn the
  per-axis demapper of `dvbt_qam_demap.v` into a 2-D search (a distance
  to each of the 64 or 256 points for every cell, instead of a few
  compares per axis) and forbid the trick of demapping before the cell
  deinterleaver. The
  transmitter can do it for free in software, so TX supports it for
  interoperability; our RX decodes it in software only at first.
- **Single PLP, SISO, no FEF.** Same limits as the gr-dtv transmitter that
  serves as reference [gr], and what a DATV link needs.

### 2.2 Guard interval and pilot pattern (2K, SISO)

Allowed combinations for 2K [std Table 58], pattern geometry [std Table 57,
gr], data cells per symbol and the frame closing symbol [gr, std Table 64]:

| GI | Pattern | Dx | Dy | Pilot amplitude | Data cells / symbol | Frame closing symbol |
|---|---|---|---|---|---|---|
| 1/32 | PP4 | 12 | 2 | 7/4 | 1 602 | no |
| 1/32 | PP7 | 24 | 4 | 7/3 | 1 646 | yes |
| 1/16 | PP4 | 12 | 2 | 7/4 | 1 602 | yes |
| 1/16 | PP5 | 12 | 4 | 7/3 | 1 632 | yes |
| 1/8 | PP2 | 6 | 2 | 4/3 | 1 532 | yes |
| 1/8 | PP3 | 6 | 4 | 7/4 | 1 596 | yes |
| 1/4 | PP1 | 3 | 4 | 4/3 | 1 522 | yes |

(DVB-T 2K has 1 512 data carriers per symbol.) Within one symbol a
scattered pilot sits every Dx * Dy carriers: 12 for PP1 and PP2 (as in
DVB-T), 24 for PP3 and PP4, 48 for PP5, 96 for PP7. `pilot_eq.v` today
interpolates within one symbol between pilots 12 carriers apart, and the
guard interval fix of 8 Dec (`qam_rx_dev_notes.md` section 3) showed how
little phase slope that tolerates. For T2 the estimator has to hold pilots
over Dy symbols, which brings the spacing down to Dx (section 5, block 6).
PP4 with GI 1/32 is the default because it needs no frame closing symbol
and its Dx of 12 matches what the equalizer handles today. PP7 is the one
to avoid on the receive side at first (Dx = 24).

Continual pilots are at 4/3 for 2K, P2 pilots at sqrt(31)/5 on every third
carrier [gr `dvbt2_pilotgenerator_cc_impl.cc`].

### 2.3 Bandwidths and the shared sample clock

The T2 elementary period for 5, 6, 7 and 8 MHz is T = 7 / (8 * BW) us
[std Table 65], the DVB-T rule the daemons already use. So:

| Channel | T | Sample rate | How | Full duplex with | Standard? |
|---|---|---|---|---|---|
| 6 MHz | 7/48 us | 6.857143 MS/s | 1x, as today | 2 MHz, 6 MHz | yes |
| "2 MHz" | 7/16 us | 2.285714 MS/s | x3 FIRs, as today | 2 MHz, 6 MHz | no |
| 1.7 MHz | 71/131 us | 1.845070 MS/s | see below | see below | yes |
| 5 / 7 / 8 MHz | 7/40, 1/8, 7/64 us | 5.714 / 8 / 9.143 MS/s | 1x, AD9363 rate changed | simplex only | yes |

- **6 MHz** T2 uses exactly today's clock. Nothing to do.
- **"2 MHz"** is a 6 MHz T2 signal clocked three times slower, the same
  non-standard scaling the DVB-T side uses. 2K carriers are then 1 116 Hz
  apart and the signal is 1.90 MHz wide. It works between our boards (and
  any SDR receiver) and costs nothing. I do not expect a consumer T2
  receiver to lock to it [unsure]: they offer 1.7 MHz, not 2.
- **Standard 1.7 MHz** needs 131/71 MS/s; the ratio to 48/7 is 917/3408,
  so on the shared clock it needs a fractional resampler in each direction
  (a Farrow or polyphase structure, about 1 500 LUT and 8 to 12 DSP each
  [est]; the LibreSDR has 21 DSP free). There is a cheaper way that needs
  no RTL [est, to be checked on a board]: run the AD9363 at 3 * 131/71 =
  5.535211 MS/s and use the existing x3 filters. Both directions then share
  that clock, so full duplex works for 1.7 MHz with 1.7 MHz (or with a
  non-standard 4.84 MHz channel at 1x), but not for 1.7 MHz with a standard
  6 MHz channel. 2K at 1.7 MHz is 1.54 MHz wide.
- **5 / 7 / 8 MHz** follow the DVB-T rule: simplex, AD9363 rate changed.
  10 MHz is "professional only" in the standard and is left out.

So the answer to "which bandwidths fit the shared clock" is: 6 MHz
(standard) and 2 MHz (scaled, non-standard) with no new hardware, exactly
as DVB-T; standard 1.7 MHz either by a second clock plan (no duplex with
6 MHz) or by a resampler. Which one matters depends on open question 1.

### 2.4 Bit rates and thresholds

TS rate in normal mode = N_FEC * (Kbch - 80) / T_F, with N_FEC whole FEC
blocks per T2 frame. Computed for 2K, GI 1/32, PP4, 200 symbols per frame
(62 ms at 6 MHz, 186 ms at 2 MHz), L1 taken as 2 640 cells [est for the
L1-post part]; expect the exact frame builder to differ by about 1 %:

| Mode (16k) | 6 MHz | 2 MHz | Coded rate 6 / 2 MHz | C/N, Gaussian |
|---|---|---|---|---|
| QPSK 1/3 (Lite) | 3.16 | 1.05 | 10.0 / 3.3 Mbit/s | not in Table 45 |
| QPSK 1/2 | 4.27 | 1.42 | 10.0 / 3.3 | 0.7 dB |
| QPSK 3/4 | 7.14 | 2.38 | 10.0 / 3.3 | 4.3 dB |
| 16-QAM 1/2 | 8.65 | 2.88 | 20.2 / 6.7 | 5.5 dB |
| 16-QAM 3/4 | 14.47 | 4.82 | 20.2 / 6.7 | 10.3 dB |
| 64-QAM 2/3 | 19.78 | 6.59 | 30.4 / 10.1 | 13.8 dB |
| 64-QAM 3/4 | 21.80 | 7.27 | 30.4 / 10.1 | 15.5 dB |
| 256-QAM 3/4 | 29.13 | 9.71 | 40.6 / 13.5 | 20.3 dB |
| 256-QAM 5/6 | 32.73 | 10.91 | 40.6 / 13.5 | 22.4 dB |

Rates in Mbit/s. C/N is the raw figure of [std TS 102 831 Table 45] (16k
frames, BER 1e-7 after LDPC, ideal receiver, rotated, genie-aided
demapping); add 0.42 dB for the PP4 pilot boost at 2K [std Table 46] and
the receiver's own implementation loss. "Coded rate" is what an LDPC
decoder has to take in; it sizes section 6.

For comparison, DVB-T today [repo formula; ETSI EN 300 744 Table A.1
figures as quoted in `qam_rx_port_plan.md` section 9]:

| DVB-T mode | 6 MHz | 2 MHz | C/N, Gaussian (ETSI) | Our RX measured |
|---|---|---|---|---|
| QPSK 2/3 | 6.03 | 2.01 | 4.9 dB | 5.8 dB |
| 16-QAM 1/2 | 9.05 | 3.02 | 8.8 dB | 9.8 dB |
| 64-QAM 2/3 | 18.10 | 6.03 | 16.5 dB | 17.8 dB |

So at about the same rate T2 16-QAM 1/2 needs roughly 3 dB less than
DVB-T 16-QAM 1/2, and T2 64-QAM 2/3 gives 9 % more rate for roughly 2.3 dB
less. The low end is where T2 opens something new: QPSK 1/2 at about 1 dB
C/N, 1.4 Mbit/s in 2 MHz, which only makes sense with H.265.

### 2.5 Frame length and time interleaver

- A T2 frame is P1 + 8 P2 symbols + data symbols; at least 15 symbols for
  2K, at most 250 ms [std clause 8.3.1, Table 46]. A receiver needs one P1
  and one set of P2 symbols to start, so lock time is one to two frames.
  For a repeater that keys on and off, keep T_F at or under about 60 ms:
  200 symbols at 6 MHz, 60 symbols at 2 MHz. Sixty-symbol frames cost about
  5 % of the rate against 200 (QPSK 1/2 at 2 MHz: 1.36 against 1.42
  Mbit/s). (At 2 MHz the scaled signal's "250 ms" is 750 ms of real time;
  it is non-standard anyway.)
- Time interleaving over a whole frame needs the whole frame's cells in
  memory: about 300 000 cells at 200 symbols, some 9 Mbit with channel
  state, more than all the block RAM of a Z7020. In software that is
  nothing. So the hardware receive path supports only "TI off"
  (`TIME_IL_LENGTH` = 0, allowed when there is one PLP [std 6.5.5, 7.2.3])
  or TI blocks of one FEC block each; anything longer goes through the
  software path (section 5) or is reported as not decodable.
- Our transmitter's default should therefore be one of those two. The
  standard itself notes that the receiver buffer model without time
  interleaving "has not been tested" [std C.1.1, note 3], so whether consumer
  receivers accept TI off is a phase 1 test, with "one FEC block per TI
  block" (`TIME_IL_TYPE` = 0, `TIME_IL_LENGTH` = N_FEC) as the alternative
  [unsure that every receiver takes it].

### 2.6 What amateur stations use

What I know, and how sure I am:

- Amateur DATV is mostly DVB-S / DVB-S2 (BATC Portsdown, MiniTiouner,
  QO-100) and, in North America and Australia, DVB-T with HiDes
  equipment, which is what this firmware talks to today. DVB-T2 on the
  amateur bands is rare [unsure, but I know of no repeater network on it].
- The T2 feature amateurs mention is the standard 1.7 MHz bandwidth. A
  BATC forum thread reports 1.7 MHz T2 experiments with a Portsdown
  transmitter and discusses the true occupied width; I could not open the
  thread (the forum returned 503), so this is from a search summary only
  [unsure].
- Consumer T2 receivers (TV sets, set-top boxes, USB sticks) are the
  likely far end. Their demodulator chips generally list 1.7, 5, 6, 7 and
  8 MHz [unsure, per chip]; the box's tuner and firmware usually cover
  only the broadcast bands (roughly 174 to 230 and 470 to 860 MHz), which
  include no amateur band I would rely on, so a test against one is a
  cabled test with attenuators, not an on-air one. All of them are sold
  with HEVC decoders in markets where T2 carries HEVC, which is the link
  to the H.265 half of issue #5.
- I do not know whether any HiDes product receives or transmits DVB-T2
  [unsure]. The issue already lists "check which receivers in use decode
  HEVC over DVB-T"; add T2 to that check (open question 1).

If nobody on the other end has a T2 receiver, DVB-T2 here is a
board-to-board mode, and the non-standard 2 MHz scaling is all that is
needed. If consumer receivers are the target, 6 MHz and standard 1.7 MHz
matter and "2 MHz" does not.

## 3. Architecture: what goes where

Three decisions shape everything else. All three are recommendations to
confirm in phase 0 with measurements.

### 3.1 Transmit: BICM and framing in the daemon, OFDM in the FPGA

The T2 transmit chain up to the frequency interleaver is bit and cell
shuffling with table lookups, and LDPC encoding of these quasi-cyclic
codes is word-wide XORs of 360-bit rows. On the Pluto+ the daemon already
does the whole DVB-T FEC in software. So:

- the daemon builds each OFDM symbol as its 1 705 active carriers (data,
  L1 and pilots already in place), 16-bit I and Q per carrier;
- the FPGA gets a third TX input format, "symbol mode": header word, then
  1 705 words that go straight to the existing IFFT, guard interval,
  window, gain and x3 filter;
- P1 (2 048 time-domain samples, fixed for a given configuration) goes
  through as a raw time-domain record in the same stream. (As built:
  the record carries the P1 spectrum and the core runs it through the
  IFFT; see `fpga/dvbt/docs/t2_symbol_mode.md`.)

The FPGA change is small (section 4) and uses no DSP and no block RAM, so
it fits the current bitstream on all three boards, the Pluto+ included.
The cost is DMA volume and ARM time: at 6 MHz, 3 247 symbols/s * 1 706
words * 4 bytes = 22 MB/s (the raw IQ path of the same DMA carries 27 MB/s
at this sample rate), and about 5.2 million cells/s through the software
chain; at 2 MHz a third of both. My estimate is that 2 MHz is comfortable
and 6 MHz needs care (NEON, cache-friendly tables) [est]. Phase 0 measures
it on a board. If 6 MHz does not hold, the fallback is a compact format
(constellation indices instead of I/Q, pilots inserted by the FPGA: about
1 500 LUT and 2 BRAM more [est], Z7020 boards only), not a hardware BICM
chain.

### 3.2 Receive: front end in the FPGA, two back ends

- **Front end (FPGA, always):** decimator, P1 detection, guard interval
  sync, FFT, T2 pilots and equalizer. It emits equalized cells with
  channel state.
- **Back end A, software ("cell mode"):** the cells go to the daemon by
  DMA; the daemon does L1 decoding, frame demapping, deinterleaving,
  demapping, LDPC, BCH and baseband deframing. This is the T2 counterpart
  of the legacy soft-bit mode. It handles every option (rotation, long
  time interleaving, T2-Lite rates) but only at low rates: my estimate is
  2 to 5 Mbit/s of coded bits on one Cortex-A9 core with a NEON layered
  decoder [est], i.e. 2 MHz QPSK (3.3 Mbit/s coded), perhaps 2 MHz 16-QAM
  with a good signal, nothing at 6 MHz.
- **Back end B, hardware:** demapper, fused deinterleaver and LDPC decoder
  in the FPGA; the daemon gets BBFRAMEs and still does L1 (from the P2
  cells), BCH and deframing. This is what 6 MHz and 2 MHz 64-QAM need.

L1 signalling is always decoded in software: it is a few hundred bits per
frame, BPSK, with its own shortened and punctured LDPC code. Doing it in
RTL would cost a second code configuration for no rate benefit.

BCH is always in software too. The BCH code only mops up the rare LDPC
residual error. The daemon computes the 168-bit remainder of every frame
(a table-driven division, cheap even at 30 Mbit/s [est]) and runs the
actual correction (Berlekamp-Massey and Chien search over GF(2^14)) only
on the few frames where it is non-zero. A hardware BCH decoder would be
2 000 to 3 000 LUT [est] that we do not have.

Back end A is not only a fallback. It is the way to bring up and debug
the front end, it is needed for L1 anyway, and its rate range (2 MHz
QPSK, about 1 to 2.4 Mbit/s) is the weak-signal, H.265-sized mode that is
T2's real addition to this system.

### 3.3 Bitstreams

| Bitstream | DVB-T RX | DVB-T TX | T2 TX | T2 RX front end | T2 RX HW back end |
|---|---|---|---|---|---|
| `dvbt` (today's, extended) | yes | yes | yes | if it fits | no |
| `dvbt2` (new, Z7020 only) | soft-bit mode only, or none | yes | yes | yes | yes |
| Pluto+ `dvbt` | none | yes | yes | no | no |

- T2 TX (symbol mode) goes into every bitstream.
- The T2 front end additions are about 3 500 to 6 000 LUT [est]. Whether
  they fit in today's bitstream is close on the PlutoSky R2 and unlikely
  on the LibreSDR without removing something; phase 0's per-block report
  decides. If they fit, one bitstream does DVB-T both ways, T2 TX, and T2
  RX at software rates, and a "T in, T2 out" or "T2 (low rate) in, T out"
  repeater needs no reboot.
- The hardware back end (section 6) does not fit next to the DVB-T
  receive FEC on either Z7020 [est]. The `dvbt2` bitstream drops the
  DVB-T hardware receive FEC (`ENABLE_HW_FEC = 0` on the RX core already
  exists and is linted in `run_checks.sh`) and puts the T2 back end in its
  place. Switching bitstreams is a reboot with another `system_top.bin`
  (the images already ship `dvbt_top.bin` and `tezuka_top.bin` side by
  side and U-Boot loads `bitstream_image`); `dvbt_fwupdate` and the
  Dashboard need to know about the third file.
- A single run-time selected bitstream with both hardware back ends is the
  nicer product and should be re-examined once real numbers exist, but I
  would not plan on it.

## 4. Transmit chain, block by block

"Where" is the recommendation of 3.1. "If in RTL" is what the block would
cost in the FPGA, for the fallback and for comparison; all sizes [est].

| # | Block (EN 302 755 clause) | Reuse | New | Where | If in RTL |
|---|---|---|---|---|---|
| 1 | TS input, mux, PCR (existing) | all of `dvbt_mux.h` and the ingest paths | muxrate from the T2 formula | daemon | - |
| 2 | Mode adaptation: BBFRAME, BBHEADER, CRC-8, NM (5.1) | - | new, small | daemon | 200 LUT |
| 3 | BB scrambler (5.2.4) | same PRBS polynomial as the DVB-T energy dispersal | per-frame reset | daemon | 50 LUT |
| 4 | BCH encoder, t = 12, 168 bits (6.1.1) | - | new, table driven | daemon | 300 LUT |
| 5 | LDPC encoder, 16k, 6 (+2) rates (6.1.2) | - | new; tables B.2 to B.9 | daemon | 1 500 LUT, 3 BRAM |
| 6 | Bit interleaver: parity + column twist (6.1.3) | - | new | daemon | 300 LUT, 1 BRAM |
| 7 | Demux and constellation mapper, 256-QAM, rotation and cyclic Q delay (6.2, 6.3) | constellation levels of the DVB-T mapper | demux tables, rotation | daemon | 500 LUT, 2 DSP |
| 8 | Cell interleaver (6.4) | - | new (per-block pseudo-random permutation) | daemon | 400 LUT, 6 BRAM |
| 9 | Time interleaver (6.5) | - | new; off or one block by default | daemon | 300 LUT + memory |
| 10 | L1-pre and L1-post: fields, CRC, BCH, shortened / punctured LDPC 1/4 and 1/2, BPSK (7) | blocks 4 and 5 | new; computed once per frame index | daemon | not sensible in RTL |
| 11 | Frame builder / cell mapper, dummy cells (8.3) | - | new | daemon | 600 LUT, 1 BRAM |
| 12 | Frequency interleaver, 2K (8.5) | structure of the DVB-T symbol interleaver | new permutation tables (`gen_dvbt_tables.py` extended) | daemon | 300 LUT, 2 BRAM |
| 13 | Pilots: scattered, continual, edge, P2, frame closing; PRBS x frame PN sequence (9.2) | the PRBS generator is the DVB-T one | positions and amplitudes per pattern | daemon | 700 LUT, 1 BRAM |
| 14 | IFFT 2K (9.5) | `xfft_dvbt_tx_2k`, as is | - | FPGA | - |
| 15 | Guard interval, edge window, gain, clip count (9.7) | `dvbt_tx_core.v`, as is | - | FPGA | - |
| 16 | P1 symbol, C-A-B structure, 2 048 samples (9.8) | - | generated by the daemon once; raw record | daemon + FPGA pass-through | 600 LUT, 2 BRAM as a ROM |
| 17 | x3 interpolator, TX1/TX2 select, XO corrector | `interp3_fir.v` and the block design, as is | - | FPGA | - |
| 18 | DMA, underrun handling, AXI registers, CDC | `dvbt_tx_axi.v`, as is | `CTRL` bit for symbol mode, `CAP_VER` bit 6 | FPGA | - |

New FPGA logic for the recommended split (blocks 14 to 18): a third input
decoder in `dvbt_tx_core.v` that bypasses the DVB-T carrier builder and
TPS, a raw-sample path into the output ring for P1, and header checks.
About 400 to 800 LUT, no DSP, no block RAM [est]. Points to settle in
phase 0:

- The DVB-T core scales data to RMS 12 000 and pilots to 16 000; in symbol
  mode the daemon owns the scaling, including the P1 and P2 power rules
  [std 9.8, 8.3.2] and the IFFT scaling in `FFT_CFG`.
- The IFFT input is 16-bit; 256-QAM with pilots boosted to 7/3 needs the
  headroom checked against the clip counter.
- The 4-bank output ring and the bit-reversed IFFT output order
  (`FFT_OUT_BITREV`) were tuned for the 1x rate; the P1 record must not
  starve the ring.
- P1 in the x3 mode goes through the interpolator like everything else.

A full hardware transmit BICM (blocks 2 to 13 in RTL) would be about
5 000 to 7 000 LUT, 15 to 20 BRAM36 and a few DSP [est]. For scale, the
DVB-S2 encoder in the stock design (BCH, LDPC, interleaver for both frame
sizes) takes 4 888 LUT and 16 BRAM36 [repo `doc/fpga_usage.md`]. It is
not planned.

## 5. Receive chain, block by block

Sizes are for the block added to, or changed in, a Z7020 bitstream [est].

| # | Block | Reuse | New | Size |
|---|---|---|---|---|
| 1 | AD9363 setup, AGC (slow attack), RF port select | daemon, as is | - | - |
| 2 | x3 decimator | `decim3_fir.v`, as is | - | - |
| 3 | P1 detection: frame start, coarse time, coarse CFO | - | C-A-B double correlator (delays 542 and 482 samples, frequency shift 1/1024T, two running sums) | 1 500 to 2 500 LUT, 6 to 10 DSP, 2 to 3 BRAM |
| 4 | P1 decoding (S1, S2) | - | the 2 048 P1 samples sent to the daemon as a record; decoded in software | 100 LUT |
| 5 | Symbol timing, fractional CFO | `gi_sync.v` (N = 2048, same four guard intervals) | must coast through P1, which has no cyclic prefix; frame-aligned symbol counter | 200 LUT |
| 6 | FFT | `xfft_dvbt_2k`, as is | - | - |
| 7 | Integer CFO, channel estimate, equalizer, MER | `pilot_eq.v` structure: fftshift, CP-based integer CFO, matched-filter equalizer Z = Y conj(H), smoothing, AGC, MER sums | T2 pilot positions per pattern, reference = PRBS x frame PN bit, amplitudes 4/3, 7/4, 7/3; hold over Dy symbols; P2 and frame closing symbols; symbol index from the frame counter instead of the l mod 4 search; TPS logic unused | 2 000 to 3 000 LUT, 2 to 4 BRAM, 0 to 4 DSP |
| 8 | Cell output (back end A) | RX DMA path, `dvbt_async_fifo.v` | 32-bit word per data cell: I, Q (12 bits each), |H|^2 (8 bits, log-scaled); symbol header words | 300 LUT |
| 9 | Frequency deinterleaver | `sym_deinterleaver.v` idea (write-side permutation ROM) | T2 2K permutation; in software for back end A | 250 LUT, 2 BRAM (B only) |
| 10 | L1-pre / L1-post decoding | - | software, both back ends: BPSK LLRs, depuncture, LDPC, BCH, CRC-32 | daemon |
| 11 | Frame demapper: PLP cells out of the frame | - | A: software. B: a start / length counter loaded by the daemon from L1 | 150 LUT |
| 12 | Time deinterleaver | - | A: software, any length. B: none (TI off) or within one FEC block, folded into block 14 | - |
| 13 | Demapper | `dvbt_qam_demap.v` (per-axis max-log, shift-add thresholds) | 256-QAM (one more fold); rotated: software only at first | 300 LUT |
| 14 | Cell deinterleaver + bit deinterleaver + demux | the write-side-permutation scheme of `sym_deinterleaver.v` | one address generator that writes each LLR straight to its LDPC input position; 16 200 LLRs x 6 bits, two banks | 800 to 1 200 LUT, 6 BRAM |
| 15 | LDPC decoder | `dvbt_async_fifo.v`, the 50 MHz FEC clock MMCM | section 6 | measured out of context (xc7z020-1, 40 lanes, `fpga/dvbt/docs/t2_ldpc_decoder.md`): 6 201 LUT, 27.5 BRAM tiles, 0 DSP, 124 MHz; the estimate was 4 000 to 7 000 LUT, 12 to 20 BRAM |
| 16 | BCH | - | software (3.2); parity bits ride along in the BBFRAME record | daemon |
| 17 | BB descrambler, BBHEADER, CRC-8, TS sync re-insertion | - | software | daemon |
| 18 | BBFRAME output (back end B) | RX DMA path | record header: frame number, LDPC iterations, parity-check flag | 200 LUT |
| 19 | AXI registers, CDC, capability bits | `dvbt_rx_axi.v`, `dvbt_cdc_bus.v` | standard select, pattern, frame parameters from L1, new status; `CAP_VER` bits 7 (T2 front end) and 8 (T2 HW back end) | 300 LUT |

Totals [est]: front end (blocks 3 to 8, 19) 3 500 to 6 000 LUT, 6 to 14
DSP, 5 to 8 BRAM. Hardware back end (9, 11, 13 to 15, 18) 5 500 to 9 000
LUT, 20 to 28 BRAM, no DSP. Against 1.1: the front end is at the edge of
what is free today; the back end is not, hence the second bitstream.

Notes on the blocks that are not routine:

- **P1 (3).** DSP is the scarce resource (21 free on the LibreSDR). The
  frequency shift is a 1 024-step rotation and can be a small table; the
  products are the cost. A cheaper alternative, if DSP runs out, is to
  skip P1 in hardware and find the frame start in the frequency domain
  from the P2 symbols (pilots on every third carrier with a known
  sequence), the way `pilot_eq.v` today finds the scattered-pilot phase
  from pilot power. It is not how the implementation guidelines do it and
  it gives no coarse CFO, so P1 stays the baseline.
- **gi_sync through P1 (5).** Once per frame 2 048 samples have no cyclic
  prefix. The timing tracker and the CFO IIR must not be pulled by them.
  With P1 detected the fix is to freeze both for the P1 duration. This is
  a bench case from day one, at every guard interval (the lesson of
  `qam_rx_dev_notes.md`: "bench every new mode at every guard interval").
- **Equalizer precision (7).** The MER reading tops out at 37 to 42 dB
  today (`README.md`), enough for 256-QAM 5/6 (22.4 dB), but the soft
  output is 8-bit after a power-of-2 AGC sized for QPSK. Cell mode needs
  12-bit cells and a finer |H|^2.
- **Demap before deinterleave (13, 14).** Without rotation each cell's
  LLRs depend on that cell alone, so the demapper can run first and the
  three permutations collapse into one write address, as the QAM receiver
  did for the DVB-T symbol and bit interleavers. With rotation the Q
  component belongs to the neighbouring cell of the FEC block, the cells
  must be stored and re-paired first (about 9 BRAM per bank) and the
  demapper becomes 2-D. That is why rotation is software-only at first.

## 6. The LDPC decoder

This is the main risk of the project, as the issue says.

### 6.1 The job

- 16 200-bit IRA codes, 360-fold quasi-cyclic, 6 rates for T2-Base and 2
  more for T2-Lite; roughly 45 000 to 60 000 edges per code [est].
- Input rate (coded bits, from 2.4): 3.3 / 6.7 / 10 / 13.5 Mbit/s at
  2 MHz and 10 / 20 / 30 / 40 Mbit/s at 6 MHz for QPSK / 16 / 64 /
  256-QAM.
- Near threshold a layered min-sum decoder needs 20 to 30 iterations;
  with a comfortable signal 3 to 6, with early stop on a clean parity
  check [est].

Throughput of a layered decoder that handles P parallel lanes and one
edge group per clock: coded bits/s = 16 200 * P * f_clk / (E * I), with E
edges and I iterations. For E = 50 000 and I = 20:

| Architecture | P | At 50 MHz | At 100 MHz | LUT | BRAM36 | Covers |
|---|---|---|---|---|---|---|
| Software, NEON, one A9 core | 16 lanes | 2 to 5 Mbit/s | | 0 | 0 | 2 MHz QPSK |
| Serial RTL | 1 | 0.8 Mbit/s | 1.6 Mbit/s | 1 500 to 2 500 | 6 to 8 | nothing useful |
| Vector RTL | 15 | 12 Mbit/s | 24 Mbit/s | 4 000 to 7 000 | 12 to 20 | 2 MHz all; 6 MHz to 16-QAM, 64-QAM with fewer iterations |
| Vector RTL | 30 | 24 Mbit/s | 49 Mbit/s | 7 000 to 12 000 | 14 to 24 | 6 MHz to 256-QAM |
| Fully parallel rows | 360 | far more than needed | | 40 000 or more | | does not fit a Z7020 |

All of this table is [est]; no decoder has been synthesized for it. The
LUT figures assume 6 to 8-bit messages, a rotator of P lanes on the read
and the write side, compressed check storage (two minima, index, signs),
and no DSP. If a pipelined design needs two clocks per edge group, halve
the rates.

Reading it against the boards:

- **Serial RTL** is slower than the ARM. Not worth building except as a
  stepping stone.
- **P = 15 at 100 MHz** is the target: half or more of the LibreSDR's
  free LUT today (hence the second bitstream), all of 2 MHz, and 6 MHz up
  to 16-QAM at full iteration count. 6 MHz 64-QAM (30 Mbit/s) then runs
  with about 16 iterations,
  256-QAM with about 12, which costs margin near threshold but still
  decodes a decent signal. The existing FEC clock is 50 MHz from an MMCM
  in `dvbt_rx_axi.v`; the decoder wants its own 100 MHz setting, and on a
  -2 device with WNS at +0.1 ns that is a timing risk of its own.
- **P = 30** only if the `dvbt2` bitstream turns out to have the room
  once the DVB-T receive FEC is gone.
- **Pluto+ (xc7z010):** no receiver today and none planned.

### 6.2 Starting points

- `aicodix/ira` (VHDL, 0BSD licence): "SISO vector decoder for IRA-LDPC
  codes", self-corrected and offset min-sum, pipelined, with scalar and
  vector versions, a C++ reference decoder and table tools. It ships a
  DVB-T2 table B.7 (16k, rate 5/6) prepared for a vector length of 15,
  which is exactly the P = 15 row above. Its README lists "interface for
  switching or replacing code table" as not done, and gives no resource
  or speed figures. It is VHDL: our benches are Verilator, which does not
  read VHDL, so it is either a GHDL bench for that block, a
  GHDL-to-Verilog netlist, or a rewrite in Verilog from its C++ reference.
  I recommend the rewrite: the reference decoder becomes our golden model
  and the RTL stays in one language. That choice is open (question 6).
- The DVB-S2 short-frame codes are close relatives of the T2 16k codes
  and several tables are shared [unsure which; to be compared table by
  table in phase 0 against gr-dtv's `dvb_ldpc_bb`]. Open DVB-S2 decoder
  work is therefore relevant as reading, not as a drop-in.
- phase4ground `dvb_fpga` (the DVB-S2 encoder already in the stock
  bitstream) is transmit only.

### 6.3 Fallbacks, in order

1. Software LDPC (back end A) for 2 MHz QPSK, and whatever else the ARM
   manages. This exists before any decoder RTL does (phase 2).
2. P = 15 with capped iterations for the fast modes.
3. T2 receive limited to 2 MHz in hardware, 6 MHz T2 transmit-only.
4. T2 transmit-only on every board (phase 1 alone). Still useful if the
   far end is a consumer receiver.

## 7. Reference model and verification

### 7.1 What exists

- **gr-dtv has a complete DVB-T2 transmitter** [gr, directory listing of
  `gr-dtv/lib/dvbt2/`]: `dvbt2_interleaver_bb`, `dvbt2_modulator_bc`,
  `dvbt2_cellinterleaver_cc` (which also does the time interleaving),
  `dvbt2_framemapper_cc`, `dvbt2_freqinterleaver_cc`,
  `dvbt2_pilotgenerator_cc` (with the IFFT), `dvbt2_paprtr_cc`,
  `dvbt2_p1insertion_cc`, `dvbt2_miso_cc`, on top of the common
  `dvb_bbheader_bb`, `dvb_bbscrambler_bb`, `dvb_bch_bb` and `dvb_ldpc_bb`
  [unsure of the exact common block names; from memory]. It came from
  drmpeg's gr-dvbt2, whose README states it was checked bit-exact against
  the DVB verification and validation streams, including VV010-2KFFT, and
  lists what it lacks: multiple PLPs, FEF, in-band type A signalling, ACE.
  Things seen in the code that matter to us: one PLP only; fixed L1
  `frequency`, `network_id` and `t2_system_id`; `t2_base_lite` always 0;
  the bandwidth parameter (1.7 to 10 MHz) only shapes the inverse-sinc
  correction, the sample rate is the flowgraph's business, so a "6 MHz"
  file played at one third of the rate is our "2 MHz".
- **gr-dtv has no DVB-T2 receiver.** None of the files in
  `gr-dtv/lib/dvbt2/` is a receive block (the listing I could see was
  truncated, but I know of none).
- Other receive-side references:
  - The DVB-T2 Common Simulation Platform (`dvb-t2-csp` on SourceForge):
    a MATLAB model of the whole chain, transmitter and receiver, from the
    DVB T2 group (BBC and others), MIT licence. Whether it runs under
    Octave I have not checked [unsure]. It is the closest thing to an
    official receive reference.
  - The DVB V&V reference streams (BBC, `ftp.kw.bbc.co.uk/t2refs` per the
    gr-dvbt2 README): standard-conformant signals with, as far as I
    remember, intermediate test points per stage [unsure]. VV010-2KFFT is
    a 2K case.
  - `Oleg-Malyutin/sdr_receiver_dvb_t2` (C++/Qt, GPL-3.0): a working
    software receiver, but its README says 8 MHz with 16K or 32K only, no
    T2-Lite, and it reads from SDR hardware. Useful to read for the
    synchronization and LDPC code (the latter adapted from gr-dvbs2rx),
    not usable as a 2K reference as it stands.
  - `aicodix/ira`'s C++ decoder as the LDPC reference (6.2).
  - A consumer T2 receiver on a cable: the only fully independent check
    of our transmitter at a standard bandwidth.

So the receive reference has to be ours: a Python (numpy) receiver model,
float first, then integer for the parts that go to RTL, proven against
gr-dtv's transmitter. That is the same position the QAM work was in for
soft decisions (gr-dtv's DVB-T receiver is hard-decision), only larger.
The independence argument of `qam_rx_dev_notes.md` section 1 still holds
in one direction: gr-dtv TX into our RX model and RTL proves our receiver
against an independent transmitter, and our TX into the same RX model,
plus a consumer receiver, proves our transmitter.

### 7.2 Files (all new, same places as the QAM flow)

| File | Role |
|---|---|
| `fpga/dvbt/sim/grdtv/grdtv_t2_tx.py` | gr-dtv T2 transmitter, TS to cf32 / cs16, any 2K mode of 2.1; dumps of every stage it can tap (BBFRAME, after BCH, after LDPC, after bit interleaver, cells after the mapper, after the cell / time interleaver, frame mapper out, frequency interleaver out, pilot generator out, final IQ) |
| `fpga/dvbt/sim/dvbt2_ref.py` | Python model, both directions. TX: stage by stage, bit-exact against the gr-dtv dumps. RX: P1 detection, sync, FFT, pilots / equalizer, deinterleavers, demapper (per-axis and 2-D), layered min-sum LDPC, BCH, BB deframe; float and integer paths |
| `fpga/dvbt/sim/grdtv/make_t2_vectors.py` | Golden vectors with `meta.json` and sha256, as `make_qam_vectors.py` |
| `fpga/dvbt/sim/grdtv/run_t2_phase0.sh` | One command for the whole reference chain, as `run_phase0.sh` |
| `app/dvbt/src/dvbt2_tx.h`, `dvbt2_rx.h`, `dvbt2_tables.h` | The daemon's C implementation; also the golden model for the RTL benches, as `dvbt_tx_fec.h` is today |
| `app/dvbt/src/dvbt2_l1.h` | L1 build and parse, shared by TX, RX and the benches, as `dvbt_tps.h` is |
| `fpga/dvbt/sim/tb_t2_host.cpp` | Host test (no RTL): C transmit chain bit-exact against the gr-dtv dumps; C receive chain decodes gr-dtv IQ with noise |
| `fpga/dvbt/sim/tb_t2_tx_core.cpp` | TX core in symbol mode: output IQ against the gr-dtv IQ for the same TS |
| `fpga/dvbt/sim/tb_t2_rx_front.cpp` | gr-dtv IQ + noise (`addnoise.py`) into the front end: P1 found, cells against the integer model |
| `fpga/dvbt/sim/tb_t2_vectors.cpp` | Demapper and fused deinterleaver bit-exact on golden vectors, as `tb_qam_vectors.cpp` |
| `fpga/dvbt/sim/tb_t2_ldpc.cpp` | LDPC decoder: bit-exact against the integer model on LLR vectors; frame error rate sweeps |
| `fpga/dvbt/sim/tb_t2_rx_axi.cpp` | Whole receiver with back end B, TS out, 0 bad packets |
| `run_checks.sh`, `snr_sweep.sh` | Extended with the self-contained T2 cases (our TX into our RX, no GNU Radio), so the T2 checks run wherever the DVB-T ones do |

Golden vectors per case (one T2 frame, generated, not in git): the TS,
BBFRAMEs, coded bits, cells at each interleaver stage, the frame's
carriers per symbol, the IQ, and for the receive side the equalized cells
with |H|^2, the LLRs in LDPC input order and the decoder output, each
with the permutations as index maps.

### 7.3 Test matrix

Simulation, each case with gr-dtv's transmitter and with ours:

| Case | Check |
|---|---|
| Every stage of the transmit chain, every constellation and code rate, 2K, GI 1/32 PP4 | bit-exact against gr-dtv |
| Every allowed GI / pilot pattern pair of 2.2, one mode each | final IQ equal to gr-dtv within quantization; frame closing symbol right |
| P1 | found within +/- 1 sample at 0 dB SNR; S1 / S2 read; CFO of +/- 50 kHz estimated |
| L1-pre, L1-post | CRC good down to the lowest data threshold |
| QPSK, 16-QAM, 64-QAM, 256-QAM at 1/2 and 5/6, plus 3/5, 2/3, 3/4, 4/5 at one constellation | TS out equals TS in at threshold + 3 dB |
| Threshold sweeps, 1 dB steps | within 1.5 dB of TS 102 831 Table 45 + Table 46 (software back end, 30 iterations); hardware back end within 0.5 dB of the software one |
| Every guard interval, 64-QAM | MER flat across GI (the 88fbe6f lesson) |
| 2 MHz (x3) path | as 6 MHz |
| Rotated QPSK and 16-QAM | software back end decodes |
| TI off, and one FEC block per TI block | both back ends |
| Frame lengths 15, 60, 200 symbols | lock within two frames |
| DVB-T regression | `run_checks.sh` and `run_phase0.sh` unchanged, bit for bit |

Bench and air, each step with the user's OK before any transmitter keys:
our TX into a B210 capture decoded by `dvbt2_ref.py`; our TX into a
consumer T2 receiver over a cable at 6 MHz (and 1.7 MHz if 2.3 is
pursued); PlutoSky R2 to LibreSDR over attenuators, then antennas; the
repeater in both cross-standard directions; 10 minutes with 0 bad packets
per mode, as in the QAM plan.

## 8. Daemons, API, web pages, repeater

### 8.1 `standard`

A `standard` field, `"dvbt"` (default when absent, so existing clients
and presets keep working) or `"dvbt2"`, in:

- `POST /api/tx/start`, `GET /api/tx/status`, `/boot/dvbt/presets.json`;
- RX `POST /api/config`, `GET /api/status`, `/boot/dvbt/rx_last.json`;
- the repeater page's Receive and Transmit cards (they call the two
  above).

`capabilities.standards` on both daemons lists what the loaded bitstream
and board support, from the new `CAP_VER` bits; a request for a standard
the bitstream lacks gets a 409 with a text that names the bitstream to
load. RX `standard` may also be `"auto"`: try DVB-T (TPS) and T2 (P1) in
turn, the way the guard interval is searched today.

Existing keys keep their meaning where it is the same (`freq_mhz`,
`bw_mhz`, `rf_port`, `atten_db`, `gi_sel` / `gi_str`, `modulation`,
`fec_rate`); `modulation` gains `256QAM` and `fec_rate` gains `3/5`,
`4/5` (and `1/3`, `2/5` with T2-Lite). T2-only settings go in one object
so they cannot be mistaken for DVB-T ones:

```json
"t2": {"profile":"base", "fft":"2K", "pilot_pattern":"PP4",
       "rotation":false, "fec_frame":"16k", "frame_symbols":200,
       "time_il":"off", "l1_modulation":"BPSK", "input_mode":"NM"}
```

### 8.2 L1 in the status

`GET /api/status` (RX) gets an `l1` object where DVB-T has `tps` (which
stays, with `valid:false`, while the standard is T2):

- `p1`: `s1`, `s2`, text (`T2_SISO`, `T2_LITE_SISO`, FFT size);
- `pre`: `guard_interval`, `pilot_pattern`, `papr`, `l1_modulation`,
  `num_t2_frames`, `num_data_symbols`, `cell_id`, `network_id`,
  `t2_system_id`, `t2_version`, `t2_base_lite`, `bwt_ext`;
- `post`: `num_plp`, and for the PLP `plp_id`, `modulation`, `code_rate`,
  `rotation`, `fec_type`, `num_blocks`, `time_il_length`, `time_il_type`;
- `frames`, `crc_errors`, `stable`, `age_s`, `supported`, `applied`, as
  `tps` has.

`decoder` gains `standard`, `pilot_pattern`, `rotation`, `back_end`
(`"hw"` / `"sw"`) and the reason when the software back end was chosen.
`locks` becomes `agc`, `p1`, `gi`, `eq`, `l1`, `fec`, `ts` for T2. New
counters: LDPC frames, failed frames, mean iterations, BCH-corrected
frames, BCH failures, BBFRAME CRC-8 errors; `ok_pkts` / `bad_pkts` stay.
`rx_note` explains an undecodable signal (8K, MISO, several PLPs, time
interleaving too long for the hardware path, rate too high for the
software path), as it does for hierarchical DVB-T today. `mer_db` works
as now once the slicer knows 256-QAM.

`GET /api/tx/status` shows the L1 it sends in the same shape.

### 8.3 Bit rate

`dvbt2_muxrate_bps()` next to `dvbt_muxrate_bps()`: the exact
N_FEC * (Kbch - 80) / T_F from the same function the frame builder uses to
size the frame (one source of truth, also used by the bench), so that the
mux's CBR slot clock (`g_mux.muxrate_bps`) matches the PLP to the packet.
All 11 call sites of `dvbt_muxrate_bps()` go through one
`tx_muxrate_bps(standard, ...)`.

The pages must stop computing the rate themselves: `repeater.html` and
`tx_standalone.html` each carry the DVB-T formula in JavaScript. Add
`GET /api/tx/modes?standard=...&bw_mhz=...` that returns the selectable
modes with their rates and C/N, and have the pages (and the aux stream's
headroom check of commit de68f8c) use it. The frame length makes the T2
rate depend on a setting the DVB-T formula has no slot for.

### 8.4 Web pages

`index.html` (receiver), `tx_standalone.html`, `repeater.html`,
`webcam_browser.html` and `Dashboard/dvbt.jsx`: a standard selector; the
constellation, code rate, guard interval and pilot pattern lists filled
from `/api/tx/modes`; the L1 panel in place of the TPS panel; lock stages
with P1 and L1; the software / hardware back end indicator and a clear
message when a mode needs the other bitstream. Menu labels say "DVB-T /
T2" only when `capabilities.standards` has both.

### 8.5 Repeater: T in to T2 out, and the reverse

The repeater joins the two daemons through UDP 127.0.0.1:5000 and
`dvbt_mux.h` rebuilds PSI and timing for the output rate
(`doc/dvbt_repeater_dev.md`), so the standards on the two sides are
independent by construction. What changes:

- Input and output each get a `standard`; the page's "channels must not
  overlap" and bit-rate headroom checks use the new rate function.
- **Which combinations a board can do** follows 3.3: T in / T2 out works
  on today's bitstream once phase 1 is in (all Z7020 boards). T2 in / T
  out and T2 / T2 work on the `dvbt` bitstream only at software-back-end
  rates and only if the front end fits; otherwise on the `dvbt2`
  bitstream. The page shows this from `capabilities`.
- **Duplex bandwidths:** 2 and 6 MHz in any mix, as today (2.3).
- **Latency and keying:** a T2 hop adds one to two T2 frames on each side
  (a frame is the unit of L1 and of time interleaving), so use short
  frames (2.5). `unkey_idle_ms` (2 s) and the repeat feed's deadman logic
  need no change. The receiver's re-lock after the far transmitter keys
  up is one to two frames plus LDPC start, to be measured against today's
  0.1 to 0.6 s.
- **CPU:** a T2 / T2 repeater on the software paths runs the transmit
  BICM, the receive BICM with LDPC, the mux and the web server on two
  A9 cores. `/api/perf` already reports per-process load; phase 2 has to
  show it holds, or T2 / T2 needs the hardware back end.
- **H.265:** the mux already treats stream type 0x24 as video
  (`mux_is_video()`), so nothing in T2 depends on the codec. The link is
  the other way round: T2's low-rate modes are only useful with H.265,
  and a T (H.264) to T2 repeater does not transcode, so the T2 output
  must carry at least the input's rate. The aux test card is H.264 at
  about 139 kbit/s and fits any T2 mode.
- `safety`, netmode, pairing: unchanged.

## 9. Phases

Effort is focused working time for whoever does it, in the QAM plan's
terms; that plan's 4.5 to 5.5 weeks went faster in practice, and I would
not count on the same here: this is a new standard, not one more
constellation.

### Phase 0: reference chain, measurements, decisions (1.5 to 2.5 weeks)

Work:

- `grdtv_t2_tx.py`, `dvbt2_ref.py` (TX and float RX), golden vectors,
  `run_t2_phase0.sh`; the test TS of `grdtv_common.py`.
- Compare the 16k LDPC tables with gr-dtv's and with DVB-S2 short frames.
- Try the Common Simulation Platform and a V&V stream (VV010-2KFFT) as
  second references; drop them if they cost more than a day.
- Measurements that the plan's decisions hang on:
  - per-block utilization of both Z7020 bitstreams and the Pluto+ one
    (`fpga_util_hier.tcl` on the existing routed checkpoints; read-only,
    when the Vivado machine is free);
  - on a board, RF muted: cells/s of a C transmit chain prototype, and
    coded Mbit/s of a NEON layered decoder (the aicodix C++ reference is
    a quick first number), with the daemons running;
  - TX DMA at 22 MB/s in symbol-mode framing (a dummy pattern is enough).
- Decide: symbol-mode word format; one or two bitstreams; LDPC route
  (rewrite or VHDL); TI default; which consumer receiver to buy.

Exit: gr-dtv TX to `dvbt2_ref.py` RX decodes every mode of 2.1 noise-free
and within 1.5 dB of Table 45 with noise; `dvbt2_ref.py` TX equals gr-dtv
stage by stage; the three measurements are written into this document;
the decisions are made with the user. Nothing ships.

Risk: low. The unknown is how much of gr-dtv's chain can be tapped for
stage dumps without patching it (its frame mapper works on whole frames).

### Phase 1: T2 transmit (2 to 3 weeks) - first thing that ships

Work: `dvbt2_tx.h`, `dvbt2_l1.h`, `dvbt2_tables.h`; symbol mode and the
P1 record in `dvbt_tx_core.v` / `dvbt_tx_axi.v`, `CAP_VER` bit 6;
`standard` and `t2` in the TX daemon, presets, `/api/tx/modes`, rate
function; TX pages; benches `tb_t2_host.cpp`, `tb_t2_tx_core.cpp`;
`run_checks.sh` cases; three bitstreams; images.

Exit:
- host test bit-exact against gr-dtv in every mode;
- TX core IQ decodes in `dvbt2_ref.py` with 0 errors, every GI / pattern
  pair, at 6 and 2 MHz; DVB-T checks unchanged;
- three bitstreams meet timing, with LUT / DSP / BRAM deltas recorded;
- on a board (user's OK): 0 underruns for 10 minutes at 6 MHz 64-QAM and
  the CPU load written down; a B210 capture decodes in `dvbt2_ref.py`; a
  consumer T2 receiver on a cable plays the test card at 6 MHz;
- T in / T2 out repeater runs on a Z7020 board.

Risk: low to medium. FPGA risk is small. The risks are ARM throughput at
6 MHz (fallback: compact cell format, or 256-QAM / 6 MHz limited at
first), and consumer-receiver pickiness about L1 details that gr-dtv
never exercised (TI off, short frames).

Useful on its own: a T2 signal source for everything after, T2 out on all
three boards including the Pluto+, and the answer to "does anybody's
receiver take it".

### Phase 2: T2 receive, front end + software back end (3 to 4 weeks)

Work: integer model of the front end; P1 correlator; `gi_sync.v` P1
hold; T2 `pilot_eq` variant; cell-mode DMA records; `dvbt2_rx.h` (L1,
frame demapper, deinterleavers, demappers incl. rotated, NEON LDPC, BCH,
deframe); RX daemon `standard`, `l1`, locks, `rx_note`, search; RX page;
benches `tb_t2_rx_front.cpp` and the host receive test; bitstream (in
`dvbt` if the phase 0 numbers allow, else a first `dvbt2`).

Exit:
- bench: gr-dtv and our TX, QPSK and 16-QAM, all rates, all guard
  intervals, 2 MHz and 6 MHz front end, cells equal to the integer model
  and TS out with 0 bad packets through the C back end; thresholds within
  1.5 dB of Table 45 + 46;
- board: 2 MHz QPSK 1/2 and 3/4 received from another board for 10
  minutes with 0 bad packets, CPU load recorded, DVB-T reception and
  repeater unaffected; L1 shown in `/api/status`;
- the measured software LDPC rate replaces the estimate in section 6.

Risk: medium. P1 and the pilot rework are new DSP in a design at 85 to
90 % DSP and +0.1 ns; the A9 may fall short of 3.3 Mbit/s coded with the
rest of the system running (then QPSK at 2 MHz with capped iterations, or
straight to phase 3).

### Phase 3: hardware back end (4 to 6 weeks) - the risky one

Work: 256-QAM demapper; fused deinterleaver; LDPC decoder P = 15 with
all eight tables, early stop, iteration cap from the fill level of its
input FIFO; BBFRAME records; frame demapper counter; `CAP_VER` bit 8;
daemon back end selection; benches `tb_t2_vectors.cpp`, `tb_t2_ldpc.cpp`,
`tb_t2_rx_axi.cpp`; the `dvbt2` bitstream for both Z7020 boards;
bitstream selection in the image, updater and Dashboard.

Exit:
- LDPC RTL bit-exact against the integer model; frame error rate within
  0.3 dB of the float model at 20 iterations;
- bench: 6 MHz QPSK to 64-QAM, all rates, 0 bad packets at threshold +
  3 dB, no FIFO overflow; thresholds within 0.5 dB of the software back
  end; 256-QAM reported, not required;
- both Z7020 bitstreams meet timing; utilization recorded;
- boards: 6 MHz 64-QAM 2/3 between two boards, 10 minutes, 0 bad packets;
  T2 in / T out and T2 / T2 repeater.

Risk: high. Fit and timing closure are both uncertain until built; the
LibreSDR is the tighter board. Fallbacks are in 6.3. A go / no-go check
belongs after the decoder alone has been synthesized out of context for
the Z7020 (two days into the phase), before the rest is written.

### Phase 4: completion (2 to 3 weeks, pick by need)

T2-Lite signalling and rates 1/3, 2/5; rotation in the hardware demapper
for QPSK and 16-QAM; standard 1.7 MHz (clock plan or resampler, per
question 1); `standard: "auto"`; threshold tuning (LLR scaling by code
rate, as `llr_hi_rate` did for DVB-T); docs (`plutoskyr2_dvbt.md`,
`dvbt_repeater.md`, `dvbt_repeater_dev.md`, `fpga/dvbt/README.md`); the
copy of the cores on the other branch.

Total: about 12.5 to 18.5 weeks of focused work for everything; 3.5 to
5.5 weeks to a shipped T2 transmitter.

## 10. Risks, in order

1. **LDPC decoder fit and timing on the Z7020** (phase 3). Mitigation:
   software back end first, out-of-context synthesis gate, P = 15, a
   second bitstream.
2. **No per-block utilization data today.** Every fit statement here is
   an estimate on top of totals. Mitigation: first task of phase 0.
3. **Nobody to talk to.** If no receiver in the user's community takes
   T2 at a bandwidth we can produce, the work serves only board-to-board
   links. Mitigation: questions 1 and 2 before phase 1 starts.
4. **ARM budget.** Transmit BICM at 6 MHz, receive BICM at 2 MHz, the mux
   and ffmpeg remux share two cores. Mitigation: measured in phases 0 and
   2, compact cell format, hardware back end.
5. **DSP and timing margin** for the P1 correlator and the pilot rework
   on the LibreSDR (21 DSP free, +0.17 ns). Mitigation: P2-pilot frame
   sync instead of a P1 correlator; share multipliers with the DVB-T
   path, which is idle while T2 runs.
6. **Our own receive reference.** With no independent T2 receiver in
   software, a mistake shared by `dvbt2_ref.py` and the RTL is caught
   only by gr-dtv's transmitter (which fixes most of it) and by a real
   receiver. Mitigation: V&V stream, Common Simulation Platform, consumer
   receiver.
7. **Two copies of the cores** (this branch and the LibreSDR branch,
   `fpga/dvbt/README.md`) get further apart with every phase.
8. **Licences.** gr-dtv is GPL-3.0-or-later like `package/dvbt`; we take
   algorithms and tables and write new code, as before. `aicodix/ira` is
   0BSD. The Common Simulation Platform is MIT.

## 11. Open questions for the user

1. Who receives the T2 signal: only our boards, or consumer receivers and
   other amateurs' equipment? Which receivers do you have or can get
   (model names)? This decides 6 MHz / standard 1.7 MHz against the
   non-standard 2 MHz, and whether phase 1 is worth shipping alone.
2. Is T2 transmit-only on the Pluto+ wanted, or is the Pluto+ out of
   scope for T2?
3. Are two bitstreams acceptable on the Z7020 boards (`dvbt` and `dvbt2`,
   switched by a reboot), if one cannot hold both hardware receivers?
4. Which matters more for T2 receive: 2 MHz weak-signal modes (software
   back end may be enough) or 6 MHz high-rate modes (needs the hardware
   LDPC)?
5. Is 256-QAM wanted at all? Transmit is free; receive adds to phase 3.
6. LDPC decoder: a new Verilog decoder modelled on `aicodix/ira` (my
   recommendation), or its VHDL used as is with a GHDL bench next to the
   Verilator ones?
7. May phase 0 run CPU and DMA benchmarks on a board with RF muted, and
   on which board (.158 as before)?
8. May phase 0 open the existing routed checkpoints in Vivado for the
   per-block report once your current builds are done?
9. Standard 1.7 MHz: if wanted, is "1.7 MHz in duplex only with another
   1.7 MHz channel" acceptable (no new RTL), or must it pair with 6 MHz
   (resampler, DSP)?
10. Should the H.265 work of issue #5 go first, as the issue suggests?
    Nothing here depends on it, but T2's low-rate modes are of little use
    without it.

## 12. Sources, and what was not verified

Read for this plan:

- This tree: `fpga/dvbt/README.md`, `fpga/dvbt/docs/` (all four),
  `fpga/dvbt/rtl/` module headers, `fpga/dvbt/sim/` scripts,
  `fpga/dvbt/scripts/build_bitstream.sh`, `doc/plutoskyr2_dvbt.md`,
  `doc/libre_dvbt.md`, `doc/plutoplus_dvbt.md`, `doc/fpga_usage.md`,
  `doc/dvbt_repeater.md`, `doc/dvbt_repeater_dev.md`,
  `doc/plutoskyr2_dvbt_build.md`, the daemons' API routes and rate code,
  `sysdef.xml` of the three `dvbt.xsa` files, issue cpicoto/tezuka_fw#5.
- ETSI EN 302 755 V1.4.1 (2015-07), from etsi.org: Tables 6(b), 46, 51,
  57, 58, 64, 65, 66, 67, 18, clauses 6.3, 6.5, 7.2.3, 9.8, Annex B table
  list, Annex I.
- ETSI TS 102 831 V1.2.1 (2012-08), from etsi.org: Tables 44, 45, 46,
  clause 10.2.3.
- GNU Radio `main`: `gr-dtv/lib/dvbt2/` directory listing,
  `dvbt2_framemapper_cc_impl.cc`, `dvbt2_pilotgenerator_cc_impl.cc`
  (through a summarizing fetch, not line by line).
- READMEs of github.com/drmpeg/gr-dvbt2, github.com/aicodix/ira,
  github.com/Oleg-Malyutin/sdr_receiver_dvb_t2; the project page of
  sourceforge.net/projects/dvb-t2-csp (search summary only).

Not verified, or my own estimate:

- Every LUT / DSP / BRAM figure for a new block, every throughput figure
  for the ARM, and the 88 % LUT ceiling: estimates. None comes from a
  synthesis run or a benchmark.
- The per-block split of today's bitstreams: not in the tree.
- Whether the Pluto+ utilization figure matches the `dvbt.xsa` now in
  the tree.
- The edge counts of the 16k LDPC codes and the iteration counts.
- The L1-post size used for the rate table (rates are good to about 1 %).
- The AD9363 clock plan for standard 1.7 MHz (3 * 131/71 MS/s with the
  x3 filters): derived, not tried.
- gr-dtv's common block names, whether its transmitter accepts
  `TIME_IL_LENGTH` = 0, and whether it has the DVB-T transmitter's
  invalid first symbol: to be found in phase 0. GNU Radio was not run for
  this plan (the conda environment did not start from this session).
- That gr-dtv has no T2 receiver: the directory listing was truncated.
- Everything in 2.6 about amateur practice, consumer receivers' bands and
  bandwidths, and HiDes: from memory or a search summary; the BATC forum
  thread could not be opened.
- Which DVB-S2 short-frame LDPC tables equal the T2 16k ones.
- Whether the Common Simulation Platform runs under Octave, and what the
  V&V streams contain beyond the IQ.
- Consumer receivers' acceptance of T2-Lite, of TI off, and of frames
  shorter than broadcasters use.

## 13. Answers from the user (2026-12-11)

- Question 1: only our boards for now. The user has commercial T2
  receivers to test with (models not yet given). So the non-standard
  2 MHz scaling is the working mode, and the commercial receivers serve
  as an independent check of the transmitter at a bandwidth they accept
  (risk 6), by cable.
- Question 4: 2 MHz first. Phase 2 (software back end) is therefore the
  receive target; phase 3 (hardware LDPC) waits until 6 MHz receive is
  asked for.
- Questions 2, 3 and 5 to 10: not answered yet.
