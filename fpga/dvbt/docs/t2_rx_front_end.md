# DVB-T2 receive front end

The front end takes baseband samples of a DVB-T2 signal and sends, per OFDM symbol of a
T2 frame, the 1705 carriers divided by a channel estimate, with the index of the symbol in the
frame and a channel state figure per carrier. Software (`app/dvbt/src/dvbt2_rxword.h`, then
`app/dvbt/src/dvbt2_rx.h`) does the rest: the last step of the equalizer, L1, de-interleaving,
LDPC, BCH, the transport stream. 2K, one transmitter (SISO), T2-Base, 8 P2 symbols, any guard
interval from 1/32 to 1/4, any pilot pattern.

The word format lives in `app/dvbt/src/dvbt2_rxword.h`.

It exists twice, with the same blocks:

- inside the receiver, `rtl/dvbt_rx_axi.v` / `rtl/dvbt_rx_core.v` (parameter `ENABLE_T2`, default
  1), selected at run time by `CTRL` bit 16. The decimator, `gi_sync` and the FFT port are the
  ones the DVB-T receiver uses; only `dvbt2_p1_detect` and `dvbt2_eq` are added. One bitstream
  receives DVB-T or DVB-T2. Bench: `sim/tb_t2_rx_axi.cpp` (section 9 of `sim/run_checks.sh`).
- alone, `rtl/dvbt2_rx_core.v`, with its controls and status as ports: the bench top for the
  impairment tests and thresholds, `sim/tb_t2_rx_core.cpp` (section 8). It is not what goes into
  a bitstream.

Status: simulation only. The front end is wired into `dvbt_rx_axi.v` and its registers are
there, but no bitstream was built with it (no synthesis, no timing) and it has not run on a
board.

## The split

| Step | Where | Notes |
|---|---|---|
| 2 MHz path: x3 decimation | FPGA, `decim3_fir.v` | the DVB-T block, unchanged |
| P1 detection | FPGA, `dvbt2_p1_detect.v` | finds the start of a frame; does not decode S1/S2 |
| Guard interval correlation, symbol timing, fractional frequency offset | FPGA, `gi_sync.v` in its T2 frame mode | the DVB-T block with a mode input |
| Whole carriers of frequency offset | software finds them, FPGA removes them (`icfo`) | see Limits |
| Guard interval | software tries the four (`gi_sel`) | as the DVB-T daemon does |
| 2K FFT | FPGA, the xfft of the DVB-T receiver | outside the core, same ports |
| Channel estimate from the P2 pilots, division by it, CSI | FPGA, `dvbt2_eq.v` | independent of the signal's configuration |
| Per symbol: common complex factor and phase slope from the symbol's pilots; noise estimate | software, `dvbt2_rxword_equalize()` | needs the pilot pattern, i.e. L1 |
| Picking the data cells, L1, frequency and time de-interleaving, demapping, LDPC, BCH, BB frames | software, `dvbt2_frame.h`, `dvbt2_rx.h` | unchanged |

Why the line is drawn there. Everything on the FPGA side is the same for every 2K SISO signal:
the P2 symbols have a pilot on every third carrier whatever the pilot pattern, so the FPGA needs
nothing from L1 and has no register that depends on it. What is left over after the division is
one complex number and one phase slope per symbol (common phase error, residual frequency offset,
gain, drift of the sample clock since the P2 symbols); finding them takes the scattered and
continual pilots, whose positions depend on the pilot pattern and on whether the frame has a
closing symbol, which only L1 tells. In software that is two passes over 1705 carriers per
symbol, small next to the LDPC decoder that follows.

The channel estimate is held for the frame: there is no estimate from the scattered pilots and no
interpolation in time. That is enough for a channel that does not change within a frame (a fixed
link); see Limits.

## Blocks

**`dvbt2_p1_detect.v`**. The P1 symbol is C | A | B, with C and B copies of parts of A shifted by
1/1024 of the sample rate. The input is shifted down by that amount (`u`), and two running sums,
`x[n] conj(u[n-542])` over 542 samples and `u[n] conj(x[n-482])` over 482, peak together on the
last sample of P1 at about 1024 times the mean power; ordinary symbols and noise give about 40
times. A P1 is declared above `p1_thr` (256) times the mean power; the block follows the maximum
and strobes 128 samples after the last one. `p1_hold` is high meanwhile. The mean power is a
short average with a peak hold, so that the end of a transmission is not taken for a P1.

**`dvbt2_p1_gate.v`**, between the detector and `gi_sync`, on with `p1_gate` = 1. Strong pulses on
the channel (radar) give detections as strong as real ones, and each of them moves the symbol grid
and costs a frame or more. All frames of a signal have the same length, so when three detections in
a row are equally far apart (to 64 samples), only detections within 64 samples of a multiple of that
distance are passed on, and `p1_hold` only from 2500 samples before. When three frames in a row have
no P1 at their time, the length is forgotten and everything passes until it is found again. A
distance under 16384 samples, shorter than any frame, is not taken for one. Frames that alternate
with FEF parts are not equally far apart: there the gate stays open.

**`gi_sync.v`, T2 frame mode** (`t2_mode` = 1; with 0 the block is the DVB-T one, bit for bit:
see Checks). Three additions:

- The samples that go to the FFT are taken 2048 samples late (from the delay line the correlator
  already has), so that a P1 is known before the samples after it are sent.
- On `p1_jump` (the detector's strobe) the symbol grid moves by the 2048 samples of the P1, and
  the symbols are numbered from 0 from there (`sym_tag`, given with each FFT window). The grid
  itself comes from the guard interval correlation of the frames before and is exact; the P1
  position only has to be right to within half a symbol. No FFT window is sent for the P1.
  The clock of `p1_jump` itself blocks a window start too: at GI 1/16 the window position inside
  the P1 is 7 samples before the jump on a clean signal, and FPGA files built before this was
  added lose frames at GI 1/16 when filters move the P1 peak there (1.7 to 6 MHz, up to 2 of 3 frames
  on the air).
- While `p1_hold` is high the tracker does not update (the P1 has no guard interval), and a
  timing slip the tracker asks for is applied at the next P1, not inside a frame.

`t2_icfo` whole carriers are added to the frequency correction of the NCO.

**`dvbt2_eq.v`**. Buffers an FFT frame, then goes through the carriers k = 0..1704 at one per
clock, 9 pipeline stages:

- P2 symbols: the pilot carriers (k = 0, 3, 6, ...), with the sign of the reference (carrier PRBS
  generated by an LFSR, xor the frame PN bit of that symbol), are added to a sum per pilot
  carrier (`hsum`, 569 entries of 20 + 20 bits), cleared at symbol 0.
- The channel at carrier k is the linear interpolation between the two pilot sums around it,
  scaled to 18 bits by a shift that depends on the number of P2 symbols in the sum.
- `Q = Y conj(H) / |H|^2`: leading one of `|H|^2`, 11 bits of mantissa into a reciprocal table,
  one multiplication, a shift. 12 bits, saturating.
- CSI = position of the leading one of `|H|^2` and two bits of mantissa: log2 of the channel
  power in quarter octaves.

P2 symbol l is divided by the sum over the P2 symbols 0..l, the data symbols by the sum over all
8. So the first P2 symbol is divided by itself (its pilots come out exact, its other carriers
with an estimate as noisy as one symbol's pilots), and the estimate gets better through the P2
symbols. This costs no symbol buffer; L1-pre and L1-post are BPSK or low order with strong
codes and the thresholds below include it.

The record of a symbol leaves about 2100 clocks after the FFT frame came in. FFT frames must be
at least 1720 clocks apart; they are 2112 apart at one sample per clock and guard 1/32.

## Registers

In `dvbt_rx_axi.v` (`0x43C30000`; the header of that file is the reference). `CAP_VER` bit 7 says
that the core has the T2 front end: `0x000700FF`, against `0x0006007F` for a core built with
`ENABLE_T2 = 0` (`0x0005009B` / `0x0004001B` without the HW FEC). Without the front end `CTRL`
bit 16 and the registers `0x4C`..`0x5C` read 0 and writes to them do nothing.

| Register | Bits | Meaning |
|---|---|---|
| `0x00` `CTRL` | 16 `t2_mode` (R/W, reset 0) | 1 = DVB-T2 front end: the DMA carries the symbol records below. 0 = DVB-T, exactly as before |
| | 0 `enable`, 2:1 `gi_sel`, 3 `soft_reset`, 4 `decim3_en`, 5 `rx_chan2` | as in DVB-T. `gi_sel` is the guard interval the core locks to; software tries the four. Bits 15:6 (FEC, pilot smoothing, constellation) are not used in T2 mode |
| `0x4C` `T2_CFG` (R/W) | 7:0 `icfo` | whole carriers of frequency offset to remove, signed, -128..127. Reset 0 |
| | 17:8 `p1_thr` | P1 threshold in units of mean power. Reset 256 |
| | 19:18 `cfo_avg` | averaging of the frequency estimate, in DVB-T too: over about 8, 4, 2 symbols or none (0..3). Reset 0. Software sets it by the channel width (`dvbt_narrow_cfo_avg`): at 62.5 kHz a symbol lasts 30 ms and the carriers are 35 Hz apart, so 8 symbols are too slow for an oscillator that drifts by a few Hz. Reads 0 in older bitstreams |
| | 20 `p1_gate` | 1 = refuse P1 detections at the wrong time (`dvbt2_p1_gate.v`). Reset 0, set by software. Reads 0 in older bitstreams |
| `0x50` `T2_STAT` (RO) | 0 `frame_sync` | a P1 was found while `gi_locked`: the symbols are numbered |
| | 31:16 `p1_count` | P1 symbols found (wraps) |
| `0x54` `T2_P1_PEAK` (RO) | 31:0 | P1 correlation at the last P1, in units of mean power / 256 (as a multiple of the mean power: about 1000 on a clean signal) |
| `0x58` `T2_REC_COUNT` (RO) | 31:0 | records sent |
| `0x5C` `T2_DROP` (RO) | 15:0 | FFT frames not turned into a record |
| | 31:16 | P1 detections the gate refused (wraps), `p1_refused` in the status |
| `0x08` `STATUS` | 0 `gi_locked` | as in DVB-T. `eq_locked` and `ts_locked` are 0 in T2 mode |
| `0x0C` `CFO_INC`, `0x10` `CORR_PEAK`, `0x14` `SYM_COUNT`, `0x18` `DMA_WORDS` | | as in DVB-T. `CFO_INC` is the fraction of a carrier the core found (without `icfo`): within half a carrier when it locks, then it follows the offset on past that, so that an offset near half a carrier does not make it jump by a whole one; `SYM_COUNT` counts FFT windows, which in T2 mode are sent for the symbols of a frame only; `DMA_WORDS` is 1706 times `T2_REC_COUNT` |
| `0x1C` `FFT_CFG` | | as in DVB-T. The reset value (FFT output divided by 64) is what the checks of section 9 use; divided by 32 (`0x0AA9`) is checked too |

How the wrapper handles the mode:

- `t2_mode` crosses to the sample clock with the rest of `CTRL` (the same shadow register and
  handshake), `T2_CFG` in a shadow of its own in the same handshake, and the four status values
  in the same snapshot as the DVB-T status.
- A change of `t2_mode` resets the receiver core and the FFT (`fft_aresetn`) for 16 sample
  clocks and sends the FFT its configuration word again. No `soft_reset` is needed around the
  change, in either direction. `T2_REC_COUNT`, `T2_DROP`, `p1_count`, `SYM_COUNT` and `DMA_WORDS`
  start from 0 after it.
- In T2 mode `pilot_eq`, the de-interleaver and the HW FEC are held in reset; in DVB-T mode
  `dvbt2_p1_detect` and `dvbt2_eq` are, and `gi_sync` has its `t2_mode` input at 0. The T2
  status registers read 0 in DVB-T mode.
- `T2_CFG` takes effect at once. A change of `icfo` inside a frame spoils that frame.
- `ENABLE_T2 = 0` leaves out `dvbt2_p1_detect`, `dvbt2_eq`, the mode reset and the registers;
  `vivado/integrate_dvbt_rx.tcl` sets it when `DVBT_RX_ENABLE_T2=0` is in the environment.

The ports of `dvbt2_rx_core.v` (the bench top) are the same values: `enable`, `gi_sel`,
`decim3_en`, `icfo`, `p1_thr`; `gi_locked`, `frame_sync`, `cfo_phase_inc`, `corr_peak_mag`,
`sym_count`, `p1_count`, `p1_peak`, `rec_count`, `drop_count`.

## Records

One record per OFDM symbol, 1706 words of 32 bits, little endian (`[15:0]` = `out_i`, `[31:16]` =
`out_q`).

| Word | Content |
|---|---|
| 0 | header: `[31:20]` = `0xD2E`, `[19:17]` = 0, `[16]` = P2 symbol, `[15:12]` = number of P2 symbols in the channel estimate used (1..8 in the P2 symbols, then 8), `[11:0]` = index of the symbol in its T2 frame, 0 = first P2 |
| 1 + k | carrier k = 0..1704, at frequency (k - 852) / T_U: `[11:0]` I, `[23:12]` Q, signed, the carrier divided by the channel estimate, pilots included; `[31:24]` CSI |

The scale of I and Q is not fixed: 613 per unit of cell amplitude in the data symbols and 613 to
980 in the P2 symbols, depending on the number of P2 symbols in the estimate (the pilot sum is
scaled by a shift, not a division). `dvbt2_rxword_equalize()` removes it with the common factor.
The largest value, a pilot at 7/3, is then 1430; values saturate at +-2047.

CSI is `floor(4 log2 |H|^2)` of the scaled estimate, so 0.75 dB steps, comparable between the
carriers of a frame. `dvbt2_rxword_csi()` turns it into a linear power.

The FPGA does not know how many symbols a frame has. It numbers the symbols from the P1 on and
keeps counting until the next P1; software takes the symbols L1 says the frame has and ignores
anything else. There is no record for the P1.

## Software side

Per record, in this order (`sim/tb_t2_rx_core.cpp` is the example):

1. `dvbt2_rxword_unpack()`: carriers, CSI, symbol index.
2. `dvbt2_rxword_equalize()` with the frame layout (`dvbt2_rx_layout()`, or
   `dvbt2_rxword_probe()` until L1 is decoded: the P2 symbols are the same for every signal). It
   fits `c exp(j theta (k - 852))` to the pilots of the symbol, weighted by the channel power,
   takes it out of all carriers and returns the sum of the squared error on the pilots. The slope
   of the previous symbol is the starting point, so a drift of several samples is not ambiguous.
3. `dvbt2_symbol_cells()`: the data cells of the symbol.
4. After the 8 P2 symbols `dvbt2_rx_l1()`; once the configuration is known, `dvbt2_rx_frame()` on
   each complete frame, with `n0` from `dvbt2_rxword_n0()` over the data symbols' pilots.

The noise figure is one number per frame. `dvbt2_rx_frame()` takes one `n0` for all cells, so the
CSI is used for the pilot fit only, not for the LLRs: see What remains.

## Checks

`fpga/dvbt/sim/run_checks.sh`, section 8. Signals: 5 T2 frames of 8 P2 + 24 data symbols from
`grdtv/t2_tx_model.cpp` (and two from gr-dtv's transmitter). A check passes when every FEC block
of 4 frames decodes and the transport stream equals the transmitter's input. The first frame of a
signal is spent on the guard interval lock.

- Clean, 8 modes: QPSK 1/2 GI 1/32 PP4, 16-QAM 2/3 GI 1/4 PP1, 64-QAM 3/4 GI 1/32 PP7, 256-QAM 3/4
  GI 1/32 PP4, 256-QAM 3/4 GI 1/4 PP1, 16-QAM 3/5 GI 1/16 PP2, 64-QAM 2/3 GI 1/8 PP3, QPSK 3/4
  GI 1/16 PP5. Five of them have a frame closing symbol. Noise on the pilots 48 to 54 dB below
  the cells: the floor of the fixed point arithmetic.
- White noise; frequency offsets of 0.37, -0.45 and 3.3 carriers (3 of them through `icfo`), and
  0.5 and -2.5 carriers with the search software (`tb_t2_rx_lock`);
  timing offsets; an echo of -6 dB at 40 and at 120 samples and of -10 dB at 24 samples; a sample
  clock off by +20 and -20 ppm; the x3 decimator; one sample every third clock; an FFT with 3000
  clocks of latency; input levels of 100 and 700 LSB RMS (nominal 400); a combination.
- Noise alone gives no P1 and no record.
- Lint with `-Wall`, also with `FFT_IN_BITREV=1` (simulated in section 9, not here).
- The three table files in `rtl/` equal what `sim/gen_t2_rx_tables.cpp` makes from
  `dvbt2_frame.h`.

Thresholds: lowest SNR, on a 0.25 dB grid, at which all 4 frames decode, the same noisy samples
for this front end (with its own synchronisation) and for the floating point reference receiver
`grdtv/t2_rx_model.cpp` (told where the frame starts, ideal timing). One noise realisation per
SNR, so each figure is good to about a quarter of a dB.

| Mode | RTL front end | t2_rx_model | Loss |
|---|---|---|---|
| QPSK 1/2, GI 1/32, PP4 | 1.00 dB | 1.25 dB | -0.25 dB |
| 16-QAM 2/3, GI 1/4, PP1, frame closing symbol | 9.00 dB | 8.75 dB | 0.25 dB |
| 64-QAM 3/4, GI 1/32, PP7, frame closing symbol | 15.50 dB | 15.25 dB | 0.25 dB |
| 256-QAM 3/4, GI 1/32, PP4 | 20.75 dB | 20.25 dB | 0.50 dB |
| 256-QAM 3/4, GI 1/4, PP1, frame closing symbol | 20.50 dB | 20.00 dB | 0.50 dB |

Both receivers use the same channel estimate in principle (P2 pilots, linear interpolation), so
the loss is the fixed point arithmetic, the 12-bit cells and the synchronisation.

Section 9, the front end inside `dvbt_rx_axi.v` (`sim/tb_t2_rx_axi.cpp`). The bench writes and
reads the registers over AXI-Lite on a clock of its own (2.2 AXI clocks per sample clock, not
locked to it), gives the DMA words to `app/dvbt/src/dvbt2_demod.h` (`dvbt2_demod_push`) in
pieces, and reads the status registers while the samples run. The FFT model takes its scaling
from the configuration word the wrapper sends and is reset by `fft_aresetn`. A check passes when
4 frames decode with every FEC block good, the transport stream equals the transmitter's input,
no word is outside a record, and the registers agree with what went over the ports
(`T2_REC_COUNT` x 1706 = `DMA_WORDS` = words seen, `T2_DROP` 0, `gi_locked`, `frame_sync`,
`p1_count`, the P1 peak between 256 and 2000 times the mean power, `CFO_INC` within 0.05 carriers
of the offset left after `icfo`, counters that never go back):

- Clean: QPSK 1/2 GI 1/32 and 256-QAM 3/4 GI 1/32. 64-QAM 3/4 at 17 dB SNR.
- 3.3 carriers of offset with 3 in `T2_CFG`; -2.4 carriers with -2 in `T2_CFG`, 15 dB SNR, the
  signal on RX2 (`CTRL` bit 5) with junk on RX1. With `T2_CFG` left at 0 the first one gives
  records but no L1, as it must.
- The 2 MHz path (`CTRL` bit 4) at 24 dB SNR; `FFT_CFG` `0x0AA9` with an FFT latency of 3000
  clocks; a core built with `FFT_IN_BITREV=1` (the setting of the bitstreams) with the FFT model
  in bit-reversed order.
- DVB-T, DVB-T2, DVB-T in one run, writing `CTRL` only (no soft reset): the transmit core's QPSK
  2/3 signal at 20 dB SNR through the HW FEC, then 16-QAM 2/3 GI 1/4 T2 (with `p1_thr` 300), then
  the DVB-T signal again. Both DVB-T passes lock with 0 bad packets and give the same DMA words,
  bit for bit; the T2 status registers read 0 in the DVB-T passes. Also with `FFT_IN_BITREV=1`.
- A core built with `ENABLE_T2=0`: `CAP_VER` `0x0006007F`, `CTRL` bit 16 and `0x4C`..`0x5C` read
  0, and the DVB-T signal, received with `CTRL` bit 16 written as 1, gives the same DMA words as
  the core with the front end.
- Lint of `dvbt_rx_axi` with `-Wall`, with and without the T2 front end, with and without the HW
  FEC, and with `FFT_IN_BITREV=1` (section 1).

DVB-T is unchanged: sections 1 to 7 of `run_checks.sh` print the same result lines with the T2
front end built into the receiver as before it.

## Limits

- **Whole carriers of frequency offset.** `gi_sync` finds the fraction of a carrier spacing
  only. The P1 is detected but not decoded, so the core does not find the whole carriers.
  Software has to: with a wrong `icfo` the pilots of the P2 symbols do not add up, L1 does not
  decode. The search is in `app/dvbt/src/dvbt2_search.h`: frames received before a step are passed
  over, two whose L1 does not decode after it end a try (about 0.5 s a step at 2 MHz), and the
  offsets are tried outwards from the last good one, at the start from the offset the daemon has saved
  for the transmitter last received (`/boot/dvbt/rx_offset`, in ppm). A round covers 8 carriers to each side,
  every third one 25 ppm. A lock right after a step is in doubt until three
  more L1 have decoded, since its frame may have been received before the step. One carrier is 3.35 kHz at 6.857 MHz sample
  rate, 0.9 kHz in a 1.7 MHz channel.
- **Half a carrier.** Within 0.002 carriers of an exact half (at 25 dB SNR; 0.007 at 6 dB) the
  fraction of `gi_sync` jumps between +0.5 and -0.5 and frames are lost until the offset drifts
  away from there. Not handled.
- **FFT out of step.** In T2 mode the FFT window is behind the symbol counter, and `gi_sync`
  drops its lock at a point where 13 samples of a window have gone to the FFT already. The xfft
  counts samples, ignores TLAST and is not reset by the loss of lock, so every later window
  starts 13 samples early, 13 more after each further loss: MER 15 to 16 dB at most after one
  loss, 13 after two, 11 after three. Only `enable` = 0 clears it. Software does that when it
  sees the lock go, or the MER fall and stay low (`t2_align_poll()` in `dvbt2_search.h`). A
  later core should finish the window, or reset the FFT, when it loses lock.
- **Guard interval** is not detected either: software tries the four values of `gi_sel`
  (same file).
- **Channel must hold still for a frame.** The estimate is from the P2 symbols only. Nothing
  follows a channel that changes within a frame (mobile reception, fast fading).
- **Echoes.** The interpolation between pilots 3 carriers apart is linear, as in `t2_rx_model`.
  Measured floor of the pilot error: 40 dB with an echo of -6 dB at 40 samples; about 22 dB with
  -6 dB at 120 samples and 25 dB SNR (16-QAM decodes). 256-QAM did not decode with -6 dB at 200
  samples in an earlier build of this front end. A longer interpolator would lift this;
  the pilot spacing itself allows echoes up to a third of the symbol.
- **Sample clock offset** is not tracked in the FPGA: the FFT window does not move within a
  frame, and software removes the resulting phase slope per symbol. With frames of 32 symbols,
  +-20 ppm decodes at 256-QAM (drift 1.2 samples, pilot error 31 dB below the cells); 60 ppm does
  not. The drift grows with the frame length and the window has 8 samples of margin towards the
  next symbol, so for the longest frames (250 ms) the limit is a few ppm. Not tested with frames
  longer than 32 symbols.
- **Timing slips** asked for by the tracker wait for the next P1. Not exercised by a bench case
  that forces one.
- **Input level.** 100 to 700 LSB RMS at the 12-bit input were tested (700 with clipping). At
  40 LSB the guard interval lock was unstable in an earlier build; not looked into.
- **First frames.** The frame in which `gi_sync` locks is lost, and the frame from which software
  takes L1 for the first time is decoded only if it keeps the P2 cells (the bench does).
- **Change of mode.** Software must set `gi_sel` and `T2_CFG` for the new signal itself; the
  wrapper only resets the receiver. A change of `gi_sel`, `decim3_en` or `rx_chan2` alone does
  not reset anything (as in DVB-T): `gi_sync` loses lock and finds the new signal by itself,
  which was not tried in T2 mode.
- **FFT scaling.** T2 mode uses the FFT as DVB-T does (`FFT_CFG`, divided by 64 by default).
  The bench of section 8 divides by 32; for `dvbt2_eq`, 400 LSB RMS divided by 64 is what 200 LSB
  divided by 32 is, inside the 100 to 700 LSB tested there, and section 9 runs at 64. With the
  Xilinx xfft itself (rounding, latency, back-pressure) nothing was run.
- **Not handled:** 8K and other FFT sizes, extended carrier mode, MISO, PAPR tone reservation
  beyond what `dvbt2_frame.h` knows, FEF parts, T2-Lite, S1/S2 of the P1.

## Logic estimate

Counted from the source, not synthesised: no Vivado run was made. Multipliers are counted as
written; whether a small one ends up in a DSP48 or in LUTs is the tool's choice.

| Block | Multipliers | Block RAM (RAMB36 equivalents) |
|---|---|---|
| `dvbt2_p1_detect` | 4 of 16x9 (frequency shift), 8 of 17x16 (two complex correlators), 2 of 16x16 (power), 1 of 10x25 (threshold) | delay lines 482x32, 542x34, 542x50, 482x50, 964x36 and a 1024x18 ROM: about 5.5 |
| `dvbt2_eq` | 4 of 16x18 (Y conj H), 2 of 18x18 (power of H), 2 of 35x12 (reciprocal; wider than one DSP48, so 2 each or LUT help) | input buffer 4096x32 (4), pilot sums 1024x40 (1.5), reciprocal ROM 2048x12 (1): about 6.5 |
| `gi_sync` T2 mode | none | none (uses the delay line that is there) |
| Total new | 23 multipliers, about 21 to 25 DSP48 if all are mapped to DSP | about 12 |

Registers and LUTs: the two new blocks hold roughly 1500 flip-flops (pipelines, running sums,
counters) and the logic is adders, three priority encoders/shifters and small state; an order of
1500 to 2500 LUTs. This is a guess from reading the source.

Against the headroom in the plan (`doc/` DVB-T2 plan: PlutoSky R2 about 12300 LUT, 33 DSP, 49.5
BRAM free; LibreSDR about 9100 LUT, 21 DSP, 49.5 BRAM free): BRAM and LUTs are not the issue, the
multipliers are close on the LibreSDR. If they do not fit, the 4 multipliers of the P1 frequency
shift can be a CORDIC or LUT logic, and the P1 detector can run its correlators at 9 bits instead
of 16. When the T2 front end shares `gi_sync`, the decimator and the FFT with the DVB-T receiver,
only the two new blocks are added; `pilot_eq` and the rest of the DVB-T chain stay as they are.
That is how `dvbt_rx_axi.v` is built now (`ENABLE_T2 = 1`), so the table above is what the T2
mode adds to the receiver; the wrapper itself adds about 260 flip-flops (register, shadow and
snapshot bits; counted from the source). `ENABLE_T2 = 0` builds the receiver without any of
it, for a board where the multipliers do not fit.

## What remains

For hardware:

- Synthesis, timing (the reciprocal multiplication and the 36-bit priority encoder are the long
  paths as written; the new blocks are inside `u_dvbt_rx_core`, so `vivado/dvbt_timing.xdc`
  gives them the same 4-cycle check as the DVB-T blocks) and a bitstream. The new CDC registers
  follow the names `vivado/dvbt_cdc.xdc` matches (`cdc_*_shadow`, `iq_*`, `cdc_snap_*_iq`,
  `axi_*_snap`); that they are in fact covered has to be checked with `report_exceptions` /
  `report_cdc` in the first build. Whether the multipliers fit on each board is open (see above).
- A test on air or over a cable against a real T2 modulator, including the sample clock offset
  between two boards and real frame lengths.

Improvements, by expected value:

- Whole-carrier frequency offset in the FPGA or from a P1 record sent to software (which would
  also give S1/S2).
- Sample clock tracking: software already measures the slope per symbol; feeding the drift per
  frame back to the window position (or to the tracker) would remove the frame length limit.
- A longer interpolator between the P2 pilots for long echoes.
- Per-cell noise: `dvbt2_rx_frame()` takes one `n0` per frame. With a per-cell weight (the CSI is
  in the record) cells in a notch of the channel would count less in the LDPC decoder; this needs
  a change in `dvbt2_rx.h`, which is outside this work.
