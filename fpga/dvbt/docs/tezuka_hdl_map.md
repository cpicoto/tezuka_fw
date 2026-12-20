# Tezuka Firmware & HDL Map for LibreSDR (`board/tezuka/libre`)

This document summarizes the FPGA bitstream flow, external HDL repository, Vivado toolchain requirements, RX IQ-to-DMA block design topology, and firmware packaging for the LibreSDR (`xc7z020clg400-2`) target in `tezuka_fw`.

---

## 1. Bitstream Source: Prebuilt `.xsa` vs. From-Source Build

`tezuka_fw` does **not** build the FPGA bitstream from HDL source. It is a Buildroot `BR2_EXTERNAL` tree (no top-level `Makefile` or `.gitmodules`; built via `./build.sh libre` using `configs/libre_maiasdr_defconfig`) that consumes a **prebuilt, git-tracked `.xsa` archive**:

- **Checked-in XSA**: `tezuka_fw/board/tezuka/libre/bitstream/tezuka.xsa` (1,455,821 bytes, last updated in commit `617b7ed`, 2026-11-04).
- **Checked-in FSBL**: `tezuka_fw/board/tezuka/libre/bitstream/fsbl.elf` (plus overclock variants under `bitstream/overclock/`). FSBL is **not** rebuilt automatically by Buildroot; it only needs a manual rebuild (`xsct create_fsbl_project.tcl libre`) if PS7 DDR/MIO configuration changes. Pure PL RTL changes do not require rebuilding `fsbl.elf`.
- **Extraction during Buildroot build**: `configs/libre_maiasdr_defconfig` enables:
  ```makefile
  BR2_PACKAGE_BOARD_FPGA=y
  BR2_PACKAGE_BOARD_FPGA_BOARD="libre"
  BR2_PACKAGE_BOARD_FPGA_PROJECT="tezuka"
  ```
  `package/board-fpga/board-fpga.mk` simply extracts `system_top.bit` (2,799,248 bytes) from `tezuka.xsa` into `BINARIES_DIR`:
  ```makefile
  $(UNZIP) -o $(@D)/$(BOARD_FPGA_SOURCE) system_top.bit -d $(@D)
  cp -f $(@D)/system_top.bit $(BINARIES_DIR)
  ```

---

## 2. External HDL Repository, Branch, and Vivado Version

| Item | Confirmed Value | Source |
|---|---|---|
| **HDL Repository** | `https://github.com/F5OEO/maia-sdr` (fork of `maia-sdr/maia-sdr`) | `tezuka_fw/CLAUDE.md`, `package/maia-httpd/maia-httpd.mk` |
| **Branch / Commits** | `F5OEO/maia-sdr` (default/dev branch carrying `maia-hdl/projects/tezuka`; `maia-httpd`/`maia-wasm` pinned to `sweep` commit `2637b598`; bitstreams built from later commits including `22d590ce` and the Nov 2026 `symfront` PR) | `git log`, `CLAUDE.md` |
| **Vivado Version** | **Vivado 2023.1** (CL `3865809`, `ADI_IGNORE_VERSION_CHECK` set) | `tezuka.xsa` (`xsa.json`, `xsa.xml`, `sysdef.xml`), `CLAUDE.md` |
| **Target Device** | `xc7z020clg400-2` (53,200 LUTs, 106,400 FFs, 140 BRAM36, 220 DSPs) | `tezuka.xsa` (`sysdef.xml`) |
| **HDL Build Command** | `cd maia-hdl/projects/tezuka && PROJECT_NAME=libre make all` | `CLAUDE.md` |
| **Board HDL Files (in `maia-sdr`)** | `maia-hdl/projects/boards/libre/{ps7.tcl, ports.tcl, system_top.v, system_constr.xdc}`, `maia-hdl/projects/tezuka/{system_project.tcl, system_bd.tcl}`, `maia-hdl/projects/common/xilinx_ad9361.tcl` | `CLAUDE.md`, `doc/fpga_usage.md` |

> **Note on `dvb_fpga` patches**: In a fresh `F5OEO/maia-sdr` checkout, `CLAUDE.md` notes running `make -C maia-hdl patch-dvb_fpga` before building if keeping the DVB-S2 TX encoder. Always run `make all` (not bare `make`) so `ip_cores`, `build_project`, and `install` all run.

### Remaining PL Resource Headroom (from `tezuka.xsa` `xsa.xml` / `doc/fpga_usage.md`)
Even with the full stock Tezuka design loaded (2R2T `axi_ad9361` + `maia_sdr` + DVB-S2 TX + `dvbs2_symfront`), `xsa.xml` reports substantial free PL resources on the XC7Z020:

| Resource | XC7Z020 Total | Free in Stock `tezuka.xsa` | Extra Freed if Dropping DVB-S2 TX (`doc/fpga_usage.md`) |
|---|---:|---:|---:|
| **LUTs** | 53,200 | **22,400** (~42%) | +~8,700 LUTs |
| **FFs / Regs** | 106,400 | **68,820** (~65%) | +~11,600 FFs |
| **BRAM36** | 140 | **83** (~59%) | +16 BRAM36 |
| **DSPs** | 220 | **76** (~35%) | +60 DSPs |

---

## 3. Block Design Topology: `axi_ad9361` RX IQ to `axi_dmac`

Extracted directly from `system.hwh` inside `board/tezuka/libre/bitstream/tezuka.xsa`.

### Clock Domains
| Clock Net | Source | Frequency | Consumers |
|---|---|---|---|
| `axi_ad9361_l_clk` | `axi_ad9361.l_clk` | 2× or 4× baseband `Fs` (LVDS) | `axi_ad9361`, `util_ad9361_adc_fifo.din_clk`, `util_ad9361_divclk.clk` |
| `util_ad9361_divclk_clk_out` | `util_ad9361_divclk` (`/2` in 1R1T, `/4` in 2R2T) | Baseband sample rate (`Fs`, e.g., **6.857143 MHz**) | `util_ad9361_adc_fifo.dout_clk`, `iq_xo_corrector`, `maia_sdr.sampling_clk`, `dvbs2_symfront.iq_clk`, `cs12_*`, `util_ad9361_adc_pack.clk`, `axi_ad9361_adc_dma.fifo_wr_clk` |
| `sys_ps7_FCLK_CLK0` | Zynq PS7 `FCLK_CLK0` | **100.0 MHz** | `M_AXI_GP0` interconnect, all AXI-Lite control slaves, `axi_ad9361_adc_dma.m_dest_axi_aclk`, `S_AXI_HP2`, `maia_sdr_clk.clk_in1` |
| `sys_ps7_FCLK_CLK1` | Zynq PS7 `FCLK_CLK1` | **200.0 MHz** | `axi_ad9361.delay_clk` (`IDELAYCTRL`) |
| `maia_sdr_clk_clk_out1/2/3` | `clk_wiz` MMCM (from 100 MHz) | **62.5 / 125.0 / 187.5 MHz** | `maia_sdr` (62.5/125/187.5 MHz), `S_AXI_HP1` (62.5 MHz), `dvbs2_symfront.proc_clk` (**125.0 MHz**) |

### RX IQ Signal Chain (Channel 0 = I0/Q0, Channel 1 = I1/Q1)

```text
AD9361 LVDS RX pins
       │
       ▼
┌─────────────────────┐  l_clk domain
│ axi_ad9361          │  MODE_1R1T=0 (2R2T, 4×16-bit channels)
│ (0x79020000)        │  adc_data_{i0,q0,i1,q1}[15:0], adc_valid_*, adc_enable_*
└──────────┬──────────┘
           ▼
┌─────────────────────┐  CDC: l_clk ──► util_ad9361_divclk (Fs)
│ util_ad9361_adc_fifo│  util_wfifo (4 ch × 16-bit)
└──────────┬──────────┘
           ▼
┌─────────────────────┐  divclk domain; controlled by vctcxo_lock (0x43C00000)
│ iq_xo_corrector     │  Optional 32-bit CORDIC RX/TX XO frequency rotator
└────┬───────────┬────┘
     │ (I0,Q0)   └──────────────────────────────────────────► (I1,Q1)
     │                                                          │
     ├──► adc_{i,q}_slice[11:0] ──► maia_sdr (0x7C460000)       │
     │                                │ decim_{re,im}_out[15:0] │
     │                                ▼                         │
     │                         interclk_{i,q} (async CDC FIFO)  │
     │                                │                         │
     ▼                                ▼                         │
┌─────────────────────────────────────────┐                     │
│ mux_decim_i / mux_decim_q (ad_bus_mux)  │                     │
│ select = axi_ad9361.up_adc_gpio_out[0]  │                     │
└───────────────────┬─────────────────────┘                     │
                    │ re/im[15:0], strobe                       │
                    ▼                                           │
┌─────────────────────────────────────────┐                     │
│ dvbs2_symfront (0x43C20000)             │ ◄── INLINE RX CORE  │
│ iq_clk = divclk, proc_clk = 125 MHz     │     (bypassable via │
│ re_out/im_out[15:0], strobe_out         │      AXI-Lite ctrl) │
└───────────────────┬─────────────────────┘                     │
                    ▼                                           ▼
        ┌───────────────────┐                       ┌───────────────────┐
        │ cs12_8mux_chan0   │                       │ cs12_8mux_chan1   │
        │ ──► cs12_sync_ch0 │                       │ ──► cs12_sync_ch1 │
        └─────────┬─────────┘                       └─────────┬─────────┘
                  │ fifo_wr_data_0,1[15:0]                    │ fifo_wr_data_2,3[15:0]
                  └────────────────────┐  ┌───────────────────┘
                                       ▼  ▼
                    ┌─────────────────────────────────────────┐
                    │ util_ad9361_adc_pack (util_cpack2)      │
                    │ 4 × 16-bit ──► packed_fifo_wr_data[63:0]│
                    │ fifo_wr_en = chan0_valid | chan1_valid  │
                    └───────────────────┬─────────────────────┘
                                        │ 64-bit FIFO write interface (divclk)
                                        ▼
                    ┌─────────────────────────────────────────┐
                    │ axi_ad9361_adc_dma (axi_dmac)           │
                    │ Base: 0x7C400000, IRQ: GIC SPI 57 (In13)│
                    │ SRC: 64-bit FIFO, DEST: 64-bit AXI-MM   │
                    │ DMA_LENGTH_WIDTH=24, FIFO_SIZE=8        │
                    └───────────────────┬─────────────────────┘
                                        │ 100 MHz AXI-MM
                                        ▼
                       axi_hp2_interconnect ──► sys_ps7.S_AXI_HP2 ──► DDR3 (0x00000000..0x3FFFFFFF)
```

### AXI-Lite Control & Interrupt Map (`system.hwh`)

| Peripheral | Base Address | Size | Notes |
|---|---|---|---|
| `vctcxo_lock` | `0x43C00000` | 4 KB | TCXO/10MHz lock + `iq_xo_corrector` NCO regs (`0x43C00020..28`) |
| `switchdest` / `switchfir` / `switchsrc` | `0x43C01000` / `2000` / `3000` | 4 KB each | TX stream switches |
| `dvbs2_encoder_wrapper_0` | `0x43C10000` | 8 KB | DVB-S2 TX encoder |
| `dvbs2_symfront` | `0x43C20000` | 4 KB | Inline RX symbol front-end (bypassable via reg `0x00`) |
| `axi_ad9361` | `0x79020000` | 64 KB | AD9361 ADC/DAC IIO core (`cf-ad9361-lpc` / `cf-ad9361-dds-core-lpc`) |
| `axi_ad9361_adc_dma` | `0x7C400000` | 4 KB | RX `axi_dmac`, IRQ `sys_concat_intc.In13` (GIC SPI 57) |
| `axi_ad9361_dac_dma` | `0x7C420000` | 4 KB | TX `axi_dmac`, IRQ `sys_concat_intc.In12` (GIC SPI 56) |
| `maia_sdr` | `0x7C460000` | 4 KB | Maia-SDR UIO core, IRQ `sys_concat_intc.In11` (GIC SPI 55) |

### Recommended Insertion Point for our DVB-T RX Core
The existing **`dvbs2_symfront`** core (see `tezuka_fw/app/zynqrx/tools/fpga_symfront.h`) already demonstrates the cleanest integration pattern for Tezuka on LibreSDR:

1. Insert our `dvbt_rx_core` **inline on Channel 0** right after `mux_decim_i`/`mux_decim_q` (either replacing `dvbs2_symfront` in a dedicated DVB-T bitstream or muxed alongside it at `0x43C30000`).
2. Feed it `re_in[15:0]`, `im_in[15:0]`, `strobe_in` on `iq_clk` (`util_ad9361_divclk_clk_out` at 6.857143 MHz) and run the 2K `xfft` / equalizer / de-interleaver on a faster processing clock (e.g., `maia_sdr_clk.clk_out2` = **125 MHz**, giving ~18 cycles/sample for time-shared math!).
3. Provide an AXI-Lite control/status register (`0x00` enable/bypass, lock status, CFO estimate, GI mode):
   - **`enable = 0` (bypass)**: passes raw 16-bit I/Q through untouched so `iio_readdev` IQ capture works identically to stock Tezuka.
   - **`enable = 1` (DVB-T RX mode)**: packs four 8-bit Viterbi soft bits per 32-bit `(I0[15:0], Q0[15:0])` word and asserts `strobe_out` whenever a word is ready. This flows directly through `util_ad9361_adc_pack` -> `axi_ad9361_adc_dma` -> DDR3 -> standard `libiio` RX buffers with **no custom Linux kernel DMA driver required**.

---

## 4. Packaging `system_top.bit` into `BOOT.bin`, `system_top.bin`, and `pluto.frm`

`configs/libre_maiasdr_defconfig` runs four post-image scripts in sequence:
1. `board/tezuka/common/prepost-image.sh`
2. `board/tezuka/common/postimage-qspi.sh`
3. `board/tezuka/common/postimage-sd.sh`
4. `board/tezuka/common/postimage-zip.sh`

With arguments: `board/tezuka/libre zynq-libre.dtb 0x1E00000`.

### Shared Conversion (`prepost-image.sh`)
- Converts `BINARIES_DIR/system_top.bit` to a raw byte-swapped binary `system_top.bit.bin` for U-Boot `fpga load`:
  ```sh
  echo "img : {$BIN_DIR/system_top.bit }" > "$BIN_DIR/system.bif"
  bootgen -image "$BIN_DIR/system.bif" -process_bitstream bin -arch zynq -w -o i "$BIN_DIR/system_top.bit.bin"
  ```
- Note: Buildroot's `host-bootgen` may fail; scripts automatically fall back to `/usr/bin/bootgen` (`bootgen-xlnx`).

### SD Card Flow (`postimage-sd.sh`) — `sdimg/`
- **`sdimg/BOOT.bin` does NOT contain the bitstream!** It bundles only `fsbl.elf` + `u-boot.elf`:
  ```sh
  echo "img : {[bootloader] $BIN_DIR/fsbl.elf $BIN_DIR/u-boot.elf}" > "$SDIMGDIR/boot.bif"
  bootgen -image "$SDIMGDIR/boot.bif" -w -o i "$SDIMGDIR/BOOT.bin"
  ```
- Instead, the raw binary bitstream is placed on the FAT boot partition as **`sdimg/system_top.bin`** (plus `<name>_top.bin`, e.g., `tezuka_top.bin`, for every `*.xsa` in `board/tezuka/libre/bitstream/`).
- At boot (`sdboot_ram` in `board/tezuka/common/uboot-env.txt`), U-Boot executes `fpgaload_mmc`:
  ```sh
  fatload mmc 0 0xF000000 ${bitstream_image}
  fpga load 0 0xF000000 ${filesize}
  ```
  where `bitstream_image=system_top.bin` by default.
- **Fast iteration tip**: On an SD-booting LibreSDR, `/boot` mounts the FAT partition. To test a new bitstream without rebuilding Buildroot, convert `system_top.bit` with `bootgen -process_bitstream bin -arch zynq`, `scp` the resulting `system_top.bin` to `root@<libre-ip>:/boot/system_top.bin` (or set `bitstream_image` in `uEnv.txt`), `sync && reboot`.

### QSPI Flash Flow (`postimage-qspi.sh`) — `flash/`
- **`boot.img` / `boot.frm` / `boot.dfu`**: contains `fsbl.elf` + `u-boot.elf` only (no bitstream).
- **`pluto.frm` / `pluto.dfu` (FIT image)**: bundles `system_top.bit` directly via `board/tezuka/libre/plutomaia.its`:
  ```sh
  cp "$BOARD_DIR/plutomaia.its" "$BIN_DIR/plutomaia.its"
  (cd "$BIN_DIR" && mkimage -f plutomaia.its pluto.itb)
  md5sum pluto.itb | cut -d ' ' -f 1 > pluto.md5
  cat pluto.itb pluto.md5 > pluto.frm
  ```
  Inside `plutomaia.its`:
  - `fdt@1`: `zynq-libre.dtb`
  - `fpga@1`: **`system_top.bit`** (`type = "fpga"`, `compatible = "u-boot,fpga-legacy"`, `load = <0xF000000>`, MD5 hash)
  - `linux_kernel@1`: `zImage` (`compression = "none"`, load/entry `0x8000`)
  - `ramdisk@1`: `rootfs.cpio.xz`
  - Enforced QSPI partition budget: `0x1E00000` (30 MiB).
  - At QSPI boot, U-Boot's `bootm ${fit_load_address}#config@0` loads `fpga@1` into PL before booting the kernel.

### Final Archive (`postimage-zip.sh`)
- Zips `sdimg/*` and `flash/*` into `output/libre/images/tezuka.zip`, copied by `build.sh` to `tezuka_fw/build/libre.zip`.
