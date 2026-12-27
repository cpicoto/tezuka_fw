# Vivado 2023.2 Integration & LibreSDR Deployment Guide

This guide describes how to synthesize the verified DVB-T 2K QPSK RX PL core into the LibreSDR Tezuka bitstream (`F5OEO/maia-sdr`), deploy `system_top.bin` to the LibreSDR SD card, and run the real-time ARM NEON streaming daemon (`sw/dvbt_rx_daemon_arm`) to output live UDP MPEG-TS video.

---

## 1. Estimated XC7Z020 PL Resource Footprint

| Block | LUTs (est.) | FFs (est.) | BRAM36 | DSP48E1 | Notes |
|---|---:|---:|---:|---:|---|
| `gi_sync.v` (Block 1) | ~1,400 | ~1,600 | 6 | 8 | 2048 IQ delay + 512 CIC + 2560 folded IIR + 16-stage CORDIC |
| `xfft_dvbt_2k` (Block 2, Xilinx free IP) | ~2,100 | ~2,800 | 3 | 12 | 2K Pipelined Streaming I/O, natural order, `/64` scaled |
| `pilot_eq.v` (Block 3) | ~1,200 | ~1,000 | 9 | 8 | Ping-pong FFT + ICFO acc + divider-free `Y*conj(H)` |
| `sym_deinterleaver.v` (Block 4) | ~250 | ~200 | 3 | 0 | Dual-port `H`/`H_inv` ROMs + ping-pong Re/Im BRAM |
| `dvbt_rx_axi.v` (AXI4-Lite + CDC) | ~250 | ~350 | 0 | 0 | Control/status regs at `0x43C30000` |
| **Total DVB-T RX Core** | **~5,200** | **~5,950** | **21** | **28** | Fits comfortably inside stock `tezuka.xsa` free headroom! |
| **Stock `tezuka.xsa` Free Headroom** | **22,400** | **68,820** | **83** | **76** | Leaves >17k LUTs, 62 BRAM36, 48 DSPs still free |

---

## 2. Building the Bitstream in Vivado 2023.2 (`F5OEO/maia-sdr`)

### Automated build (`scripts/build_bitstream.sh`)

**Target toolchain: Vivado 2023.2.** That is the version the maia-sdr ADI
HDL checkout requires (`adi-hdl/scripts/adi_env.tcl`).

The script:
1. checks out `F5OEO/maia-sdr` (`refactor` branch; `MAIA_REF` overrides it)
   and initializes the submodules;
2. patches `projects/tezuka/system_bd.tcl` and `system_project.tcl` in that
   checkout so the libre block design gets the DVB-T RX/TX cores;
3. builds the `libre` project;
4. converts a timing-clean result to `build/bitstream/system_top.bin` with
   `bootgen`.

Use a dedicated checkout: the script modifies those two files, and the
upstream make target cleans and rebuilds the generated project.

**Finding Vivado:** `VIVADO_BIN` sets the Vivado `bin` directory. Without it,
the script tries `C:/Xilinx/Vivado/2023.2/bin`, `/tools/Xilinx/...` and
`/opt/Xilinx/...`, then falls back to `vivado` on `PATH`. If the Vivado it
finds is not 2023.2, it warns and sets `ADI_IGNORE_VERSION_CHECK=1`
(unsupported by ADI).

**Prerequisites:**
- Vivado 2023.2 (`vivado` and `bootgen`), GNU `make` and `git`.
- A `python3` with `amaranth>=0.5,<0.6`, `numpy`, `scipy` and `maia_hdl`
  installed editable *from the checkout being built*. The script refuses to
  run if `maia_hdl` imports from anywhere else.

Use a fresh checkout and build directory for each Vivado version: ADI
library IP and Amaranth IP packaged by another version must not be reused.

**Linux:**

```bash
python3 -m venv ~/maia-venv && . ~/maia-venv/bin/activate
pip install "amaranth>=0.5,<0.6" amaranth-yosys numpy scipy
git clone --recursive -b refactor https://github.com/F5OEO/maia-sdr.git ../maia-sdr
pip install --no-deps -e ../maia-sdr/maia-hdl
VIVADO_BIN=/tools/Xilinx/Vivado/2023.2/bin ./scripts/build_bitstream.sh ../maia-sdr
```

**Windows (Vivado 2023.2 for Windows + MSYS2 `make`):**

1. Create the venv with Windows Python, then copy `venv\Scripts\python.exe`
   to `python3.exe`.
2. Run the build from MSYS2 bash, started from a normal Windows shell
   (PowerShell, cmd or the MSYS2 terminal), not from inside Git Bash. An
   environment inherited from Git Bash lacks `COMSPEC`, so the `vivado`
   launcher exits silently. In a non-login `bash -c`, also put `/usr/bin` on
   `PATH`.

```bash
export PATH=/c/path/to/venv/Scripts:/usr/bin:$PATH
VIVADO_BIN=/c/Xilinx/Vivado/2023.2/bin bash scripts/build_bitstream.sh /c/path/to/maia-sdr
```

From PowerShell, let bash write the log itself (piping Vivado's output
through PowerShell's `*>` broke project creation, see below):

```powershell
& C:\msys64\usr\bin\bash.exe -c "export PATH=/usr/bin:`$PATH; /usr/bin/bash /d/build/run.sh > /d/build/build.log 2>&1"
```

Windows notes:
- **Rebuilding in an existing maia-sdr checkout:** delete the previous project first
  (`maia-hdl/projects/tezuka/libre.{cache,gen,hw,ip_user_files,srcs,runs,sdk,xpr}` and `.Xil`).
  With those left over (and output piped through PowerShell), project creation failed with
  `Could not create slave interpreter '::ipgui_xilinx_com_module_ref_ad_bus_mux_1_0'`.
- Windows Python ignores the IP Makefiles' Unix `PYTHONPATH`, hence the
  editable `maia_hdl` install.
- If your MSYS2 Git lacks the HTTPS helper, clone with Git for Windows.
- In the AMD installer, Vivado ML Standard (free) with only **SoCs ->
  Zynq-7000** devices is enough, about 25-35 GB. Vitis is not needed:
  `bootgen` ships in `Vivado\2023.2\bin`.

2023.1 on Windows crashed synthesizing `dvbt_rx_0` with the default
directive. `integrate_dvbt_rx.tcl` therefore sets `RuntimeOptimized` for
that run, which is harmless on 2023.2.

### Pluto+ (xc7z010): TX-only image

`BOARD=plutoplus scripts/build_bitstream.sh <maia-sdr>` builds a Pluto+ bitstream with the DVB-T **TX** core only. The output is `build/bitstream-plutoplus/system_top.bin`. Flash it with `sw/deploy_to_libresdr.sh <pluto-ip> build/bitstream-plutoplus/system_top.bin`: tezuka on the Pluto+ boots `/boot/system_top.bin` from SD, just like the LibreSDR.

**Why TX only.** The xc7z010 has 17,600 LUT and 80 DSP48. The DVB-T RX core with its xfft needs about 20,400 LUT on its own, which is more than the whole device.

**What changes for this board** (nothing changes for libre):
- **No `tx_fir_interpolator`.** `integrate_dvbt_tx.tcl` splices `dvbt_tx_0` between `util_ad9361_dac_upack` and `axi_ad9361_dac_fifo` instead of in front of the FIR. It also adds `dvbt_2k_prbs_init.vh` and `dvbt_timing.xdc` itself, since the RX script that normally adds them does not run.
- **DSP budget.** TX core 44 + TX IFFT 15 + maia 18 + the 2R2T `axi_ad9361` 20 adds up to 97 DSP, against 80 available. The build therefore sets `ADC_IQCORRECTION_DISABLE`, `DAC_IQCORRECTION_DISABLE` and `ADC_DCFILTER_DISABLE` on `axi_ad9361`. The AD9363 does its own quadrature and DC tracking.

**Result** (maia-sdr `ba62a78`, Vivado 2023.2):
- WNS +0.089 ns, WHS +0.049 ns, WPWS +0.264 ns, 0 failing endpoints.
- 77/80 DSP, 14,016 LUT (80%), 54.5/60 BRAM.

**On the board:**
- The TX core reports `CAP_VER 0x00040007`.
- `board_test.py <pluto-ip> tx --dummy-loads` passes 21/21: 0 underruns, 0 clips.
- The deploy script and `board_test.py` detect "Pluto" in `/proc/device-tree/model`. They then never read the RX core address, which is unmapped on this image.
- `board_test.py <pluto-ip> loopback --dummy-loads --rx-host <libre-ip>` receives the Pluto+ on a LibreSDR. That needs a real RF path between the boards, for example 40-50 dB of attenuation: dummy-load leakage alone only reaches OFDM sync.

### Timing closure (`vivado/dvbt_timing.xdc` + `vivado/dvbt_cdc.xdc`)

Without a multicycle on the DVB-T cores, the build routes with WNS
-13.6 ns and 18.7k failing endpoints. `adi_project_run` then aborts; do not
deploy any `*_bad_timing` output. The causes and fixes:

1. **DVB-T core internals on `util_ad9361_divclk`.**
   - ADI constrains divclk for the interface worst case: `rx_clk` at 250 MHz
     gives `clk_div_sel_1_s` at 125 MHz (8 ns) and `clk_div_sel_0_s` at
     62.5 MHz.
   - But divclk equals the AD9363A sample rate, and the cores only work at
     6.857143 MSPS, a 145.8 ns period.
   - The worst paths are up to 21.4 ns. Examples: the `decim3_fir` DSP
     product -> 7-input sum -> accumulator, and the `pilot_eq` / `gi_sync`
     arithmetic.
   - At other sample rates the cores must be off (`CTRL[0]=0`). The cores
     and both xfft instances are then held in synchronous reset, and the
     bypass muxes pass stock IQ.

   **Fix:** `vivado/dvbt_timing.xdc` (added by `integrate_dvbt_rx.tcl` step
   9, implementation only) applies `set_multicycle_path -setup 4 / -hold 3`
   to every sequential cell *inside* `u_dvbt_rx_core`, `u_dvbt_tx_core`,
   `xfft_dvbt_2k` and `xfft_dvbt_tx_2k`.
   - These paths stay fully timed at 32 ns, which leaves 4.6x margin against
     the real 145.8 ns. This is not a false path.
   - **Consequence:** the DVB-T cores are rated for sample rates up to
     31.25 MSPS.
   - Paths that end outside the cores (bypass muxes, upack/DAC handshake,
     AXI wrappers) keep single-cycle timing.
2. **AXI <-> divclk crossings** are constrained by `vivado/dvbt_cdc.xdc`:
   - req/ack toggle handshakes with static shadow registers, plus snapshot
     banks;
   - `set_max_delay -datapath_only 8 ns`, with both `-from` and `-to` on
     every rule.

   Keep both on every rule. Vivado silently drops a `-datapath_only` rule
   that has no `-from` (`Constraints 18-540`). A rule with only `-from`
   would also remove hold checks on same-domain paths.
3. **Stock full-rate paths** (TX DMA/upack, `cs12_8mux`, XO corrector)
   failed by up to 3 ns from placement pressure. Once (1) was in place they
   closed without changes.

Results of full `scripts/build_bitstream.sh` runs on maia-sdr `ba62a78`,
with 0 failing endpoints in each:

| Vivado | TX core | WNS | WHS | WPWS |
|---|---|---|---|---|
| 2023.1 | v1 | +0.383 ns | +0.039 ns | — |
| 2023.2 | v4 (`CAP_VER 0x00040007`) | +0.356 ns | +0.035 ns | +0.264 ns |

In the v4 build, Vivado applied all 20 `dvbt_cdc.xdc` rules and the
multicycle (30,391 cells), and ignored none.

**After every build:**
- Check that the multicycle and the `dvbt_cdc.xdc` rules are applied, with
  `report_exceptions` and `report_exceptions -ignored`.
- The methodology warning TIMING-46 ("multicycle path with tied CE pins")
  is expected. The cores have no clock enable, and the multicycle relies on
  the sample-rate argument above.

Not yet fixed (functional, not timing): the 32-bit status counters
(`SYM_COUNT`, `DMA_WORDS`, `CORR_PEAK`, `CFO_INC`, `UNDERRUNS`) cross into
the AXI domain bit by bit, so a read can tear while a counter increments.
Read them twice if exact values matter, or move them to a gray-code or
handshake crossing.

### Manual steps

On the Vivado 2023.2 build machine with `F5OEO/maia-sdr` checked out:

1. **Hook our RX + TX Tcl snippets into `maia-hdl/projects/tezuka/system_bd.tcl`**:
   Disable Tezuka's unused DVB-S2 core (`set dvb ""`) to free ~9k LUTs / 60 DSPs, then just before `validate_bd_design` / `save_bd_design` in `system_bd.tcl`, add:
   ```tcl
   source /path/to/libresdr-dvbt-rx/vivado/integrate_dvbt_rx.tcl
   add_dvbt_rx_to_tezuka_bd /path/to/libresdr-dvbt-rx/rtl

   source /path/to/libresdr-dvbt-rx/vivado/integrate_dvbt_tx.tcl
   add_dvbt_tx_to_tezuka_bd /path/to/libresdr-dvbt-rx/rtl
   ```
   - `dvbt_rx_0` (`0x43C30000`, `MAGIC=0x44564254`, v4 `CAP_VER=0x00040003` at `0x20`): splices inline on RX Channel 0 with 3× FIR decimator, safe req/ack + snapshot CDC, and 4-symbol hardware scattered-pilot slip recovery.
   - `dvbt_tx_0` (`0x43C40000`, `MAGIC=0x44565458`, `CAP_VER` at `0x24`: `0x00040007` for the v4 core this step was written for, `0x0006007F` for the RTL as it is now, see [section 4](#4-tx-core-register-map-dvbt_tx_axiv-0x43c40000)): splices inline on TX Channel 0 with backpressure-safe IFFT streamer, gap-safe 3× -67.6 dB polyphase FIR, 8/16-sample raised-cosine symbol-edge windowing (`CTRL[9:8]`, `-67.7 dB` 2 MHz shoulder / `-57.7 dB` 6 MHz shoulder), DMA header resync + `ERR_COUNT` (`0x20`), DAC `CLIP_COUNT` (`0x1C`), and safe req/ack + snapshot CDC.
   - Both Tcl scripts automatically add `vivado/dvbt_cdc.xdc` (`set_max_delay -datapath_only 8.0` on the `100 MHz ↔ 6.857 MHz` CDC shadow/snapshot crossings).
   - Both cores boot in **raw IQ bypass mode (`CTRL=0`)** so stock Tezuka SDR/Maia functionality stays intact.

2. **Build `libre` XSA & Bitstream**:
   ```bash
   source /path/to/maia-sdr/sourceme.first   # Vivado 2023.2 (ADI_IGNORE_VERSION_CHECK only on other versions)
   cd /path/to/maia-sdr/maia-hdl/projects/tezuka
   PROJECT_NAME=libre make all
   ```
   Output XSA lands at `libre.sdk/system_top.xsa` (containing `system_top.bit`).

3. **Convert `system_top.bit` → `system_top.bin` (No Buildroot Rebuild Required for SD Boot!)**:
   ```bash
   unzip -p libre.sdk/system_top.xsa system_top.bit > system_top.bit
   echo "img : {system_top.bit}" > system.bif
   bootgen -image system.bif -process_bitstream bin -arch zynq -w -o i system_top.bin
   ```

4. **Deploy to LibreSDR SD Card (`<sdr-ip>`)**:
   ```bash
   ./sw/deploy_to_libresdr.sh <sdr-ip> /path/to/system_top.bin
   ```
   *(Uses `scp -O` for Dropbear compatibility, backs up `/boot/system_top.bin` to `/boot/system_top.bin.orig`, persists `dvbt_rx_daemon` + Web UI across reboots, and reboots into the new bitstream. To package into QSPI `pluto.frm` instead, copy `libre.sdk/system_top.xsa` to `tezuka_fw/board/tezuka/libre/bitstream/tezuka.xsa` and run `make -C output/libre board-fpga-reconfigure && make -C output/libre`.)*

---

## 3. Running Live DVB-T Reception on the LibreSDR

After reboot, verify both FPGA v4 cores are live:
```sh
devmem 0x43C30004   # -> 0x44564254 ("DVBT" RX)
devmem 0x43C30020   # -> 0x00040003 (RX v4: safe CDC + HW SP slip recovery)
devmem 0x43C40004   # -> 0x44565458 ("DVTX" TX)
devmem 0x43C40024   # -> 0x00040007 (TX v4: RC windowing + clip cnt + CDC/resync); later cores report more, see section 4
```

Tune AD9361 to 1255 MHz, 6 MHz DVB-T (`6.857143 MSPS`, FIR off, `slow_attack` AGC) and stream raw UDP MPEG-TS to your PC (e.g., `<pc-ip>:1234`):
```sh
# 1. Configure AD9361 RX for 6 MHz DVB-T at 1255 MHz
iio_attr -c ad9361-phy -i voltage0 sampling_frequency 6857143
iio_attr -c ad9361-phy out voltage_filter_fir_en 0
iio_attr -d ad9361-phy ensm_mode fdd
iio_attr -c ad9361-phy -i voltage0 rf_bandwidth 6500000
iio_attr -c ad9361-phy -o altvoltage0 frequency 1255000000
iio_attr -c ad9361-phy -i voltage0 gain_control_mode slow_attack

# 2. Stream FPGA soft bits -> ARM NEON FEC -> built-in Web UI (browser video + RF tuner) & optional UDP
#    (-f 0x43C30000 enables the PL DVB-T core and restores bypass mode on Ctrl-C)
#    (Stop stock zynqrx first if it is holding cf-ad9361-lpc open)
iio_readdev -b 65536 cf-ad9361-lpc voltage0 voltage1 | \
    dvbt_rx_daemon -i - -f 0x43C30000 -g 0 -w 8088 -W /root/dvbt-web -u <pc-ip>:1234
```

Play live video:
- **In Browser (no VLC/OBS needed)**: Open **`http://<sdr-ip>:8088/`** (or VLC **`http://<sdr-ip>:8088/stream.ts`**)
- **Raw UDP**: `ffplay -fflags nobuffer udp://@:1234` (or VLC `udp://@:1234`)

---

## 4. TX core register map (`dvbt_tx_axi.v`, `0x43C40000`)

From the header of `rtl/dvbt_tx_axi.v`, which is the reference. 4 KB window, 32-bit registers,
AXI4-Lite. `dvbt_tx_daemon` uses these through `/dev/mem` (`TX_REG_*` in
`app/dvbt/src/dvbt_tx_daemon.c`).

| Offset | Name | Access | Content |
|---|---|---|---|
| `0x00` | `CTRL` | R/W | see below |
| `0x04` | `MAGIC` | RO | `0x44565458` ("DVTX") |
| `0x08` | `STATUS` | RO | `[0]` tx_active, `[1]` fifo_underrun, `[8:2]` sym_idx, `[10:9]` frame_num, `[20:11]` input FIFO fill level |
| `0x0C` | `SYM_COUNT` | RO | OFDM symbols transmitted |
| `0x10` | `UNDERRUNS` | RO | DMA underrun count |
| `0x14` | `TX_GAIN` | R/W | `[15:0]` Q12 digital output gain (default 4096 = 1.0) |
| `0x18` | `FFT_CFG` | R/W | `[15:0]` xfft configuration word (default `0x0AB4`: inverse FFT, sum / 256) |
| `0x1C` | `CLIP_COUNT` | RO | samples clipped at the gain stage / DAC |
| `0x20` | `ERR_COUNT` | RO | `[15:0]` words dropped while looking for a header, `[31:16]` symbol sequence errors |
| `0x24` | `CAP_VER` | RO | `[31:16]` version, `[15:0]` capability bits, see below |

`CTRL`:

| Bits | Name | Meaning |
|---|---|---|
| 0 | `enable` | 0 = raw IQ passes through (stock SDR use), 1 = the core transmits |
| 2:1 | `gi_sel` | guard interval: 0 = 1/32, 1 = 1/16, 2 = 1/8, 3 = 1/4 |
| 3 | `soft_reset` | resets the core and the IFFT |
| 4 | `interp3_en` | 1 = x3 interpolator (1 and 2 MHz channels), 0 = 1x (3 to 8 MHz) |
| 7:5 | `fec_code` | DVB-T code rate, for the TPS and the HW FEC: 0 = 1/2, 1 = 2/3, 2 = 3/4, 3 = 5/6, 4 = 7/8 |
| 9:8 | `win_sel` | symbol edge window: 0 = off, 1 = 8 samples, 2 or 3 = 16 samples |
| 11:10 | `mod_sel` | DVB-T constellation: 0 = QPSK, 1 = 16-QAM, 2 = 64-QAM |
| 12 | `tx_chan2` | 0 = TX1 (DAC channel I0/Q0), 1 = TX2 (I1/Q1); the other channel gets zeros while enabled. Reads back 0 on a core without it |
| 13 | `hw_fec_en` | 0 = the DMA carries packed DVB-T symbol words, 1 = it carries 188-byte TS packets and the FPGA does the FEC. Stays 0 on a core built with `ENABLE_HW_FEC=0` |
| 14 | `sym_mode` | 1 = DVB-T2 symbol mode: the DMA carries ready-made carriers and P1 records ([`t2_symbol_mode.md`](t2_symbol_mode.md)). Overrides bit 13; `fec_code` and `mod_sel` are not used. Change it only in the write that sets `enable`, or while `enable` is 0 or `soft_reset` is 1. Reads back |

After reset `CTRL` is `0x0030` (`interp3_en` = 1, `fec_code` = 2/3, `enable` = 0: bypass).

In symbol mode `STATUS[8:2]` is the low 7 bits of the index of the symbol record being taken,
`STATUS[10:9]` counts P1 records modulo 4, `SYM_COUNT` counts P1 records too, and `ERR_COUNT[31:16]`
counts headers whose index was not the expected one. `TX_GAIN`, `FFT_CFG` and `CLIP_COUNT` are
the same in both modes.

`CAP_VER` capability bits:

| Bit | Meaning |
|---|---|
| 0 | raised-cosine symbol edge window (`CTRL[9:8]`) |
| 1 | `CLIP_COUNT` |
| 2 | safe clock-domain crossing of the registers (the v4 core, which also brought the DMA header resync and `ERR_COUNT`) |
| 3 | 16-QAM and 64-QAM (`CTRL[11:10]`) |
| 4 | HW TX FEC (`CTRL[13]`); only with version 6 |
| 5 | 1x full rate: 3 to 8 MHz channels without the x3 interpolator |
| 6 | DVB-T2 symbol mode (`CTRL[14]`); not with `ENABLE_T2=0` |
| 7 | narrow channels, 62.5 to 500 kHz: CIC interpolator behind the x3 interpolator (`CTRL[27:17]`) |
| 8 | its output shifts for the ratios 2 and 3: 1 MHz on the clock of 6 MHz, and 667 kHz |

Values by core:

| `CAP_VER` | Core |
|---|---|
| `0x00040007` | v4: window, clip count, CDC and resync (the Pluto+ and timing figures above) |
| `0x0006003F` / `0x0005002F` | the RTL before the symbol mode, with / without the HW TX FEC (`ENABLE_HW_FEC`) |
| `0x0006007F` / `0x0005006F` | with the symbol mode, before the narrow channels |
| `0x000600FF` | the RTL now: PlutoSky R2 and LibreSDR |
| `0x000500AF` | the RTL now with `ENABLE_HW_FEC=0`, `ENABLE_T2=0` and `CIC_DSP=1`: Pluto+ |

`dvbt_tx_daemon` refuses DVB-T2 on a core without bit 6.
