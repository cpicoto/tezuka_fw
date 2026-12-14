# DVB-T2 symbol mode of the transmit core

Third input format of `rtl/dvbt_tx_core.v`, next to the packed DVB-T words and the hardware FEC.
Software builds every OFDM symbol of a T2 frame (`app/dvbt/src/dvbt2_frame.h`) and sends its
carriers; the FPGA does the IFFT, the guard interval, the edge window, the gain and the x3
interpolator. The DVB-T carrier builder, the TPS generator and the hardware FEC are not used.
2K only (1705 carriers), one transmitter.

The word format lives in `app/dvbt/src/dvbt2_symword.h`, with the functions that pack a symbol
and the P1. The bench is `sim/tb_t2_tx_core.cpp` (section 7 of `sim/run_checks.sh`).

Status: simulation only. No bitstream was built with it and it has not run on a board.

## Registers (`dvbt_tx_axi.v`, 0x43C40000)

| Register | Bit | Meaning |
|---|---|---|
| `CAP_VER` 0x24 | 6 | the core has symbol mode (`CAP_VER` is `0x0006007F`, `0x0005006F` without the HW FEC) |
| `CTRL` 0x00 | 14 | `sym_mode`: 1 = symbol mode. Overrides bit 13 (`hw_fec_en`). Reads back |
| `CTRL` | 2:1 | `gi_sel`: guard interval of every symbol record, as in DVB-T (1/32, 1/16, 1/8, 1/4) |
| `CTRL` | 4, 9:8, 12 | x3 interpolator, edge window, TX1/TX2: as in DVB-T |
| `CTRL` | 7:5, 11:10 | `fec_code`, `mod_sel`: not used in symbol mode |
| `STATUS` 0x08 | 8:2 | low 7 bits of the index of the symbol record being taken |
| `STATUS` | 10:9 | P1 records taken, modulo 4 |
| `SYM_COUNT` 0x0C | | records sent, P1 records included |
| `UNDERRUNS` 0x10 | | times the output ran out of symbols (see below) |
| `ERR_COUNT` 0x20 | 15:0 | words dropped while looking for a record header |
| `ERR_COUNT` | 31:16 | headers whose index was not the expected one |

Set `sym_mode` in the same write that sets `enable`, or while `enable` is 0 or `soft_reset` is 1.
Changing it on a running core is not supported. `TX_GAIN`, `FFT_CFG` and `CLIP_COUNT` are
unchanged.

## Records

The DMA stream is a sequence of records. A word is 32 bits, little endian: `[15:0]` I, `[31:16]`
Q, both signed, the layout of an IQ sample.

**Symbol record, 1706 words**

| Word | Content |
|---|---|
| 0 | header: `[31:16]` = `0xD25A`, `[15:12]` = 0, `[11:0]` = index of the symbol in its T2 frame, 0 = first P2 |
| 1 + k | carrier k = 0..1704, at frequency (k - 852) / T_U, ascending. Value 1.0 = 12000 |

The 1705 values go to the IFFT as they are: data cells, L1 cells and pilots are all the
software's. 12000 is the RMS of the DVB-T constellations in this core, so `FFT_CFG` and `TX_GAIN`
behave as in DVB-T. The largest T2 value is a pilot at 7/3 = 28000; a 256-QAM corner is 13805.

**P1 record, 2049 words**

| Word | Content |
|---|---|
| 0 | header: `[31:16]` = `0xD2C3`, `[15:12]` = 0, `[11:0]` = number of symbol records since the previous P1 record (the P2 + data symbols of a frame) |
| 1 + n | bin n = 0..2047 of the 2048-point spectrum of the P1 samples, at half scale: `X[n] = (12000 / (2 * 2048 * s)) * sum_k p1[k] exp(-j 2 pi n k / 2048)`, with `s = 5 / sqrt(27 * 1705)` |

The core sends a P1 record through the IFFT like a symbol, but with all 2048 bins (no guard
band), without guard interval, and doubles the result. `dvbt2_symword_pack_p1()` takes the 2048
time-domain samples of `dvbt2_frame_t.p1` and does the transform, so the caller still hands over
samples. The P1 of a configuration is fixed: pack it once.

Why not raw samples past the IFFT, as first planned (`doc/dvbt2/dvbt2_port_plan.md` section 4):

- A raw P1 has to wait somewhere while the symbols before it are still in the IFFT, and the
  only memories are the two-symbol carrier store and the four-symbol output ring, each with one
  write and one read port. At the 1x rate with GI 1/32 the IFFT output keeps the ring's write
  port busy 2048 clocks in every 2112, and the IFFT input keeps the carrier store's read port
  as busy. Worked out on paper (not simulated): the best arrangement found, a second read
  port on the carrier store, leaves the second P2 symbol about 350 clocks of margin if the
  Xilinx IFFT needs 130 clocks between its last input and first output, and none above about
  330; without the second port it only works below about 130. That latency is not known here.
- Through the IFFT, a P1 is one more symbol in the pipeline. The timing is that of DVB-T at
  the 1x rate, which runs on the boards, and no memory, port or copy logic is added.
- The P1 and the symbols keep the same level whatever `FFT_CFG` is.

The cost: the P1 is exact to about 1 LSB instead of bit-exact (see the figures below), and the
half scale. The largest bin of a unit-power P1 is 42223 at full scale, which does not fit in 16
bits; at half scale it is 21111. A P1 record can carry any 2048 samples without guard interval
whose spectrum fits; the output samples must stay inside +/-32766.

## Levels

A signal of unit mean power, which is what `dvbt2_frame.h` and gr-dtv produce (data cells of
unit power, pilots boosted, P1 of unit power), leaves the core at

    12000 * sqrt(27 * 1705) / (5 * 256) = 2011.5 LSB RMS

with `FFT_CFG` = 0x0AB4 (IFFT sum / 256) and `TX_GAIN` = 4096, for the symbols and for the P1
(`DVBT2_SYMWORD_OUT_RMS`). DVB-T gives 2022 LSB. After the x3 interpolator the level is the same.

## Order of the stream

    P1 record (index field N), symbol records 0 .. N-1, P1 record (N), symbol records 0 .. N-1, ...

N is `dvbt2_frame_t.symbols` (8 P2 + L_data). The core does not know the frame structure. It
checks only the index: every header must carry the count of symbol records since the last P1
record. A symbol record that is missing or repeated, or a P1 that comes early or late, adds one
to the sequence error counter; the core then follows the header it got. The first header after
a reset is not checked.

A word that is not a header where a header is expected is dropped and counted in the header
error counter, until a header is found. A header is a word with the magic in `[31:16]` and zero
in `[15:12]`.

## Guard interval and window

`gi_sel` applies to every symbol record. A P1 record has no guard interval.

Edge window (`win_sel`), decision:

- Symbol records: yes, as in DVB-T. The first 8 or 16 samples of the guard interval cross-fade
  from the cyclic continuation of the record before. T2 symbols need it for the same reason
  DVB-T symbols do (the shoulders of the spectrum), and it only uses part of the guard interval.
- The symbol after a P1 (the first P2) is cross-faded too. The continuation of a P1 past its end
  is its own first samples: part B is the end of the frequency-shifted part A, whose period is
  1024 samples, and part C is its start.
- The start of a P1 is not windowed. A P1 has no guard interval, so the window would change
  samples of part C that the receiver correlates on. One step per frame is left between the
  last data symbol and the P1.

## Underrun and start

The read-out starts when two records are ready in the output ring, or when one is ready and
nothing else is on its way. (A stream starts with a P1, 2048 samples with no guard interval, and
at the 1x rate the symbol after it leaves the IFFT exactly 2048 clocks later.) After that it
runs as in DVB-T: when the next record is not there at the end of a symbol, the core sends
zeros, sets `STATUS[1]`, adds one to `UNDERRUNS`, and starts again under the rule above. No
record is dropped; the signal is late by the length of the silence. The end of a stream counts
as one underrun, as in DVB-T.

## DMA rate and buffering

Words per second = sample rate * (2049 + 1706 N) / (2048 + (2048 + G) N), about
sample rate * 1706 / (2048 + G) for a long frame. At 6 MHz (sample rate 48/7 MHz, 1x):

| Guard interval | Symbols/s | Words/s | MB/s |
|---|---|---|---|
| 1/32 | 3246.8 | 5.54 M | 22.2 |
| 1/16 | 3151.3 | 5.38 M | 21.5 |
| 1/8 | 2976.2 | 5.08 M | 20.3 |
| 1/4 | 2678.6 | 4.57 M | 18.3 |

At 2 MHz (x3 interpolator) a third of that: 7.4 MB/s at GI 1/32. For comparison, raw IQ at
6 MHz is 27.4 MB/s and DVB-T 64-QAM is 3.9 MB/s.

The core takes at most one word per clock and needs 1706 words per symbol of 2112 clocks at
6 MHz GI 1/32: the DMA has to deliver 81 % of the time. The input FIFO holds 1024 words, 0.6
symbol (it held 3 to 10 DVB-T symbols); with the carrier store and the output ring the core
buffers 6 to 7 symbols, about 2 ms at 6 MHz. The DMA rate on a board is not measured yet
(phase 0 of the port plan lists it).

## What the bench shows

`sim/tb_t2_tx_core.cpp` builds T2 frames with `dvbt2_frame.h` (random constellation points as
PLP cells, or the cells of a gr-dtv dump), packs them with `dvbt2_symword.h`, drives the core
with a model of the IFFT (exact, rounded to 16 bits) and compares every output sample with the
expected signal after removing one complex gain and the delay. With the x3 interpolator the
expected signal is filtered with the taps of `interp3_fir.v` first.

| Case | EVM, all | P1 | Symbols |
|---|---|---|---|
| 1x, every guard interval, 3 frames | -73.4 dB | -67.8 dB | -73.8 dB |
| x3, every guard interval, 3 frames | -70.8 dB | -67.1 dB | -71.0 dB |
| 1x against gr-dtv's samples (16-QAM 2/3, GI 1/32, PP4) | -73.4 dB | -67.8 dB | -73.8 dB |

These are rounding floors: 16-bit IFFT output at 2011 LSB RMS gives -73.8 dB, and the P1 is
rounded at half scale and doubled. The Xilinx IFFT has its own internal rounding, which the
model does not have; the P1 gets twice that error in LSB. The measured gain is 2011.5 LSB per
unit on the P1 and on the symbols.

Also covered: both windows, gaps in the DAC requests with back-pressure on the IFFT input, an
IFFT latency of 2000 clocks at 1x GI 1/32 (the bench has underruns at 2300: as in DVB-T, a
symbol has three symbol periods, 6336 clocks, from the start of its IFFT to its read-out), a DMA stop
in the middle of a frame (one gap of silence, nothing lost), stray words and a missing record
(counters), and the same through `dvbt_tx_axi.v` with the mode set by `CTRL[14]`.

## Logic added (estimate, no synthesis was run)

Counted from the RTL: 23 flip-flops (20 in the core: FIFO head flag, record state, 5 more index
bits, P1 flags per carrier-store bank and per ring bank and along the read-out; 3 for the
`CTRL` bit and its clock crossing) and roughly 130 to 200 LUT: two 20-bit header compares, a
12-bit index compare and counter, one more source on the carrier-store address (11 bits) and
data (32 bits), the per-bank guard length on the read-out, and the doubling of the P1 (one more
input on 32 existing gates). No DSP, no block RAM, no distributed RAM. All of it is in the
sample-clock domain inside the core, where `vivado/dvbt_timing.xdc` allows four clock periods.
The real figures need a bitstream build on each of the three boards.
