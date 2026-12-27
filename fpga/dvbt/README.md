# DVB-T FPGA cores

Verilog sources, Vivado integration scripts and Verilator benches for the DVB-T receiver and
transmitter cores in `board/tezuka/plutoskyr2/bitstream/dvbt.xsa`. The daemons that drive them
are in `app/dvbt/src`.

Copied from `feat/dvbt-board-variants` (commit `7305948`), where the same cores also serve the
LibreSDR and the Pluto+. A fix made there or here has to be carried to the other copy by hand.
Since the copy, this tree adds the RX MER telemetry (see below).

## Layout

| Path | Contents |
|---|---|
| `rtl/` | RX core (`dvbt_rx_axi.v` at `0x43C30000`), TX core (`dvbt_tx_axi.v` at `0x43C40000`) and their blocks |
| `vivado/` | Tcl that adds the cores to the maia-sdr / Tezuka block design, CDC and timing constraints |
| `scripts/build_bitstream.sh` | Builds the bitstream with Vivado 2023.2 on a maia-sdr checkout |
| `scripts/fpga_util_json.py`, `fpga_util_hier.tcl` | Utilisation report to `/boot/dvbt/fpga_util.json` (the daemon's `/api/perf`) |
| `sim/` | Verilator benches; `run_checks.sh` runs the self-contained ones |
| `docs/` | `vivado_integration.md` (block-design changes, timing, TX register map in its section 4), `t2_symbol_mode.md` (DVB-T2 symbol mode of the TX core), `t2_rx_front_end.md` (DVB-T2 mode of the RX core and its registers), `t2_ldpc_decoder.md` and `t2_rx_back_end.md` (DVB-T2 hardware LDPC decoder and receive back end, registers `0x60`..`0x78`), `tezuka_hdl_map.md` |

## Checks (no Vivado needed)

Linux or WSL with Verilator 5 and python3 with numpy:

```bash
fpga/dvbt/sim/run_checks.sh
```

It lints both cores with and without the HW FEC, runs the TX FEC and RS(204,188) benches, and
sends the TX core's own 6 MHz output with 20 dB of white noise through the receiver, checking lock,
0 bad packets and the MER reading (core and AXI level). The TX benches take the golden FEC model
from `app/dvbt/src/dvbt_tx_fec.h`.

## Building the PlutoSky R2 bitstream

On the Windows workstation, follow `doc/plutoskyr2_dvbt_build.md`: it has the build-folder setup,
the PowerShell + MSYS2 launch that Vivado needs there, and the traps that broke earlier attempts.

Needs Vivado 2023.2, `bootgen`, and python3 with `amaranth>=0.5,<0.6`, numpy and scipy (maia-hdl
generates its IP cores with Amaranth). The script clones F5OEO/maia-sdr if `MAIA_DIR` does not exist.
The current `dvbt.xsa` was built on maia-sdr `ba62a78`:

```bash
BOARD=plutoskyr2 MAIA_DIR=/path/to/maia-sdr MAIA_REF=ba62a78 fpga/dvbt/scripts/build_bitstream.sh
cp /path/to/maia-sdr/maia-hdl/projects/tezuka/plutoskyr2.sdk/system_top.xsa \
   board/tezuka/plutoskyr2/bitstream/dvbt.xsa
```

The script also writes `fpga/dvbt/build/bitstream-plutoskyr2/system_top.bin` (for loading by hand
as `/boot/system_top.bin`) and `timing_impl.log`; check that timing is met before using it. The
current files (with DVB-T2 and the narrow channels, 24 Dec 2026):

| Board | LUT | Block RAM tiles | DSP | WNS | WHS |
|---|---|---|---|---|---|
| PlutoSky R2 | 43336 (81.5 %) | 102 (72.9 %) | 188 (85.5 %) | +0.100 ns | +0.049 ns |
| LibreSDR | 46541 (87.5 %) | 102 (72.9 %) | 200 (90.9 %) | +0.250 ns | +0.051 ns |
| Pluto+ (transmit only) | 15280 (86.8 %), all 4400 slices | 53 (88.3 %) | 67 (83.8 %) | +0.312 ns | +0.049 ns |

## TX register map and the DVB-T2 symbol mode

The TX core's registers (`dvbt_tx_axi.v`, `0x43C40000`) are listed in
`docs/vivado_integration.md`, section 4; the header of `rtl/dvbt_tx_axi.v` is the reference.

The TX core has three input formats, chosen in `CTRL`: packed DVB-T symbol words (the default),
188-byte TS packets with the FEC in the FPGA (`CTRL[13]`, `CAP_VER` bit 4), and the DVB-T2 symbol
mode (`CTRL[14]`, announced by `CAP_VER` bit 6): software builds every OFDM symbol of a T2 frame
and the P1, the FPGA does the IFFT, guard interval, window, gain and interpolation.
`docs/t2_symbol_mode.md` has the record format, the levels and the bench results. With the symbol
mode the TX `CAP_VER` is `0x0006007F` (`0x0005006F` without the HW TX FEC); before it,
`0x0006003F` / `0x0005002F`. The module parameter `ENABLE_T2 = 0` builds without it.

`CAP_VER` bit 7 (`0x000600FF`) announces the narrow channels of 32 to 333 kHz: `rtl/cic_interp.v` behind
the 3x FIR, set by `CTRL[27:17]`; in the receiver it is bit 9 and `rtl/cic_decim.v`. `sim/run_narrow.sh`
tests both. The Pluto+ is built with `ENABLE_T2 = 0` and `CIC_DSP = 1` (the integrators in DSP blocks,
not in LUTs), since its FPGA is full: `CAP_VER` `0x000500AF`.

## RX DVB-T2 front end

From `CAP_VER` bit 7 (RX `CAP_VER` `0x000700FF`) the receiver has a DVB-T2 mode, `CTRL[16]`: the
decimator, `gi_sync` and the FFT are shared with DVB-T, `dvbt2_p1_detect.v` and `dvbt2_eq.v` are
added, and the DMA carries one record of equalized carriers per OFDM symbol
(`app/dvbt/src/dvbt2_rxword.h`) for the software back end (`app/dvbt/src/dvbt2_demod.h`). New
registers: `T2_CFG` `0x4C` (`[7:0]` whole carriers of frequency offset, signed; `[17:8]` P1
threshold, reset 256), `T2_STAT` `0x50` (`[0]` frame_sync, `[31:16]` P1 count), `T2_P1_PEAK`
`0x54`, `T2_REC_COUNT` `0x58`, `T2_DROP` `0x5C` (`[15:0]`). `STATUS[0]`, `CFO_INC`, `CORR_PEAK`,
`SYM_COUNT` and `DMA_WORDS` work in both modes. With `CTRL[16]` = 0 the receiver is the DVB-T one,
unchanged; a change of the bit resets the receiver and the FFT by itself. The module parameter
`ENABLE_T2 = 0` (`DVBT_RX_ENABLE_T2=0` for `vivado/integrate_dvbt_rx.tcl`) builds without it:
`CAP_VER` `0x0006007F`, `CTRL[16]` reads 0. `docs/t2_rx_front_end.md` has the split between FPGA
and software, the registers, the bench results and the limits. Simulation only so far: no
bitstream has been built with it.

## RX DVB-T2 hardware back end

Built only with the module parameter `ENABLE_T2_BE = 1` (default 0; `DVBT_RX_ENABLE_T2_BE=1` for
`vivado/integrate_dvbt_rx.tcl`), announced by `CAP_VER` bit 8 (RX `CAP_VER` `0x000801FF`):
`dvbt2_rx_be.v` behind the T2 front end does the per-symbol correction, the de-interleavers, the
demapper and the LDPC decoding (`dvbt2_ldpc_dec.v`, on the new clock input `dclk`, 100 MHz), and
the DMA carries the P2 records, one record per decoded FEC block and one per frame instead of the
symbol records. Software decodes L1 from the P2 records, writes `T2_BE_FRAME` `0x64` and
`T2_BE_CELLS` `0x68`, then sets `T2_BE_CTRL` `0x60` bit 0; status in `T2_BE_STAT` `0x6C`,
`T2_BE_SLOPE` `0x70`, `T2_BE_GAIN` `0x74`, `T2_BE_RECS` `0x78`. With `T2_BE_CTRL[0]` = 0, or built
without it, the receiver is the one above, with the same DMA words. `docs/t2_rx_back_end.md` has
the design, the record formats, the registers and the driver's sequence (its section 8) and the
bench results. Simulation only: no bitstream has been built with it, and the block design and
constraint changes for it (`dclk`, `vivado/dvbt_cdc.xdc` rule 5) have never been run by Vivado.

## RX MER telemetry

`pilot_eq.v` sums, over 64 OFDM symbols, the received power of the equalized QPSK carriers, their
projection on the ideal points and the ideal-point power; `dvbt_rx_axi.v` exposes the sums at
`0x30`..`0x38`, a reading counter at `0x3C`, and sets `CAP_VER` bit 3 (RX `CAP_VER` `0x0006000F`).
`dvbt_rx_daemon` reports `MER = ZH^2 / (2 ZZ HH - ZH^2)` as `mer_db` in `/api/status`, in both FEC
modes; it is `-1` with an older bitstream. In simulation it agrees with an offline MER analysis
(lin1 estimator) within 0.3 dB from 8 to 28 dB SNR, and reads 12.0 dB on a B210 recording of a
PlutoSky R2 where the analysis gives 12.0 dB.

The reading has a ceiling. On the TX core's own noise-free output the receiver reads 37.0 dB with
the default 5-tap pilot smoothing and 41.7 dB with smoothing off (the offline analysis gives 72.9 dB):
the limit comes from the smoothed channel estimate and the equalizer's fixed-point precision. A
reading of about 35 dB or more therefore means "at least that", not an exact value. On a PlutoSky R2
looped from its own TX2 to RX2 (906 MHz, -30 dB, 2 MHz QPSK 2/3; 4 Dec 2026) it read 36.1 to 38.5 dB,
mean 37.4 dB, over 30 s, i.e. at the ceiling.

## RX channel estimate averaged over symbols

The DVB-T equalizer estimates the channel from the scattered pilots of one symbol, so the noise of
those pilots adds to that of the data. With `CTRL[29:28]` (`CAP_VER` bit 10) `pilot_eq.v` keeps the
channel at every 3rd carrier and averages the new pilots in with weight 1/2, 1/4 or 1/8 (values 1, 2,
3; 0 = off, the single-symbol estimator bit for bit). It first measures, for every symbol, the phase
and the tilt over the band between the new pilots and the kept estimate, and turns the kept estimate
by them. That step is needed: `gi_sync` moves its window by one sample from time to time and the
sample clocks of the two ends differ, and averaging without it was worse than not averaging.

In simulation, on six stretches of a weak signal recorded off the air at 6 MHz (QPSK 1/2, MER 6.3 to
8.5 dB), weight 1/2 raised the MER by 0.5 to 0.7 dB, 1/4 by 0.7 to 0.8 dB and 1/8 by hardly more. With
noise added until packets were lost, weight 1/2 lost 2 packets where the single-symbol estimator lost
45, 13 where it lost 98, and 105 where it lost 286. The price is speed: with an added echo of 0.7
times the signal, weight 1/2 was better than the single-symbol estimator up to 40 turns of the echo per
second and worse at 80, 1/4 better up to 10, 1/8 up to 5.

`dvbt_rx_daemon` uses 1/2 when the bitstream has it, except in the narrow channels (long symbols).
`/api/status` has `pilot_avg` and `pilot_avg_select`; the tune request takes `pilot_avg` (0 to 3).

## RX TPS: the transmitter's parameters

Every DVB-T signal announces its own parameters on 17 TPS carriers (ETSI EN 300 744 4.6): a 68-bit
frame per 68 symbols with constellation, code rates, guard interval, mode and a BCH(67,53) parity.
`pilot_eq.v` decodes them: after equalization the sign of `Re(Z)` on each TPS carrier is its DBPSK
value, the bit is the majority over the 17 carriers of that sign XOR its sign one symbol earlier
(no multipliers), and a symbol whose vote is 5..12 of 17 counts as weak. It finds the sync word
(`0x35EE` / `0xCA11`) itself and latches each complete frame s0..s67. `dvbt_rx_axi.v` exposes it
at `0x40` / `0x44` / `0x48` (frame bits, weak count, frame counter) and sets `CAP_VER` bit 4 (RX
`CAP_VER` `0x0006001F`; the address decode is 7 bits wide from this version on).

`app/dvbt/src/dvbt_tps.h` checks a frame (sync word, length indicator, BCH parity) and unpacks it;
the bench and `dvbt_rx_daemon` share it. Once two frames in a row agree, the daemon:
- reports them in `/api/status` (`tps`), with an `rx_note` when the mode is one this receiver does
  not decode (it decodes QPSK, 16-QAM and 64-QAM, 2K, non-hierarchical, all code rates; before
  `CAP_VER` bit 6 QPSK only, before bit 5 only 1/2 and 2/3);
- takes the announced guard interval, and for a decodable mode the announced constellation and code rate (the
  code-rate search is off while TPS gives the rate, and comes back 2 s after the signal is lost);
- keeps the re-lock watchdog from re-acquiring a signal that is locked but not decodable.

In simulation (`run_checks.sh`) the TX core's own signal reads back as sent: QPSK 2/3 GI 1/32 and
QPSK 7/8 GI 1/32 at 20 dB SNR, QPSK 1/2 GI 1/16, and QPSK 2/3 at 8 dB, all with 0 weak symbols at
20 dB. A guard interval is only read once the receiver has locked with the right one, so the
daemon also searches it blind (below).

## RX code rates 1/2 .. 7/8

Up to `CAP_VER` bit 4 the HW FEC ran on the sample clock: 2112 clocks per 2K symbol at 6, 7 or
8 MHz, one Viterbi step per clock, enough for rate 2/3 (2016 steps per symbol) but not 3/4 (2268),
5/6 (2520) or 7/8 (2646). (At 2 MHz the 3x decimator leaves 6336 clocks per symbol.)

From `CAP_VER` bit 5 (RX `CAP_VER` `0x0006003F`) the decoder (depuncturer, Viterbi, Forney,
RS) runs on its own 50 MHz clock, made by an MMCM in `dvbt_rx_axi.v` from the 100 MHz AXI clock
(no Zynq PS or boot-loader change). Soft pairs go in and the transport stream comes out through
dual-clock FIFOs (`dvbt_async_fifo.v`), status and control cross through `dvbt_cdc_bus.v`, and
`vivado/dvbt_cdc.xdc` bounds those crossings. `dvbt_rx_depunc.v` depunctures all five rates
(ETSI EN 300 744 Table 3, a punctured bit becomes a Viterbi erasure on X or Y), and the search
in `dvbt_rx_fec.v` tries each puncture phase that can occur and, in auto mode, every code rate.

Registers: `CTRL[13:11]` = code rate 1..4 (2/3 .. 7/8; 0 = use `CTRL[7]` as before),
`STATUS[22:20]` = code rate in use, `[25:23]` = puncture phase, `[26]` = a FEC FIFO overran
(decoder slower than the signal; never expected with the 50 MHz clock).

`dvbt_rx_daemon` sets the rate from TPS (`CTRL[13:11]`), reports the rate in use as `fec_rate`,
and searches the guard interval: in HW FEC mode, without equalizer lock for 1.5 s (4.5 s at 2 MHz)
it tries another one. Every GI change restarts the core (enable low for 2 ms, which also resets
the xfft): changing the GI on a running core can stall or misalign the GI sync / xfft pipeline.

The daemon also remembers the last good lock in `/boot/dvbt/rx_last.json` (frequency, bandwidth,
GI, code rate; written once the TS has been locked 2 s, and only when it changed). Tuning to that
channel starts from its GI and code rate, and after a loss of signal the search stays on the saved
GI for 10 s, then goes back to it every other step, with the FEC search starting at the saved rate.
When the equalizer regains lock the daemon also resets the HW FEC (`CTRL[6]` low for 2 ms): after a
long time on noise the FEC can hold a false byte sync until the 3 s re-lock watchdog fires. On a
PlutoSky R2 watching a 1255 MHz repeater that keys on and off, the TS re-locks within 0.1 to 0.6 s
after the repeater comes back.

In simulation (`run_checks.sh`, FEC clock at 2x the sample clock) the TX core's own signal at
20 dB SNR decodes with 0 bad packets at 6 MHz in QPSK 3/4, 5/6 and 7/8 (rate from TPS), at
2 MHz in 7/8, and at 6 MHz GI 1/8 in 7/8 found by the auto search from 1/2; QPSK 2/3 at 8 dB
also decodes with 0 bad packets. 8K is not decoded.

## RX 16-QAM and 64-QAM

From `CAP_VER` bit 6 (RX `CAP_VER` `0x0006007F`) the receiver also decodes 16-QAM and 64-QAM,
2K, non-hierarchical, every code rate, with the HW FEC (the soft-bit DMA mode stays QPSK only).
The plan, the GNU Radio gr-dtv reference chain used to check it and the results are in
`docs/qam_rx_port_plan.md`.

- `dvbt_qam_demap.v` (inside `pilot_eq.v`): per-axis max-log LLRs from the matched-filter output
  `Z = Y conj(H)` and `|H|^2` (the MER block's product, no extra DSP); the threshold
  `T = 2u = 2 (3/4) |H|^2 / sqrt(10 or 42)` is formed by shifts and adds. Every carrier keeps its
  `|H|^2` (CSI) weight. The per-symbol AGC is followed by a gain of 2 (16-QAM) or 4 (64-QAM) so
  that the constellation step lands where the FEC quantizer was set for QPSK.
- `sym_deinterleaver.v`: six 4K x 8 ping-pong banks, one per bit `y0..y5`. Symbol and bit
  deinterleaving are both applied on the write side (a ROM gives each carrier's slot as
  `{w / 126, w % 126}`, `dvbt_2k_slot_init.vh`), so the read side walks one address per clock and
  gets the coded bits in transmitted order (demux `b0 b2 b4 b1 b3 b5` / `b0 b2 b1 b3` / `b0 b1`).
  QPSK goes through the same path, bit for bit as before.
- `dvbt_rx_fec.v`: one 24-bit word (up to three 4-bit soft pairs) per carrier position through the
  dual-clock FIFO, and a serializer that hands the depuncturer one pair per clock.
- `dvbt_rx_viterbi.v`: 4-bit soft input (`SW`) and 128-step traceback blocks (`TBL` = 7), so each
  bit is decided 128 to 255 steps back; at code rate 7/8 this is worth 1 dB (16-QAM) and 1.5 dB
  (64-QAM) over the first version's 3-bit input and 64-step blocks (`docs/qam_rx_port_plan.md`
  section 13).

Register: `CTRL[15:14]` = constellation (0 QPSK, 1 16-QAM, 2 64-QAM), taking effect at the next
OFDM symbol (the HW FEC restarts its search). `dvbt_rx_daemon` sets it from TPS together with the
code rate, saves it in `rx_last.json` (`constellation`, `modulation`), and reports it as
`decoder.modulation`; `capabilities.modulations` lists the three. The MER block slices each axis
to the constellation's levels (d = 1, 3, 5, 7, thresholds from the demapper's T) and weights its
sums with them (`ZH = sum((|zr| dr + |zi| di) hs)`, `HH = sum(hs^2 (dr^2 + di^2) / 2)`), so
`MER = ZH^2 / (2 ZZ HH - ZH^2)` holds in every mode: 19.1 dB for 16-QAM at 20 dB SNR, 24.0 dB for
64-QAM at 25 dB (QPSK unchanged, 19.1 dB at 20 dB).

Throughput: a 64-QAM 7/8 symbol needs 7938 Viterbi steps; the 50 MHz FEC clock gives 15400 per
6 MHz symbol and 11550 per 8 MHz symbol. Resources: four more block RAMs than the QPSK receiver,
no more DSP.

`run_checks.sh` checks, with the TX core's own signal and white noise (FEC clock at 5x the sample
clock): 16-QAM 1/2 and 3/4 at 20 dB, 2/3 at GI 1/8 found by the auto search, 7/8 at 2 MHz and
23 dB, 64-QAM 2/3 at 25 dB and 7/8 at 28 dB, each TPS-reported and with 0 bad packets; and the
demapper and deinterleaver bit-exact against the Python reference on golden vectors
(`sim/tb_qam_vectors.cpp`). `sim/grdtv/run_phase0.sh` checks the reference against gr-dtv.

## RX `GET /api/status`: receiver summary for the app

Besides the existing fields, `dvbt_rx_daemon` reports:

| Field | Contents |
|---|---|
| `tps` | Parameters received from the transmitter: `modulation`, `code_rate_hp` (also `code_rate`), `code_rate_lp`, `guard_interval`, `mode` (2K / 8K), `hierarchy` (0..3) and `hierarchy_text` (`none`, `alpha=1/2/4`), `cell_id_present`, `cell_id` (16-bit number once both halves were received, else `null`), `frame` (1..4), `frames`, `weak`, `stable`, `age_s` (seconds since the last valid frame), `supported`, `applied`. `valid:false` when there is no recent reading. |
| `decoder` | What the receiver decodes now: `modulation`, `code_rate`, `guard_interval`, `mode`, `hierarchy`, `bandwidth_hz`, `freq_hz`, `follow_tps` (it takes the code rate and guard interval from TPS), `code_rate_source` (`tps`, `search` or `fixed`), `code_rate_search`, `gi_search`, `hw_fec`. |
| `capabilities` | What this board and bitstream decode: `modulations`, `code_rates`, `guard_intervals`, `fft_modes`, `hierarchical`, `bandwidths_mhz`, `hw_fec`, `tps`, `mer`. |
| `locks` | Each acquisition stage: `agc` (AD9361 gain unchanged for 1 s, or manual gain), `gi` (guard-interval timing), `eq` (pilots / equalizer), `tps` (two matching TPS frames), `fec` (HW: Viterbi + sync + RS frame lock), `ts` (packets reaching the daemon), and `stage`, the last stage reached in that order. |
| `cfo_hz` | Carrier frequency offset: whole 2K carriers found by the equalizer plus the fractional NCO correction; 0 without equalizer lock. |
| `ts_bitrate_bps` | Measured transport-stream rate; 0 when not locked. |

A display can compare `tps` with `decoder` (they differ: settings mismatch) and check `tps.supported`
/ `capabilities` (not decodable), and use `locks.stage` to show how far acquisition gets.
