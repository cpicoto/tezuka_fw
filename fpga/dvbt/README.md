# DVB-T FPGA cores

Verilog sources, Vivado integration scripts and Verilator benches for the DVB-T receiver and
transmitter cores in `board/tezuka/plutoskyr2/bitstream/dvbt.xsa`. The daemons that drive them
are in `app/dvbt/src`.

Copied from `feat/dvbt-board-variants` (commit `7305948`), where the same cores also serve the
LibreSDR and the Pluto+. A fix made there or here has to be carried to the other copy by hand.

## Layout

| Path | Contents |
|---|---|
| `rtl/` | RX core (`dvbt_rx_axi.v` at `0x43C30000`), TX core (`dvbt_tx_axi.v` at `0x43C40000`) and their blocks |
| `vivado/` | Tcl that adds the cores to the maia-sdr / Tezuka block design, CDC and timing constraints |
| `scripts/build_bitstream.sh` | Builds the bitstream with Vivado 2023.2 on a maia-sdr checkout |
| `scripts/fpga_util_json.py`, `fpga_util_hier.tcl` | Utilisation report to `/boot/dvbt/fpga_util.json` (the daemon's `/api/perf`) |
| `sim/` | Verilator benches |
| `docs/` | `vivado_integration.md` (register maps, block-design changes), `tezuka_hdl_map.md` |

## Checks (no Vivado needed)

Linux or WSL with Verilator 5, for example the RX lint:

```bash
cd fpga/dvbt && verilator --lint-only -Wall -Irtl rtl/dvbt_rx_*.v rtl/decim3_fir.v rtl/gi_sync.v   rtl/pilot_eq.v rtl/sym_deinterleaver.v --top-module dvbt_rx_axi
```

The TX benches take the golden FEC model from `app/dvbt/src/dvbt_tx_fec.h`.

## Building the PlutoSky R2 bitstream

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
previous build met it with WNS +0.100 ns, WHS +0.022 ns, LUT 74 %, DSP 82 %, BRAM 62 %.
