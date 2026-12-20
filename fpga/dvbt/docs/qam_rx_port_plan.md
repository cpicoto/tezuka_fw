# 16-QAM / 64-QAM reception: port plan (GNU Radio gr-dtv as reference)

Status: phases 0 and 1 done in simulation (results in sections 7 and 8), 64-QAM included;
not yet built in Vivado or run on a board. Scope: DVB-T 2K, non-hierarchical (alpha = 1), all code rates,
PlutoSky R2 and LibreSDR (Z7020). Pluto+ (xc7z010) has no receiver and is out of scope. 8K is out of
scope.

Sources read: GNU Radio `main`, `gr-dtv/lib/dvbt/` (dvbt_demap_impl.cc, dvbt_bit_inner_deinterleaver_impl.cc,
dvbt_symbol_inner_interleaver_impl.cc, dvbt_viterbi_decoder_impl.cc, dvbt_reference_signals_impl.cc),
GPL-3.0-or-later, the same licence as `package/dvbt`. This tree: `fpga/dvbt/rtl/`, `app/dvbt/src/`.

## 1. What gr-dtv does, next to what we do

| Stage | gr-dtv | This receiver | Take from gr-dtv? |
|---|---|---|---|
| Channel estimate | One symbol's scattered pilots, gain = pilot / received, linear interpolation in frequency (ref.cc:309, 400-440) | Same estimate (pilot_eq.v header, item 4), optional 3/5/7-tap smoothing | No: same method |
| Equalization | Zero-forcing: data x (1 / H), amplitude-normalized | Matched filter Z = Y conj(H): no divider, CSI-weighted (|H|^2 scaling) | No: ours is cheaper and better for soft decisions |
| Demapping | Hard: squared distance to all 2^v points, keep the nearest (demap_impl.cc:104-121) | None yet: Re/Im are the QPSK soft bits | Bit mapping only (see 2) |
| Bit deinterleaver | Scatter b[e][H_e(w)] = bit e of carrier w, forward offsets {0,63,105,42,21,84} (bit_inner_deinterleaver_impl.cc) | v = 2 only, fused into the symbol deinterleaver read (sym_deinterleaver.v:75) | Index math, as the golden model |
| Demux | Serial order from d_perm: b0 b2 b4 b1 b3 b5 (64-QAM), b0 b2 b1 b3 (16-QAM) | QPSK pair only | Yes, as the golden model |
| Symbol deinterleaver | H(q) table, direction swaps on odd/even symbols (symbol_inner_interleaver_impl.cc:154-171) | Same, with even/odd H ROMs | Already equivalent |
| Viterbi | Hard bits 0/1, punctured positions = 2 (erasure) (viterbi_decoder_impl.cc:630-650), SSE2 or generic C | 3-bit soft, depuncturer + Viterbi in the FPGA at 50 MHz | No |

Two independent results from reading gr-dtv:
- The receive offsets are the inverse of the transmit ones. gr-dtv scatters with the forward table;
  written as a gather that is offsets {0, 63, 21, 84, 105, 42}, which is what the scope (section 2 of
  the QAM scope) derived from our TX. For QPSK both forms are {0, 63}, which is why a wrong direction
  cannot show today.
- The demux order b0 b2 b4 b1 b3 b5 matches the inverse of our TX demux (dvbt_tx_fec.v:323-340).

## 2. Port, do not copy

gr-dtv is a correct, standard-checked hard-decision receiver. Its value here is as a reference, not
as code to translate:

- **Not its demapper.** A nearest-point search over 64 points per carrier costs 64 complex distances
  per clock in RTL and throws the soft information away. Hard decisions into the Viterbi cost about
  2 dB against soft decisions on a Gaussian channel, and our QPSK path is already soft. We implement
  per-axis max-log LLRs instead (16-QAM: L0 = z, L1 = |z| - 2u; 64-QAM: L0 = z, L1 = |z| - 4u,
  L2 = ||z| - 4u| - 2u, u = (3/4)|H|^2 / sqrt(10 or 42)), which need one constant multiply of |H|^2
  and adders.
- **Not its equalizer.** Zero-forcing needs a complex divider per carrier and amplifies noise on faded
  carriers; ours keeps the |H|^2 weighting that the soft decoder wants.
- **Not its receiver on the ARM.** The Zynq's Cortex-A9 has no SSE2, so gr-dtv's Viterbi falls back to
  generic C, far below the 31.7 Mbit/s of 8 MHz 64-QAM 7/8. QAM stays hardware-FEC only.
- **Yes: its constellation bit mapping, bit deinterleaver, demux and symbol deinterleaver index math**,
  as an independent golden model for the Python reference and the test vectors.
- **Yes: its transmitter and receiver as independent test equipment** (section 3). This is the main
  thing gr-dtv adds: today our QAM transmitter is the only QAM source, so a TX bug mirrored by an RX bug
  would pass every loopback test while no other receiver could decode us.

## 3. Reference chain (GNU Radio on the workstation, B210 for captures)

gr-dtv is available in two places, both checked on 7 Dec 2026:
- Windows, conda env `gnuradio` (GNU Radio 3.10.1.1): gr-dtv imports when run through
  `conda run -n gnuradio` (or an activated env; bare `python.exe` misses its DLLs). Its `gr-uhd` does
  not load there (`uhd_python`: procedure not found, against the env's UHD 4.1.0.5), so this env does
  not drive the B210 directly.
- WSL `copilot-tezuka-build-bed3d110` (GNU Radio 3.10.9.2): gr-dtv imports.

The B210 (LibreSDR B210 clone, 200T FPGA image) is driven from the conda env `uhd` (UHD 4.11) with the
bench helper that keeps the device open between captures (`b210_dev.py`, 1255 MHz antenna on RX2 B,
70 cm on RX2 A). Captures are written as cs16 files and decoded offline by gr-dtv in the `gnuradio`
env, so the two environments never have to share a process. gr-dtv's 6 MHz sample rate is exactly
48/7 = 6.857143 MS/s, the rate this receiver and the B210 captures already use, so no resampling is
needed.

1. **gr-dtv TX to our RX.** A flowgraph script (no GUI) produces 2K IQ files for QPSK, 16-QAM and
   64-QAM at the code rates and guard intervals in the test matrix, from a known TS (one of
   /boot/dvbt/test_*.ts). The files go through `sim/addnoise.py` into `tb_dvbt_rx_axi`.
   Pass: TPS shows the constellation, ts_locked, the TS out equals the TS in.
2. **Our TX to gr-dtv RX.** Our TX core's output (Verilator `tb_tx_core` with the new modulation
   argument) and a B210 capture of a board transmitting QAM go into the gr-dtv receive chain. Pass: the
   TS decodes. This checks our transmitter against the standard, independent of our receiver.
3. **Python soft reference.** `sim/dvbt_qam_softbits_ref.py` (new, next to `dvbt_softbits_ref.py`):
   max-log demap, inverse bit interleaver, demux. Check: on noise-free gr-dtv IQ, the signs of its
   LLRs equal gr-dtv's hard decisions bit for bit, after its deinterleaver.

The scripts live in `fpga/dvbt/sim/grdtv/`; they need GNU Radio only on the workstation (Windows env
or WSL), not in the image or CI. Fixing `gr-uhd` in the Windows `gnuradio` env (a UHD build that
matches it) would allow live B210 flowgraphs, but nothing in this plan depends on it.

## 4. Phases

| Phase | Work | Effort |
|---|---|---|
| 0 | Reference chain (section 3, items 1-3), golden vectors, `tb_tx_core` modulation argument | 3-4 days |
| 1 | 16-QAM: demapper with LLR scaling, write-side-permuted 4-bank deinterleaver, 18-bit pair FIFO + serializer, CTRL[15:14] constellation and CAP_VER bit 6, daemon (tps_supported, decoder/capabilities JSON, rx_note, rx_last.json modulation) | 1.5-2 weeks |
| 2 | 64-QAM: 6 banks, LLR shift tuning, QAM MER slicer (report MER as unavailable until then), SNR sweeps | 1-1.5 weeks |
| 3 | 8 MHz 64-QAM 7/8 throughput, SEARCH_PAIRS_MAX scaled by v/2, timing closure on both Z7020 bitstreams, LibreSDR branch update, over-the-air tests | about 1 week |

Total about 4.5 to 5.5 weeks of focused work.

## 5. Test matrix

Simulation (each against both TX sources, ours and gr-dtv):

| Mode | SNR | Pass |
|---|---|---|
| QPSK, all rates (regression) | as today | bit-identical to the current checks |
| 16-QAM 1/2, 3/4 | 20 dB | 0 bad packets |
| 64-QAM 2/3 | 25 dB | 0 bad packets |
| 64-QAM 7/8 | 28 dB, fec_ratio 5 | 0 bad packets, no FIFO overflow |
| 16-QAM 1/2 sweep | 8-16 dB | threshold within 1.5 dB of theory (~9.5 dB) |
| 64-QAM 2/3 sweep | 14-24 dB | threshold within 1.5 dB of theory (~17 dB) |

Bench: PlutoSky TX2 to RX2 loopback, then LibreSDR to PlutoSky over RF, 16/64-QAM at 6 and 8 MHz:
0 bad packets for 10 minutes, `/api/status` tps.supported true and decoder.modulation matching; and a
B210 capture of each mode decoded by gr-dtv (section 3, item 2).

## 6. Risks and open questions

- Timing: PlutoSky WNS is +0.100 ns today; LibreSDR DSP use is 90.5 %.
- 3-bit soft input to the Viterbi: about 0.3-0.5 dB loss expected on 64-QAM. Going to 4 bits means
  reworking the Viterbi metric widths.
- Channel estimation is single-symbol with frequency interpolation only, in gr-dtv and here. It is
  enough for the bench; on real multipath, 64-QAM may need time interpolation across 4 symbols (more
  BRAM). Not in this plan; measure first.
- The LibreSDR copy of the cores is on another branch and must be updated by hand.
- Per-block FPGA utilization is not in the tree; the resource numbers in the QAM scope are estimates.
- gr-dtv is GPL-3.0-or-later like `package/dvbt`; we take algorithms and tables, write the RTL new,
  and keep the GNU Radio scripts in the sim tree only.

Development notes (traps, wrong first tries, tooling, loading a test image): `qam_rx_dev_notes.md`.

## 7. Phase 0 results (8 Dec 2026)

All in `fpga/dvbt/sim/` and run with one command in WSL `copilot-tezuka-build-bed3d110` (GNU Radio
3.10.9.2, Verilator 5.020), about 40 s on 8 jobs:

    fpga/dvbt/sim/grdtv/run_phase0.sh          # or: run_phase0.sh quick (code rate 2/3 only)

The gr-dtv scripts alone also run on Windows, `conda run -n gnuradio python grdtv_rx.py ...`
(GNU Radio 3.10.1.1; checked with 64-QAM 3/4, all packets good). A Windows checkout has the shell
scripts in CRLF (core.autocrlf), which bash rejects: run them from a Linux/WSL checkout, or an LF copy.

| Piece | File |
|---|---|
| gr-dtv 2K transmitter, TS to cs16/cf32, any constellation/rate/GI, optional dump of the coded bits | `grdtv/grdtv_tx.py` |
| gr-dtv 2K receiver, IQ to TS, optional dumps of its bit deinterleaver output and equalized carriers | `grdtv/grdtv_rx.py` |
| Test TS (tb_tx_core's pattern, every packet self-identifying) and the packet checker | `grdtv/grdtv_common.py` |
| Soft reference: max-log per-axis LLRs, inverse bit interleaver (gather {0,63,21,84,105,42}), demux b0 b2 b4 b1 b3 b5 / b0 b2 b1 b3; float and integer model | `dvbt_qam_softbits_ref.py` |
| Modulation argument (9th, 0/1/2) for the TX core bench | `tb_tx_core.cpp` |
| Golden vectors | `grdtv/make_qam_vectors.py` |

Results, every one PASS (85 checks; QPSK, 16-QAM, 64-QAM x rates 1/2..7/8 at GI 1/32, plus QPSK 1/2
GI 1/16, 16-QAM 3/4 GI 1/8, 64-QAM 2/3 GI 1/4):
- **gr-dtv TX to gr-dtv RX**: every packet good. The chain works as test equipment.
- **Soft reference on noise-free gr-dtv IQ**: every LLR sign equals gr-dtv's hard decisions after its
  bit deinterleaver, and also the gr-dtv transmitter's own coded bits (its inner coder output), for
  400 symbols per mode, float and integer model alike. This confirms the gather offsets, the demux
  order and the bit order (first coded bit = y0 = MSB of gr-dtv's per-carrier byte) against an
  independent implementation.
- **Our TX core (tb_tx_core, 16/64-QAM) to gr-dtv RX**: every packet good, every mode. Our QAM
  transmitter is standard-conformant, independently of our receiver.
- **Soft reference on our TX's IQ**: signs equal gr-dtv RX's deinterleaver output; MER 72.9 dB (the
  model's front end is exact on a clean signal).
- **gr-dtv TX QPSK to our receiver** (tb_dvbt_rx_axi, HW FEC): ts_locked, 0 bad packets, TPS read
  correctly, all five rates. The reference chain and today's receiver agree.

Findings:
- gr-dtv's transmitter puts out an invalid first OFDM symbol (its data cells are off the constellation
  grid; gr-dtv's own receiver never decodes it, it drops the first 4 frames while it acquires). The
  coded-bit check starts at symbol 1. The reference's MER line on gr-dtv IQ is informational only
  (41 to 73 dB depending on the mode, from start-up symbols); the sign checks are what count.
- `u = (3/4) |H|^2 / sqrt(10 or 42)` with H the raw pilot (4/3 boost left in, as pilot_eq.v) is the
  right threshold unit: the integer model gives identical signs. Integer model, for the RTL:
  T = (hh * C) >> 16, C = 31086 (16-QAM) or 15169 (64-QAM); 16-QAM y2 = |Zr| - T; 64-QAM
  y2 = |Zr| - 2T, y4 = ||Zr| - 2T| - T. (Phase 1 replaced the multiply by shifts and adds,
  T = hh/2 - hh/32 + hh/256 and hh/4 - hh/64 - hh/256, within 0.5 %; see section 8.)
- The integer vectors scale Z and hh per symbol so that mean hh = 2^12; pilot_eq.v's AGC (target
  mean |Zr| + |Zi| of about 86, 8-bit saturation) is sized for QPSK and will need a separate QAM
  target in phase 1 (outer 64-QAM points sit at 7/sqrt(42) against 1/sqrt(2)).
- gr-uhd was not needed: B210 captures of a board transmitting QAM (plan item 3.2, bench part) are
  still to do once the user agrees to key a transmitter; `grdtv_rx.py` decodes a cs16 capture as is.

Golden vectors (`$TMPDIR/dvbt_qam_phase0/vectors/<case>/`, regenerated by run_phase0.sh, not in git:
64-QAM is about 6 MB per TPS frame): one TPS frame (68 symbols, from symbol 1) per case, code rate
2/3, GI 1/32, for QPSK/16-QAM/64-QAM from both transmitters noise-free, plus our TX 16-QAM at 20 dB
and 64-QAM at 25 dB SNR. Each case holds `carriers.i32` (zr, zi, hh per carrier in pilot_eq output
order: the demapper input), `sym_odd.u8`, `llr.i32` (demapper output), `serial.i32` (after symbol +
bit deinterleaver + demux: the Viterbi input order), `perm_even.i32` / `perm_odd.i32` (the
deinterleaver as an index map) and `meta.json` (mode, constants, sha256 of each file). The format
is described in make_qam_vectors.py.

## 8. Phase 1 results (8 Dec 2026): 16-QAM and 64-QAM in the RTL and the daemon

64-QAM came along with 16-QAM: the demapper and the deinterleaver are the same code for v = 4
and 6, so both are in. Design as in the README section "RX 16-QAM and 64-QAM":
- `rtl/dvbt_qam_demap.v` in `pilot_eq.v`: per-axis LLRs from Z and |H|^2 (the MER block's |H|^2
  product is shared: no new DSP), T by shifts and adds, a gain of 2 / 4 after the per-symbol AGC
  so the constellation step sits where the 3-bit FEC quantizer was set for QPSK. QPSK output is
  unchanged bit for bit.
- `rtl/sym_deinterleaver.v`: rewritten with six banks and both permutations on the write side
  (`dvbt_2k_slot_init.vh` gives {w / 126, w % 126}); the read walks one address per clock.
- `rtl/dvbt_rx_fec.v`: 18-bit group FIFO (still one RAMB18) and a serializer with a 2-word queue,
  one soft pair per FEC clock in every mode. A first version with a 1-word prefetch delivered one
  word every 3 clocks and overflowed even on QPSK at the bench's 2x FEC clock.
- `rtl/dvbt_rx_axi.v`: CTRL[15:14] constellation, CAP_VER 0x0006007F. A change takes effect at
  the next symbol and flushes the FEC search; no soft reset needed.
- `dvbt_rx_daemon.c`: CAP_VER[6] -> 16/64-QAM accepted from TPS (HW FEC mode), CTRL[15:14] set
  with the code rate, `decoder.modulation`, `capabilities.modulations`, `rx_note`, and
  `rx_last.json` `constellation` / `modulation` (older files without it still load). `mer_db` is
  -1 on 16/64-QAM: the MER block decides on QPSK quadrants (phase 2: QAM slicer). Builds without
  warnings with gcc and the Buildroot arm-linux-gcc.

Simulation, all PASS:
- `run_checks.sh` (41 checks): every QPSK check with the same numbers as before (MER 19.07 /
  19.10 dB, same packet counts); 16-QAM 1/2 and 3/4 at 20 dB, 2/3 GI 1/8 found by the auto rate
  search at 20 dB, 7/8 at 2 MHz and 23 dB, 64-QAM 2/3 at 25 dB, 7/8 at 28 dB: TPS read, ts_locked,
  0 bad packets, no FIFO overflow (FEC clock 5x the sample clock); golden vectors: demapper and
  deinterleaver RTL bit-exact against the Python model (16-QAM at 20 dB, 64-QAM at 25 dB, one TPS
  frame each, `sim/tb_qam_vectors.cpp`).
- `grdtv/run_phase0.sh` (95 checks): phase 0's matrix, plus gr-dtv's transmitter into our
  receiver at every constellation and code rate (QPSK 20 dB, 16-QAM 23 dB, 64-QAM 28 dB): 0 bad
  packets, TPS read as sent. Our receiver decodes an independent standard transmitter in every
  2K non-hierarchical mode.

Not done yet:
- Vivado build, timing and utilization (phase 3). Expected cost: 4 more RAMB36 (six LLR banks
  instead of two), some LUTs for the demapper and the write-side address adders, no DSP.
- Phase 2: a QAM MER slicer, SNR sweeps against the theoretical thresholds, LLR scale tuning.
- Bench: PlutoSky R2 (.158 only, by the user's assignment) TX to RX loopback and a B210 capture
  decoded by gr-dtv, with the user's OK before keying.

## 9. Phase 2 and the PlutoSky R2 bitstream (8 Dec 2026)

**MER on QAM** (64c33af): the MER block slices each axis to the constellation's levels
(d = 1, 3, 5, 7; thresholds from the demapper's T) and weights its sums with them, so the
existing `MER = ZH^2 / (2 ZZ HH - ZH^2)` holds in every mode and the daemon reports `mer_db` again.
In simulation: 16-QAM 19.07 dB at 20 dB SNR, 64-QAM 24.03 dB at 25 dB (QPSK 19.06 dB at 20 dB,
unchanged), 41.9 / 42.3 dB noise-free. No new DSP.

**LLR scale** (261edf6): sweeps of both scales showed a further gain of 2 helps at code rates
3/4..7/8 (64-QAM 7/8 at 21 dB: 1 bad packet instead of 113; RS corrections halved or better) and
hurts at 1/2 and 2/3, so pilot_eq applies it from the configured code rate.

**Thresholds** (`sim/snr_sweep.sh`, TX core's own signal + white noise, 1 dB steps, threshold =
lowest SNR from which every point decodes with 0 bad packets over about 280 symbols; C/N in band =
SNR + 0.8 dB) against ETSI EN 300 744 Table A.1 (Gaussian channel):

| Mode | 1/2 | 2/3 | 3/4 | 5/6 | 7/8 |
|---|---|---|---|---|---|
| 16-QAM, C/N here | 9.8 | 11.8 | 13.8 | 14.8 | 15.8 |
| 16-QAM, ETSI | 8.8 | 11.1 | 12.5 | 13.5 | 13.9 |
| 64-QAM, C/N here | 14.8 | 17.8 | 18.8 | 20.8 | 22.8 |
| 64-QAM, ETSI | 14.4 | 16.5 | 18.0 | 19.3 | 20.1 |
| QPSK 2/3 | | 5.8 (ETSI 4.9) | | | |

Within the plan's 1.5 dB except 16-QAM 7/8 (1.9 dB) and 64-QAM 7/8 (2.7 dB on the 1 dB grid; at
21 dB SNR it already loses only 1 packet in 1196, so nearer 2 dB). The high punctured rates are
where the 3-bit Viterbi input costs most; 4-bit soft input (section 6) is the next step if needed.

**Bitstream** (658970f, `board/tezuka/plutoskyr2/bitstream/dvbt.xsa`, built from 261edf6 on
maia-sdr ba62a78, Vivado 2023.2, `D:\Xilinx\build\ww7ats-plutoskyr2-qam`): all timing constraints
met, WNS +0.100 ns, WHS +0.025 ns; LUT 41161 (77.4 %), BRAM 90.5 tiles (64.6 %), DSP 187
(85.0 %). Previous dvbt.xsa: WHS +0.036 ns, LUT 74.6 %, BRAM 62 %, DSP 85.0 %. (The 3e6b18d build,
without the MER slicer and the rate-dependent gain: WNS +0.100, WHS +0.037, LUT 76.1 %.)

**Image**: `plutoskyr2_dvbt` built from 658970f in WSL `/root/tezuka-qam` (a separate clone, not
`/root/tezuka`): VERSION `v0.3.24-dvbt.3-12-g658970f`, staged with its md5 list in
`D:\Xilinx\build\ww7ats-plutoskyr2-qam\image-658970f`.

## 10. On the PlutoSky R2 at 192.168.1.158 (8 Dec 2026)

Loaded through dvbt_fwupdate's trial boot (procedure in `qam_rx_dev_notes.md` section 5): the
changed files only (uImage, uramdisk.image.xz, uEnv.txt, system_top.bin, dvbt_top.bin; BOOT.bin and
devicetree.dtb kept), each md5-checked in `/boot/dvbt_update/staging`; the previous files are in
`/boot/dvbt_update/backup` and on the PC in `D:\Xilinx\build\ww7ats-plutoskyr2-qam\backup-158-20261208`.
After the reboot: VERSION `v0.3.24-dvbt.3-12-g658970f`, RX CAP_VER 0x0006007F, dvbt_rx_daemon,
dvbt_tx_daemon and dvbt_ssdpd running, ports 8088/8089 listening, TX idle (0x43C40000 = 0, TX LO
powered down); the updater confirmed the trial (`FW_CONFIRMED`) and recorded it in `installed.json`
under the same build number 2026120805, so the next official build is still offered.

**On-air self loopback** (8 Dec 2026, with the user's OK): the board's own TX2 into its RX2 on
antennas, 435.25 MHz, 2 MHz, GI 1/32, TX attenuation -40 dB, test card TS, 15 to 20 s per mode.
The RX was tuned only (frequency, bandwidth, port); it took the constellation and code rate from TPS
by itself in every mode.

| Mode | Lock after | Bad packets | MER | Notes |
|---|---|---|---|---|
| QPSK 2/3 | 1 s | 0 | 33.5 dB | |
| 16-QAM 2/3 | 1 s | 0 | 32.5 dB | |
| 16-QAM 3/4 | 1 s | 0 | 33.8 dB | FPGA counters: +24209 ok in 8 s, 0 RS fixes |
| 16-QAM 7/8 | 1 s | 0 | 34.3 dB | |
| 64-QAM 1/2 | 1 s | 0 | 35.1 dB | |
| 64-QAM 2/3 | 1 s | 0 | 34.4 dB | |
| 64-QAM 7/8 | 1 s | 0 | 34.4 dB | FPGA counters: +42371 ok in 8 s, 0 bad, 5290 RS fixes |

At -60 dB the RX AGC ran out of gain (73 dB) and the signal stayed too weak to hold lock. One
first 16-QAM 3/4 run read MER 19 dB; the rerun read 34 dB (probably a passing interferer).
64-QAM 7/8 decodes cleanly but with RS corrections at 34 dB MER, consistent with the 3-bit Viterbi
input costing most at that rate (section 9).

## 11. LibreSDR bitstream and the LibreSDR at 192.168.1.156 (8 Dec 2026)

**Bitstream** (b740d10, `board/tezuka/libre/bitstream/dvbt.xsa`, same RTL as 261edf6, maia-sdr
ba62a78, Vivado 2023.2, `D:\Xilinx\build\ww7ats-libre-qam`): all timing constraints met, WNS
+0.278 ns, WHS +0.032 ns; LUT 44385 (83.4 %), BRAM 90.5 tiles (64.6 %), DSP 199 (90.5 %).
Previous libre build: WNS +0.322, WHS +0.041, LUT 81.0 %, BRAM 62.1 %, DSP 90.5 %.

**Image**: `libre_dvbt` from a local build branch in WSL `/root/tezuka-qam` (`build/qam-repeater`,
not pushed): this branch plus the DVB-T repeater commit 95ae5ed (merged without conflicts; both
daemons compile clean), VERSION `v0.3.24-dvbt.3-19-g361b7d2`. Staged with its md5 list in
`D:\Xilinx\build\ww7ats-libre-qam\image-361b7d2`.

**Installed on .156** through the same trial boot as .158 (uImage, uramdisk.image.xz, uEnv.txt,
system_top.bin, dvbt_top.bin; BOOT.bin, devicetree.dtb and tezuka_top.bin unchanged). The whole
previous `/boot` (the repeater image 95ae5ed) is on the PC, md5-checked, in
`D:\Xilinx\build\ww7ats-libre-qam\backup-156-20261208\boot156.tar`; the replaced files are also in
`/boot/dvbt_update/backup`. After the reboot: `FW_CONFIRMED`, RX CAP_VER 0x0006007F, the three
daemons from the image running (the old copies in `/boot/dvbt` are not used), ports 8088/8089
listening, `/repeater.html` served, the repeater API present (401 without pairing), TX idle.

**QAM reception on .156, over the air** (8 Dec 2026, with the user's OK): the PlutoSky R2 at .158
transmitting on TX2 (435.25 MHz, 2 MHz, GI 1/32, -40 dB, test card) into the LibreSDR's RX1, the
LibreSDR's repeater feed held off during the test so its own TX could not key. The receiver took
the constellation and code rate from TPS in every mode and locked within 1 s:

| Mode | MER | Bad packets while locked |
|---|---|---|
| QPSK 2/3 | 25.2 dB | 0 |
| 16-QAM 1/2, 2/3, 3/4, 7/8 | 25.4 to 25.6 dB | 0 |
| 64-QAM 1/2, 2/3, 3/4, 7/8 | 25.8 to 25.9 dB | 0 |

(The first 16-QAM 7/8 and 64-QAM 1/2 runs read the previous mode's last status in their first
sample; both reruns, 15 s each, were clean.) Repeating itself was not tested on the air: the user
sets up the repeater parameters. Both boards were put back as found afterwards, including .156's
repeater input (435.25 MHz RX1) with the feed on and its TX armed at 1255 MHz on TX1.

**Live video, and front-end overload**: the user's OBS stream (RTMP into .158, 16-QAM 7/8, about
5.3 Mbit/s) at 0 dB TX attenuation overloaded .156 a few metres away: RX gain pinned at 1 dB, TPS
read correctly and GI/EQ locked, but MER about 11 dB (16-QAM 7/8 needs about 15 dB or more), so no
TS lock. At -20 dB the gain rose to 11-12 dB, TS locked with 0 bad packets (a few RS fixes per
second) and the video played. With the boards this close, keep the TX at -20 dB or lower, and
read an RX gain pinned near its minimum as overload, not a weak signal.

## 12. Guard interval fix on both boards (8 Dec 2026)

Repeating 6 MHz 64-QAM 1/2 GI 1/4 from .156, the PlutoSky R2 read TPS but about 3 dB MER and
never locked. A B210 capture of .156's signal (MER 21.2 dB in gr-dtv, 0.26 % bad packets with
gr-dtv's hard decisions) through the RTL bench read 12.5 dB and no lock: a receiver bug, not RF.
Cause and fix (88fbe6f): gi_sync's FFT window backoff grew with the guard interval (GI/8 samples),
and pilot_eq's per-symbol interpolation between pilots 12 carriers apart cannot follow the phase
slope that creates. 8 samples at every guard interval: 64-QAM 1/2 at 25 dB reads 24.0 dB at
GI 1/4, 1/8 and 1/32 (before: 11.1, 19.5, 24.1), the capture decodes (22.1 dB, 0 bad), and
`run_checks.sh` passes all 45 checks (16-QAM GI 1/8 now 19.04 dB like GI 1/32).

Bitstreams rebuilt with the DVB-T RX IP cache entries moved aside (the first rebuild reused the
cached netlist and came out identical; see the dev notes): PlutoSky R2 f3dbc6a (WNS +0.100 ns,
WHS +0.049 ns, LUT 76.9 %), LibreSDR 136171d (WNS +0.172 ns, WHS +0.032 ns, LUT 82.9 %).
Images: .158 `v0.3.24-dvbt.3-22-gf3dbc6a` (this branch), .156 `v0.3.24-dvbt.3-27-gc854555`
(this branch plus the repeater, local build branch); each image's system_top.bin checked equal to
the new Vivado output. Installed through the trial boot on both with the user's OK; both
`FW_CONFIRMED`, RX CAP_VER 0x0006007F, daemons up. Previous images on the PC in
`D:\Xilinx\build\ww7ats-plutoskyr2-qam\backup-158-658970f` and
`D:\Xilinx\build\ww7ats-libre-qam\backup-156-361b7d2`, and in each board's
`/boot/dvbt_update/backup`.

Findings on the board software, not the QAM RTL:
- The TX unkeys after 15 s without `POST /api/tx/heartbeat` (deadman); a scripted test must send it.
- `dvbt_rx_daemon` adds 2^32 to `ok_pkts` / `bad_pkts` / `rs_fixes` in `/api/status` each time the
  RX is retuned (the core's counters restart from 0 and the daemon's running total treats that as a
  wrap). The FPGA registers (0x24..0x2C) are right; the API totals are not.

## 13. 4-bit soft Viterbi and 128-step traceback (10 Dec 2026)

Goal: close the 7/8 gap of section 9 (16-QAM 7/8 1.9 dB, 64-QAM 7/8 about 2 dB above ETSI).

**4-bit input alone was not enough.** With the soft input widened to 4 bits (quantizer
`{~s[7], s[6:4]}`, 24-bit group FIFO word, depuncturer and Viterbi `SW` = 4, 9-bit path
metrics normalized by 128), the RTL bench moved 64-QAM 7/8 from 21.5 to 21.0 dB SNR and left
16-QAM 7/8 at 15.0 dB.

**C model** (`sim/vitsim.c`: K=7 code, puncturing, Gray PAM per axis, AWGN, max-log LLRs, the
RTL's 8-bit and N-bit quantizers, block traceback like the RTL). 64-QAM 7/8, Es/N0 at a BER of
2e-4 after the Viterbi:

| Decoder | Es/N0 |
|---|---|
| Unquantized, 256-step traceback from the best state (reference) | 20.0 dB |
| Unquantized, 64-step blocks from state 0 (the RTL's traceback) | above 21.3 dB |
| 3-bit, 64-step blocks from state 0 (the first RTL) | about 21.5 dB |
| 4-bit, 64-step blocks from the best state | about 20.2 dB |
| 4-bit, 128-step blocks from state 0 (this version) | about 20.1 dB |

So the traceback was the main loss: it started from state 0 and ran 64 steps, deciding each bit
only 64 to 127 steps back, too short at 7/8. 16-QAM 7/8 showed the same (about 15.8 -> 14.4 dB).
128-step blocks and traceback (`TBL` = 7) cost only wider counters, 128-bit LIFOs and survivor
RAMs of 1024 x 64 (four RAMB36 instead of two, so that at 100 % duty the decode never reads a slot
being rewritten). A best-state start would need a 64-way compare tree for a similar result.

**RTL bench** (`sim/snr_sweep.sh`, 0.5 dB steps, threshold = lowest SNR from which every point
decodes with 0 bad packets; C/N = SNR + 0.8 dB):

| Mode | 1/2 | 2/3 | 3/4 | 5/6 | 7/8 |
|---|---|---|---|---|---|
| 16-QAM, C/N now | 9.3 | 11.3 | 12.8 | 14.3 | 14.8 |
| 16-QAM, section 9 (1 dB grid) | 9.8 | 11.8 | 13.8 | 14.8 | 15.8 |
| 16-QAM, ETSI | 8.8 | 11.1 | 12.5 | 13.5 | 13.9 |
| 64-QAM, C/N now | 13.8 | 16.8 | 18.3 | 19.8 | 20.8 |
| 64-QAM, section 9 (1 dB grid) | 14.8 | 17.8 | 18.8 | 20.8 | 22.8 |
| 64-QAM, ETSI | 14.4 | 16.5 | 18.0 | 19.3 | 20.1 |

Measured on the same 0.5 dB grid before and after: 16-QAM 7/8 15.0 -> 14.0 dB SNR, 64-QAM 7/8
21.5 -> 20.0 dB, QPSK 7/8 9.0 -> 7.5 dB; QPSK 1/2 and 2/3 unchanged (3.0 and 5.0 dB). Every mode
is now within 0.9 dB of ETSI. The LLR gain was swept again (x2 more at 3/4..7/8, x2 at all rates):
the existing setting stays the best. `run_checks.sh`: 46/46 PASS.

**gr-dtv on the same noisy signals** (`sim/grdtv/grdtv_rx.py`, hard-decision Viterbi): 16-QAM 7/8
decodes from 16.0 dB, 64-QAM 7/8 from 22.0 dB SNR. The RTL is now 2 dB better than gr-dtv at 7/8
(it was 1.0 and 0.5 dB better).

**Bitstreams** (Vivado 2023.2, maia-sdr ba62a78, DVB-T RX IP cache entries moved aside first;
each `system_top.bin` checked different from the previous build's):

| Board | WNS | WHS | LUT | BRAM tiles | DSP | system_top.bin sha256 |
|---|---|---|---|---|---|---|
| PlutoSky R2 | +0.100 ns | +0.015 ns | 77.7 % | 93 (66.4 %) | 85.0 % | 0a443889... |
| LibreSDR | +0.111 ns | +0.011 ns | 83.8 % | 93 (66.4 %) | 90.5 % | 5df13177... |

Against the guard-interval-fix builds (section 12): about +0.8 % LUT and +2.5 BRAM tiles, the
larger survivor RAMs. Hold slack is smaller than before (+0.049 / +0.032 ns) but met. Running the
two Vivado builds at the same time failed the second one at block-design creation ("Failed to
create Customization object"); build one board at a time. Not yet tested on a board.
