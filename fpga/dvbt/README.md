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
| `docs/` | `vivado_integration.md` (register maps, block-design changes), `tezuka_hdl_map.md` |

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
current dvbt.xsa (with MER, 4 Dec 2026) met it with WNS +0.100 ns, WHS +0.033 ns; LUT 74.3 %, DSP 85.0 %
(187 of 220), BRAM 62 %. Before MER: WHS +0.022 ns, DSP 82.3 %.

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
