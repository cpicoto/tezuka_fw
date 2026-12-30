# DVB-T2 receive: hardware back end (design note)

Back end B of `doc/dvbt2/dvbt2_port_plan.md` (section 5, blocks 9 and 11 to 18), phase T3 of
`doc/dvbt2/implementation_plan.md`: the chain between the T2 front end (`rtl/dvbt2_eq.v`) and
the hardware LDPC decoder (`rtl/dvbt2_ldpc_dec.v`, `docs/t2_ldpc_decoder.md`), and the records
that carry the decoded FEC blocks to software.

Status: built for both Zynq-7020 boards (15 Dec 2026) and run on both (16 Dec 2026):
6 MHz DVB-T2 from QPSK to 256-QAM 2/3 without a bad block (`doc/dvbt2/verified_results.md`).
It is an optional FPGA file, without the Maia core: `doc/dvbt2/hardware_decoder.md`. Wired into `dvbt_rx_core.v` /
`dvbt_rx_axi.v` behind the parameter `ENABLE_T2_BE` (default 0), with registers and the DMA
stream (section 8). Section 7 says what was checked and how;
figures marked [est] are estimates, everything else was measured in simulation or by Vivado.

## 1. Scope

2K, SISO, one PLP of type 1, 16 200-bit FEC frames, code rates 1/2 3/5 2/3 3/4 4/5 5/6, QPSK
16-QAM 64-QAM 256-QAM, pilot patterns PP1 PP2 PP3 PP4 PP5 PP7 with and without a frame closing
symbol: what `app/dvbt/src/dvbt2_frame.h` builds.

- Time interleaving: `TIME_IL_LENGTH` = 0 (off, the transmitter's default), and
  `TIME_IL_LENGTH` = `PLP_NUM_BLOCKS` (one FEC block per TI block, `TIME_IL_TYPE` 0). Those are
  the two cases in which a FEC block's cells are contiguous in the frame (port plan 2.5).
  Anything else (`0 < TIME_IL_LENGTH < PLP_NUM_BLOCKS`) needs the whole frame in memory and
  stays with the software back end.
- Rotated constellations: **not supported**; software path. The Q component of a rotated cell
  belongs to the next cell of the FEC block and the demapper becomes two-dimensional (port plan,
  note on blocks 13 and 14). The transmitter sends unrotated cells unless asked
  (`dvbt2_cfg_t.plp_rotation` = 0 by default in `dvbt2_tx.cpp` and `t2_tx_model`), so the default
  is covered.
- High efficiency mode, several PLPs, 64 800-bit frames: not supported, as in the software.

## 2. The split

| | Where | |
|---|---|---|
| P1, guard interval sync, FFT, channel estimate from the P2 pilots, division | FPGA front end, unchanged | `dvbt2_rx_core.v` / `dvbt_rx_core.v` |
| Records of the 8 P2 symbols of every frame | FPGA to software, as today | format of `dvbt2_rxword.h` |
| L1-pre, L1-post (from those records) | software, as today | `dvbt2_rxword_equalize`, `dvbt2_rx_l1` |
| Configuration of the back end from L1 | software writes registers | section 3 |
| Per-symbol correction (common factor, phase slope), noise on the pilots | **FPGA** | `dvbt2_be_corr.v` |
| Data cells out of the carriers, frequency de-interleaver, PLP cells out of the frame | **FPGA** | `dvbt2_be_corr.v`, `dvbt2_be_map.v` |
| Cell de-interleaver (and the one-block time de-interleaver) | **FPGA** | `dvbt2_be_cells.v` |
| Soft demapper, bit de-interleaver | **FPGA** | `dvbt2_be_demap.v` |
| LDPC | **FPGA** | `dvbt2_ldpc_dec.v` |
| Records: kLdpc bits per FEC block + header; one status record per frame | FPGA to software | `dvbt2_be_out.v`, section 4.5 |
| BCH, BB de-scrambler, BBHEADER, CRC-8, sync bytes | software | `BchCode::decode` and the tail of `dvbt2_rx_frame` |

The back end is a separate module (`rtl/dvbt2_rx_be.v`) fed with the word stream of `dvbt2_eq`.
It passes the records of the P2 symbols on unchanged (`cfg_p2_fwd`, also while `enable` is 0),
so software can decode L1 before it enables the back end and in every frame after (FRAME_IDX, a
change of mode). The records of the data symbols are not passed on. With the back end not
used, the stream of `dvbt2_eq` goes to the DMA as today and software does everything (back end A).

## 3. Configuration (written by software after L1)

The back end knows nothing about the signal by itself. Software decodes L1 from the P2 records
of a frame, checks that the mode is one the back end handles (section 1), writes the values
below and then sets `enable`. The back end starts with the next symbol 0 it sees. On a change
of mode: clear `enable` (at least 8 clocks of the slower clock; this empties everything), write,
set `enable`. All values must be static while `enable` is 1: they are read in both clock domains.

| Input of `dvbt2_rx_be` | Bits | From | Used for |
|---|---|---|---|
| `enable` | 1 | - | 0: back end empty and idle. 1: armed |
| `cfg_p2_fwd` | 1 | software's choice | 1: the P2 records are passed on |
| `cfg_ppi` | 3 | L1-pre PILOT_PATTERN (0..4 = PP1..PP5, 5 = PP7) | pilot positions and amplitudes, cells per data symbol (1522, 1532, 1596, 1602, 1632, 1646), cells of the frame closing symbol |
| `cfg_data_symbols` | 12 | L1-pre NUM_DATA_SYMBOLS | symbols per frame = 8 + this |
| `cfg_fc` | 1 | guard interval and pilot pattern (`dvbt2_frame_t.n_fc != 0`) | 1: the last symbol is a frame closing symbol |
| `cfg_l1post_cells` | 11 | L1-pre L1_POST_SIZE | L1 cells at the start of each P2 symbol: 230 + this / 8 |
| `cfg_mod` | 2 | L1-post PLP_MOD | cells per FEC block (8100, 4050, 2700, 2025), demapper, bit de-interleaver |
| `cfg_cod` | 3 | L1-post PLP_COD (0..5) | LDPC code, kLdpc |
| `cfg_plp_cells` | 21 | PLP_NUM_BLOCKS x cells per block | where the PLP ends in the frame (`dvbt2_frame_t.plp_cells`) |
| `cfg_ti` | 1 | 1 when TIME_IL_LENGTH = PLP_NUM_BLOCKS, 0 when it is 0 | the row / column step of the time de-interleaver |
| `cfg_max_iter` | 6 | software's choice (22 covers 256-QAM at 6 MHz on 100 MHz) | LDPC iteration limit |

Not needed by the FPGA: the guard interval (a front end register already), the L1-post
constellation, FRAME_IDX, the PLP's rotation flag (software must not enable the back end when it
is set), the BCH and BB framing parameters. The frame closing symbol flag is not in L1; software
derives it as `dvbt2_frame_init` does. `tb_t2_rx_be.cpp` (function `onP2`) is that software in
the bench: it is the reference for the driver.

Status outputs: slope and gain of the last symbol, frames broken, P2 records dropped, two
overflow flags (section 7, limits).

## 4. Blocks and data formats

Two clock domains: the sample clock `clk` (one carrier per clock while a record passes) and the
decoder clock `dclk` (100 MHz; the bench runs it at 14.6 times the sample clock, the ratio of
100 MHz to 48/7 MHz, and at 8.6 and 20.9 times). The crossings are two `dvbt_async_fifo`.

```
 dvbt2_eq --records--> dvbt2_be_corr --data cells--> dvbt2_be_map --{address, cell} / marks--> FIFO   (clk)
      |                 (pass 1: pilots,              (frequency de-interleaver table,              |
      |                  pass 2: correction)           frame de-mapper, block boundaries)           v
      |                                                                                       dvbt2_be_cells  (dclk)
      +--P2 records--> [2048-word FIFO] --+                                                 cell memory, read in
                                          v                                                  de-interleaved order
 DMA <------------------------------- arbiter <-- FIFO <-- dvbt2_be_out <-- dvbt2_ldpc_dec <-- dvbt2_be_demap
                                        (clk)             (records)        (random-access       (metric, gain,
                                                                             LLR writes)         column counters)
```

### 4.1 `dvbt2_be_corr`: per-symbol correction, noise, data cells (clk)

Input: the word stream of `dvbt2_eq` (header, then 1705 words of 12-bit I, 12-bit Q, 8-bit CSI).
What `dvbt2_rxword_equalize` does in software, with the slope term, in two passes over a symbol.

Pass 1, as the carriers arrive (they are also written to a 2048 x 24 bit buffer):

- every carrier is turned by `-theta (k - 852)`, `theta` being the slope found up to the previous
  symbol of the frame (0 at symbol 0), with a 24-bit phase accumulator, a quarter-wave table of
  1024 entries (addressed with the top 12 bits of the phase) and four products;
- the pilots of the symbol (P2 pilots; scattered, continual and edge pilots by pilot pattern and
  symbol index; those of the frame closing symbol) are summed for each half of the band,
  `S[h] += sign * W * A * v`, `WW[h] += W * A^2`, with `A` the pilot amplitude (4/3, 7/4, 7/3,
  sqrt(31)/5, as round(256 A) and round(256 A^2)) and `W` a power of two from the CSI:
  `W = 2^(e - eref + 6)`, `e` = CSI / 4 (octaves), `eref` the largest `e` of the previous record,
  0 when more than 6 octaves (18 dB) below it, at most 2^7.

Between the passes (about 100 clocks, sequential): the sums are scaled to 13 bits of `WW`, a
CORDIC (16 iterations) gives phase and magnitude of `S[0]` and `S[1]`, then

- slope step `d = (phase1 - phase0) / 852.5` (the two half-band sums are taken as 852.5 carriers
  apart: the centroids are not computed, see "departures"), `theta += d`;
- common phase = `phase0 + (phase1 - phase0) / 2`;
- gain `G = 128 * 2^16 * WW / (|S[0]| + |S[1]|)` by a sequential divider.

Pass 2, from the buffer: every carrier is turned by `-theta (k - 852) - common phase` (second
rotator), multiplied by `G`: unit cell amplitude = 2048 (14 bits). The data carriers go out as
cells of 9 + 9 bits, unit amplitude = 128 (clamped to +-255, i.e. +-1.99; the corner of
256-QAM is at 1.15). On the pilots of the data and frame closing symbols the squared distance
to the reference is summed (`(e / 4)^2` with `e / 4` clamped to +-2047, units of 1/512): the
noise figure of the frame is that sum and the number of pilots; `n0 = sum / pilots / 2 / 512^2`
is the `n0` of `dvbt2_rxword_n0`.

Pass 2 of a symbol runs while the next symbol arrives; it stays ahead of the writes in the
carrier buffer. Headers must be at least 2112 clocks apart (they are, at one sample per clock
with the shortest guard interval), and symbol 0 at least 4160 clocks after the last symbol of
the frame before (the P1 symbol is in between).

Frame logic: a frame starts with the header of symbol 0 while `enable` is 1; the symbols must
come in order up to 8 + `cfg_data_symbols` - 1. Any other header, or one that arrives before the
symbol before went into pass 2, breaks the frame: counted, a "broken" frame end goes down the
chain, and the next symbol 0 starts again.

### 4.2 `dvbt2_be_map`: frequency de-interleaver, frame de-mapper (clk)

- Frequency de-interleaver: the permutation `H` of the symbol (10-bit sequence, bit permutation
  by symbol parity, kept where below the symbol's cell count: 1118, C_data or N_FC) is generated
  into a table of 2 x 2048 entries, one bank per parity, when the header of the symbol arrives
  and the bank does not already hold that table (2048 clocks; pass 2 waits for it). Cell `n` of
  the symbol belongs at position `H[n]`: a write address, no cell is moved.
- Frame de-mapper: position `p` of a P2 symbol is a PLP cell when `p >= 230 + l1post / 8`; the
  PLP cell index is the running count of such positions, the data symbols following. Cells with
  an index of `cfg_plp_cells` or more (dummy cells, the unmodulated cells of the frame closing
  symbol) are dropped, and so are the L1 cells.
- Each PLP cell is sent to the decoder clock domain with its address in the cell memory:
  `(frame base + PLP index) mod 12288`. After each symbol one word per FEC block that is now
  complete, with the block's base address, its number in the frame and the frame counter; after
  the last symbol of a frame two words with the noise sum and the pilot count. A frame starts
  where the next FEC block would have, also after a broken frame.

FIFO word, clk to dclk, 36 bits (16 entries, distributed RAM): `[35:34]` type.
0 cell: `[31:18]` address, `[17:9]` I, `[8:0]` Q. 1 block: `[31:24]` frame, `[23:14]` block,
`[13:0]` base. 2 noise: `[33:0]` sum. 3 frame end: `[33]` broken, `[27:8]` pilots, `[7:0]` frame.

### 4.3 `dvbt2_be_cells`: cell memory and cell de-interleaver (dclk)

One memory of 12 288 cells x 18 bits (six block RAMs of 2048 x 18), used as a ring: the
frequency de-interleaver, the frame de-mapper and the write side of the cell de-interleaver are
all in the write address. The frame is never in memory as a whole (300 000 cells at 200
symbols); a FEC block is read as soon as it is complete. The ring must hold the block being
read (8100 cells with QPSK) and what is written meanwhile (up to 1645 cells of the block's last
symbol beyond it and the next symbol, 1646): 11 391 cells.

Blocks wait in a queue of 16 (with the frame end words, so that a frame end leaves after its
blocks). A block is read once, in de-interleaved order, one cell per three clocks at most:
cell `w` of the block is at `perm[w]`, the sequence of the standard's cell interleaver
(EN 302 755 clause 6.4: an LFSR of 11 to 13 bits, values below the block length), generated as
the block is read; no table. The shift of the permutation is that of the first FEC block of a
TI block, 0, in both supported cases. With `cfg_ti` = 1 position `a` becomes
`5 (a mod R) + a / R`, `R` = cells per block / 5 (the row / column time interleaver of one
block).

A cell written onto a block that is still waiting or being read sets a flag that goes into the
record of every block then in the ring (bit 16 of word 0), and a sticky status bit.

### 4.4 `dvbt2_be_demap`: soft demapper and bit de-interleaver (dclk)

One LLR per clock. Per cell and label bit (even bits from I, odd bits from Q): the max-log
metric `m = S |y| + C`, sign changed for the first bit of an axis when `y < 0`; `S` and `C`
from a table by constellation, bit and region of `|y|` (up to 8 regions, 7 thresholds). This is
exactly the piecewise-linear function `qamDemapBlock` interpolates from its table, in units
that make `S` an integer.

Scale: the LDPC decoder is a min-sum decoder; it needs resolution, not a calibrated noise
variance. As `LdpcCode::decodeFast8` does in software, the LLRs are scaled to a mean magnitude:
24 of the +-31 the decoder takes (measured: 12 cost 0.75 dB at 256-QAM, 20 to 28 cost 0.25 dB
or less, section 7). The gain is `24 * 16200 * 2^16 / sum of |m|` of the block *before* (a
sequential divider between blocks; a constant per constellation after a reset), so a block is
read once: the mean changes little from block to block and only clipping and rounding depend
on it. The noise figure of 4.1 is therefore not used inside the FPGA; it is status for software
(MER).

Bit de-interleaver, as a write address into the decoder's input buffer: the decoder's memory is
organised as 45 groups of 360 bits, word = group x 9 + lane mod 9, lane = lane / 9
(`t2_ldpc_decoder.md`), and the *parity-interleaved* order of the standard is exactly that
order (bit `n` of it is lane `n mod 360` of group `n / 360`). So for 16/64/256-QAM the address
of a label bit is its place in the column-twist interleaver: column = demultiplexer table of
the bit, and one small counter set per column (group, lane / 9, lane mod 9, row), stepped once
per row and started from a table (twist). No memory of LLRs, no permutation table. QPSK has no
bit interleaver: the same counters in codeword order (the parity bits go round the `q` parity
groups).

The decoder got a random-access write port for this (`ra_valid`, `ra_word`, `ra_lane`,
`ra_llr`, and `ra_last` on a clock of its own after the last write; its stream input is
unchanged and still what `tb_t2_ldpc` uses).

### 4.5 `dvbt2_be_out` and the records (dclk, then clk)

32-bit words on `out_valid` / `out_ready`, `out_last` on the last word of a record, magic
`0xD2B` instead of the `0xD2E` of the symbol records.

```
FEC block record, 2 + ceil(kLdpc / 32) words (227 to 419)
  word 0   [31:20] 0xD2B  [19:18] 01  [17] LDPC parity checks passed  [16] cells may have been overwritten
           [15:10] LDPC iterations  [9:0] FEC block number in the frame
  word 1   [31:24] frame counter (frames since enable, modulo 256)  [18:16] PLP_COD  [15:14] PLP_MOD
           [13:0] kLdpc
  word 2+  the kLdpc bits (the BCH codeword): bytes in the order of the bits, first bit in bit 7
           of a byte, first byte in bits 7:0 of a word; the last word is filled with zeros
Frame record, 3 words, after the block records of its frame
  word 0   [31:20] 0xD2B  [19:18] 10  [17] frame broken (a symbol missing: not all its blocks were sent)
           [7:0] frame counter
  word 1   noise sum, bits 31:0          word 2   [31:30] noise sum, bits 33:32  [19:0] pilots in that sum
```

The P2 records keep their format (1706 words). They wait in a FIFO of 2048 words while a block
record is sent; records are never interleaved, P2 records go first. A P2 record is taken only
when it will fit whole (at most 340 words waiting), otherwise it is dropped and counted.

## 5. Size and speed

Vivado 2023.2, out of context, xc7z020clg400-1, `dvbt2_rx_be` with a stand-in of 16 registers
for the LDPC decoder (`sim/t2_be_ooc.tcl`), placed and routed, clocks 16 ns (`clk`) and 10 ns
(`dclk`), asynchronous to each other:

| | LUT | FF | RAMB36 | RAMB18 | DSP48 | |
|---|---|---|---|---|---|---|
| `dvbt2_be_corr` | 1975 | 1312 | 1 | 2 | 18 | carrier buffer 2048 x 24; the tables partly in LUTs |
| `dvbt2_be_map` | 344 | 253 | 1 | 1 | 0 | frequency de-interleaver table 4096 x 11 |
| `dvbt2_be_cells` | 358 | 305 | 6 | 0 | 0 | cell memory |
| `dvbt2_be_demap` | 478 | 276 | 0 | 0 | 2 | |
| `dvbt2_be_out` | 111 | 95 | 0 | 0 | 0 | |
| two FIFOs, P2 FIFO, arbiter | 253 | 325 | 4 | 0 | 0 | records 1024 x 33, P2 records 2048 x 32 |
| **Total without the decoder** | **3518** (6.6 %) | **2582** | **12** | **3** | **20** (9.1 %) | 13.5 block RAM tiles (9.6 %) |
| LDPC decoder (`t2_ldpc_decoder.md`, its own run) | | | | | | 27.5 tiles |

From `route_util.rpt`: "Slice LUTs 3518", "Slice Registers 2582", "Block RAM Tile 13.5",
"DSPs 20". From `route_timing.rpt`: WNS 0.348 ns, WHS 0.028 ns, no failing endpoint of 7610;
`clk` WNS 0.855 ns at 16 ns (66 MHz), `dclk` WNS 0.348 ns at 10 ns (103 MHz). The paths to and
from the real decoder are not in this run.

Against the estimates made before any synthesis (12.5 tiles, 2200 to 2600 LUT, 13 to 15
DSP48): one tile more (the P2 FIFO holds a whole record), 900 LUT and 5 DSP48 more, nearly all
in `dvbt2_be_corr`, which nobody has tried to make smaller yet (the pilot and sine tables are
partly in LUTs, the two rotators and the noise squares use 18 DSP48).

The port plan had 8 tiles for blocks 9 and 14 (a 16 200 x 6 LLR memory in two banks and a
permutation ROM). This design has no LLR memory of its own and no ROM for the three
permutations, but keeps cells (18 bits) instead of LLRs, and QPSK needs 8100 of them per block:
the cell memory is what costs. With 8192 cells (4 tiles) every mode but QPSK would fit.

## 6. Throughput

At 256-QAM, 6 MHz, PP7 a FEC block arrives every 378.9 us = 37 895 decoder clocks. The demapper
writes a block in 16 200 clocks (one LLR per clock; with QPSK the cell fetch limits it to
24 300), while the decoder works on the block before (its input buffer is free once it has
copied a block in, 410 clocks). So the chain needs max(16 300, decoder time) clocks per block;
the decoder at 20 iterations needs up to 33 429.

Output stream: at one word per sample clock the P2 records (1706 words per P2 symbol) and the
block records together are more than the stream carries while the P2 symbols pass at guard
interval 1/32 (256-QAM, rate 5/6: about 2200 words per 2112 clocks). The excess, about 700
words per frame [est], waits in the record FIFO (1024 words), in the decoder and in the cell
memory. Clearing `cfg_p2_fwd` once L1 is known removes it.

## 7. Verification, limits, departures

`sim/run_t2_be.sh` builds and runs everything below (WSL, g++ 13, Verilator 5.020; under two
minutes on 32 cores): 54 checks, all pass. Nothing here ran on a board, in a bitstream, or
with the AXI wrapper.

| Step | What | Result |
|---|---|---|
| 1 | The generated files are the generator's output; the maps of the model `t2_be_model.h` against the software, exactly | pilots of 4.1 million carriers, frequency de-interleaver and frame de-mapper for 3.0 million PLP cells (6 pilot patterns x 4 guard intervals x 4 constellations), cell de-interleaver (4 constellations, TI off and one block), LLR addresses against `bitInterleaverMap` (4 x 6 x 16 200 bits): equal. Demapper metric against `qamDemapBlock`: within 0.49 units (a 256-QAM level step is 39) |
| 2 | Verilator lint `-Wall` (style warnings for blocking assignments in functions and unused bits off) | clean, each block and the top with the decoder |
| 3 | `dvbt2_be_corr`: 17 recordings of the front end's words (`tb_t2_rx_core --rec`: 7 clean modes, noise at 2, 17 and 22 dB, frequency offsets, echoes, +20 and -20 ppm sample clock with and without noise), replayed at the closest spacing (2112 clocks) | RTL = model bit for bit (about 190 000 cells, 128 symbols, 4 frames, slope / gain / phase / noise sum each). Model against `dvbt2_rxword_equalize` + `dvbt2_symbol_cells`: cell difference -47 to -49 dB of the cell power without noise, -38 dB at 2 dB SNR, -40 dB or better otherwise; slope within 0.015 samples; noise figure within 0.13 dB wherever there is noise (limits in the script: -40 / -30 / -20 dB, 0.02 to 0.3 samples, 0.5 dB) |
| 4 | `dvbt2_be_map` + `dvbt2_be_cells`: frames of numbered cells, 27 runs (6 pilot patterns x 4 constellations, TI off and on, two broken frames, one with the reader held up for 12 symbols) | every cell where `dvbt2_freq_deinterleave` + `dvbt2_frame_demap` + `cellDeinterleave` put it: 1.9 million cells; block and frame end order; in the held-up run every block not flagged is right and some are flagged |
| 5 | `dvbt2_be_demap`: 216 blocks (4 constellations x 6 rates x 3 noise levels), pauses | RTL = model: 3.5 million LLRs, each place of the decoder's buffer written exactly once. Model against `qamDemapBlock` + `bitInterleaverMap` (scaled by the block's gain, rounded, clipped): 0.97 % of the LLRs differ by 1 of +-31, none by more; 3.2 % of the cells lie outside the software's table (beyond the outermost point by more than a level step) and are left out |
| 6 | The chain: `dvbt2_rx_core` + `dvbt2_rx_be` with the LDPC decoder in RTL on two unrelated clocks, signals of `t2_tx_model`; the bench decodes L1 from the P2 records, writes the configuration, does BCH, de-scrambling and de-framing | transport stream equal to the transmitter's input, every FEC block decoded, 3 frames each: 8 modes clean (QPSK to 256-QAM, rates 1/2 to 3/4, PP1 PP2 PP3 PP4 PP5 PP7, with and without frame closing symbol); +20 ppm (256-QAM), -20 ppm at 22 dB (64-QAM), +20 ppm at 10 dB (QPSK 3/4); 18 dB with offset, delay and echo; 3.3 carriers offset; echo -6 dB; time interleaving with one FEC block per TI block, clean and at 12 dB with -20 ppm; output held up now and then; decoder clock 8.6 and 20.9 times the sample clock |
| 6 | Loss against the all-software chain (`tb_t2_rx_core`: float demapper, 8-bit and float LDPC, 30 iterations), the same noisy samples, 0.25 dB steps, lowest SNR from which every point is clean | QPSK 1/2: 1.00 dB both, **loss 0.00 dB** (15 blocks per point). 64-QAM 3/4: 15.50 dB both, **0.00 dB** (48 blocks). 256-QAM 3/4: 21.00 against 20.75 dB, **0.25 dB** (63 blocks). Hardware with 22 iterations |

`sim/run_t2_ldpc.sh` still passes in full with the decoder's new port.

The back end inside the receiver wrapper has its own bench and its own lines in
`sim/run_checks.sh`: section 8.4.

The loss figures are coarse: one noise realisation per point, 15 to 63 FEC blocks, 0.25 dB
steps, and the hardware chain decodes frames 2 to 4 of the signal where the software chain
decodes 1 to 4.

**Not verified.** Anything on hardware. The AXI registers and DMA wiring in a bitstream (they
are in simulation, section 8). The clock domain crossings beyond simulation with unrelated
clock ratios (no CDC tool; the constraints are in `vivado/dvbt_cdc.xdc`, rule 5, written from
the RTL names and never read by Vivado). Timing with the real decoder attached. More than 24 data symbols per frame, more than 5 frames per run,
sample rates other than one sample per clock (`decim3`). A change of mode on the air. Rates 4/5 and 5/6
through the whole chain (they are in steps 1 and 5 and in
the decoder's own checks).

**Limits.**

- Scope of section 1: no rotated constellations (software must keep such a signal on back end
  A), time interleaving off or one FEC block per TI block.
- A frame must arrive whole and in order; a broken frame loses its remaining FEC blocks (the
  software back end loses the whole frame).
- No back pressure towards the front end: if the decoder clock is too slow for the signal the
  cell memory is overwritten (flag in the records and `st_overrun`); if `dclk` stops,
  `st_map_overflow`. If the output stream is held up for more than about 340 words while P2
  records arrive, P2 records are dropped (`st_p2_dropped`): L1 of that frame is lost, FEC blocks
  are not.
- The first FEC block after `enable` uses a fixed LLR gain per constellation.
- The noise figure counts quantisation: it reads 46 to 50 dB below the cells for a clean signal.

**Departures from the brief and from the first version of this note.**

- The slope is estimated from two half-band sums taken as 852.5 carriers apart, with
  power-of-two weights, where the software computes the weighted centroids and uses quarter
  octaves. Measured difference: see step 3.
- LLR scale from the block before (one read of the cell memory) instead of two reads of the
  same block; mean 24 instead of 12.
- The P2 FIFO is 2048 words, not 512: a P2 record must fit whole.
- The decoder was changed (the random-access port), not wrapped.
- The benches of steps 4 and 6 have small Verilog tops (`sim/tb_t2_be_cells.v`,
  `sim/tb_t2_rx_be.v`).

## 8. In the receiver: `dvbt_rx_core.v` / `dvbt_rx_axi.v`

Simulation only. `ENABLE_T2_BE = 1` (module parameter of `dvbt_rx_axi`, default 0, needs
`ENABLE_T2`) puts `dvbt2_rx_be` behind the word stream of `dvbt2_eq` inside `dvbt_rx_core.v`.
With the default 0 nothing is built, the registers below read 0, `CAP_VER` is `0x000700FF` as
before and the DMA words of a T2 run are the same, word for word (checked against the RTL
before this change, 8.4).

### 8.1 Registers (AXI-Lite, base `0x43C30000`)

`CAP_VER` bit 8 announces the back end; the version field goes up by one: `0x000801FF`.

| Offset | Name | | Bits |
|---|---|---|---|
| `0x60` | `T2_BE_CTRL` | R/W | `[0]` enable (`enable` of `dvbt2_rx_be`, and the DMA stream: 8.2). `[1]` p2_fwd (`cfg_p2_fwd`), reset 1. `[13:8]` max_iter (`cfg_max_iter`), reset 22. Reset value `0x00001602` |
| `0x64` | `T2_BE_FRAME` | R/W | `[2:0]` `cfg_ppi` (0..4 = PP1..PP5, 5 = PP7). `[3]` `cfg_fc`. `[5:4]` `cfg_mod`. `[8:6]` `cfg_cod`. `[9]` `cfg_ti`. `[27:16]` `cfg_data_symbols` |
| `0x68` | `T2_BE_CELLS` | R/W | `[20:0]` `cfg_plp_cells`. `[31:21]` `cfg_l1post_cells` |
| `0x6C` | `T2_BE_STAT` | RO | `[0]` active: the DMA carries the back end's stream. `[1]` armed: the back end is enabled. `[2]` `st_map_overflow`, `[3]` `st_overrun`: since enable was last set, kept after it is cleared. `[31:16]` `st_aborts` (frames broken) since the receiver was last reset |
| `0x70` | `T2_BE_SLOPE` | RO | `st_theta`, sign-extended to 32 bits: slope of the last symbol, 2^-24 turn per carrier (x 2048 / 2^24 = samples of timing offset) |
| `0x74` | `T2_BE_GAIN` | RO | `[15:0]` `st_gain` of the last symbol. `[31:16]` `st_p2_dropped` since the receiver was last reset |
| `0x78` | `T2_BE_RECS` | RO | `[15:0]` FEC block records, `[31:16]` frame records put on the DMA since enable was last set (they wrap; kept after it is cleared) |
| `0x7C` | `RX_SLIDE` | R/W | Not of the back end: `[9:0]` the input shift of the receiver (`rtl/rx_slide.v`, `CAP_VER` bit 10) |

The values of section 3 go into `0x64` and `0x68` as they are (`tb_t2_rx_axi_be.cpp`, function
`doEnable`, is the reference for the driver).

### 8.2 What the driver does, and what the core does for it

One sequence: T2 mode on (`CTRL[16]`, `CTRL[0]`), read symbol records from the DMA, decode L1
from the P2 records, check that the mode is one of section 1, then write `T2_BE_FRAME`,
`T2_BE_CELLS`, `T2_BE_CTRL` with bit 0 set, in that order. Nothing to wait for between the
writes. To stop: write `T2_BE_CTRL` with bit 0 clear.

- **The stream.** With enable 0 the DMA carries the symbol records of the front end, as
  without the back end. With enable 1 it carries the back end's stream: the P2 records passed
  on (when p2_fwd is 1), FEC block records, frame records (4.5); the records of the data
  symbols are not sent. The core changes from one to the other only when no record is under
  way on either side, so no record is cut and none is sent twice: the stream stays a sequence
  of whole records, told apart by their first word (`0xD2E` / `0xD2B`). The change happens
  at the first gap in both streams, in the bench within one OFDM symbol of the write
  (`T2_BE_STAT[0]` shows it; with a stream as full as 256-QAM 5/6 at guard interval 1/32,
  section 6, it can take until the P2 symbols are over: not tried). After enable the back end
  starts with the next symbol 0 it sees, so the first FEC block record comes during the next
  frame. Up to then the stream has P2 records only.
- **Which records belong to which side** cannot be told from the DMA words alone for the P2
  records (they are the same records). What software can rely on: a record of a data symbol
  (`0xD2E`, bit 16 clear) only ever comes from the front end, a `0xD2B` record only from the
  back end.
- **enable is cleared by the core** when `CTRL` is written with enable = 0, with soft_reset = 1
  or with another t2_mode, and it cannot be set while `CTRL` has enable = 0, t2_mode = 0 or
  soft_reset = 1. Each of those resets the back end with the rest of the receiver. So after
  any restart of the receiver the driver runs the same sequence again (new L1, new values),
  and it can read `T2_BE_CTRL[0]` back to see whether the back end is still on.
- **Writing `0x64`, `0x68` or max_iter while enable is 1** is allowed. The core takes the
  stream back to symbol records between two records, switches the back end off, applies the
  new values, switches it on and changes the stream over again. The FEC blocks in the back
  end at that moment are lost (one frame or two), the same as clearing and setting enable.
  The same happens when the writes of the sequence above follow each other faster than the
  sample clock can take them: the core never runs the back end on values that were applied
  while it was running. p2_fwd is the exception: it can change at any time without a restart
  (it is looked at when a P2 record starts).
- **Clearing enable** lets the record under way finish and waits for a gap in both streams
  (at most 131 071 sample clocks, 62 OFDM symbols, then a record is cut: only when `dclk` has
  stopped). The FEC blocks still inside the back end are dropped.
  A P2 record that was waiting behind a block record at that moment is not sent on either
  side (not seen in the bench; the P2 records wait at most 419 words).
- **Counters.** `T2_BE_RECS` and the two flags of `T2_BE_STAT` start at 0 with every start of
  the back end (also a restart by a write of `0x64` / `0x68`) and stay readable after enable
  is cleared. Frames broken and P2 records dropped are cleared only with the receiver
  (`CTRL`). A restart of a running back end counts one broken frame.
- All status registers are read through the wrapper's snapshot: a value is up to about 4
  sample clocks old.

How it is done: the registers cross to the sample clock in the wrapper's control handshake
(one 62-bit shadow word, all values together). A sequencer in `dvbt_rx_core.v` holds the
configuration the back end runs with (`be_cfg`): when the request differs from it, or enable
is cleared, it waits for a gap between records, takes the stream and the back end's enable
away, waits 33 sample clocks (the back end needs 8 clocks of the slower clock to empty),
copies the request, waits 8 clocks and enables. The reset of the `dclk` side is the reset of
the T2 blocks, registered on the sample clock and taken through two flip-flops on `dclk`.
`st_overrun` comes back through two flip-flops.

### 8.3 The decoder clock: what the block design must provide

A new input `dclk` on `dvbt_rx_axi`: 100 MHz (88 MHz or more for 256-QAM in 6 MHz, section 6;
the back end met 10 ns out of context, the decoder alone 8.5 ns). The core treats it as
asynchronous to `iq_clk` and never relates it to `s_axi_aclk`, so the 100 MHz `sys_cpu_clk`
(FCLK_CLK0) that already feeds `s_axi_aclk` can be connected: no MMCM, no PS change. The
existing HW FEC makes its 50 MHz itself, with an MMCM inside `dvbt_rx_axi.v` from `s_axi_aclk`
(in simulation the bench drives `fec_clk_sim` instead); 50 MHz is too slow for the LDPC
decoder, and an MMCM for 100 MHz from a 100 MHz clock would add nothing. `dclk` must run
whenever the back end is enabled and must be faster than a quarter of the sample clock for
the resets to work; it has no reset input of its own. With `ENABLE_T2_BE = 0` the pin is not
used.

`vivado/integrate_dvbt_rx.tcl` connects `dclk` to `sys_cpu_clk` and, with
`DVBT_RX_ENABLE_T2_BE=1` in the environment, adds the sources (the `.mem` files as memory
initialization files) and sets the parameter. `vivado/dvbt_cdc.xdc`, rule 5, has the
constraints of the two FIFO crossings, of enable / reset / overrun and the false path of the
configuration into `dclk`. **Both are untested: Vivado has not read either.** The sample-rate
multicycle of `vivado/dvbt_timing.xdc` covers every flip-flop under `u_dvbt_rx_core`, the ones
on `dclk` included, but only for paths that start on the sample clock: it does not relax the
decoder's own paths, and rule 5 takes precedence on the crossings. Whether the whole design
fits and meets timing next to the rest of the receiver is not known (section 5: 13.5 block RAM
tiles here plus 27.5 for the decoder).

### 8.4 Verification

`sim/tb_t2_rx_axi_be.cpp`, section 12 of `sim/run_checks.sh`: the wrapper with four clocks
that are not locked (sample clock, AXI 2.2 times it, `dclk` 14.6 times it unless noted, HW FEC
clock), the FFT as a model. The bench is the driver and the software behind the DMA: registers
over AXI-Lite, L1 from the P2 records, the writes of 8.2 while the samples run, the stream
taken apart by the record headers, BCH / de-scrambling / de-framing on the FEC block records,
the transport stream compared with the transmitter's input; symbol records it does not hand
to the hardware go through the software chain (`dvbt2_rx_frame`).

| What | Result |
|---|---|
| Lint `-Wall`: the wrapper with the back end (HW FEC 1 and 0, `FFT_IN_BITREV` 1; the back end's own files with the style warnings off that `run_t2_be.sh` has off), without it, and with `ENABLE_T2_BE = 1` but no T2 front end | clean |
| Registers: reset values, read-back with all ones, enable refused with the receiver off / in DVB-T / in soft reset and cleared by each of them | as 8.1, 8.2 |
| QPSK 1/2; 16-QAM 2/3 GI 1/4 PP1 with frame closing symbol; 256-QAM 3/4: clean, 3 frames each | every FEC block decoded, transport stream equal; `T2_BE_RECS` equal to the records seen, no overflow, no overrun, no P2 record dropped; `T2_BE_STAT` active within 50 sample clocks of the write (the bench looks every 50; the write falls right after a P2 record) |
| 64-QAM 3/4 at 18 dB SNR; 256-QAM 3/4 with +20 ppm sample clock error, and with -20 ppm at 24 dB; QPSK 1/2 with +20 ppm at 3 dB and 0.37 carriers of offset | the same |
| `dclk` at 8.6 times the sample clock with p2_fwd = 0 (64-QAM); at 20.9 times with 30 iterations allowed (QPSK) | the same; no P2 record in the stream with p2_fwd = 0 |
| One run, 16-QAM: symbol records (a frame decoded in software), back end enabled (2 frames), `T2_BE_CTRL` written with another iteration limit and enable still 1 (restart by the core, 1 more frame), enable cleared, symbol records (a frame decoded in software), then DVB-T by a `CTRL` write only; the writes fall inside a record | no word outside a record, no record cut, every part of the transport stream equal to the transmitter's and in order; the stream changed over 1700 sample clocks after the enable write and 1450 after the write that cleared it (the records under way were finished first); one frame lost at each change and at the restart; DVB-T locks with no bad packet, and its DMA words are those of the same signal through the core without the back end (section 9 of the script) |
| The same without the restart, 256-QAM at 26 dB (changes 1300 and 650 clocks after the writes); and 16-QAM with the writes right after a record | the same; in the last one the frame decoded in software before, the two in hardware and the frames in software after are consecutive: no frame lost |
| Core with the back end, never enabled; core built with `ENABLE_T2_BE = 0` | 4 frames decoded in software; `CAP_VER` `0x000700FF` and `0x60`..`0x78` read 0 without it; the DMA words of the two runs are equal |
| Outside the script, once: the DMA words of four T2 runs (QPSK clean, 16-QAM GI 1/4, 64-QAM at 18 dB, 256-QAM +20 ppm) from the RTL before this change, from `ENABLE_T2_BE = 0` and from `ENABLE_T2_BE = 1` never enabled | equal, word for word (count and hash) |

Not verified here: anything in Vivado or on a board (8.3); the driver (`app/`); a change of
the signal's mode while the back end runs; `dclk` slower than 8.6 times the sample clock;
p2_fwd changed while running; a stopped `dclk`; the 2 MHz path (`CTRL[4]`) with the back end.
