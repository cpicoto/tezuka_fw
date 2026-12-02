# Credits & Attribution

This repository (`ne0phaze/tezuka_fw`) is a **DVB-T–focused fork** of **[F5OEO/tezuka_fw](https://github.com/F5OEO/tezuka_fw)**. It builds directly upon the outstanding open-source work of the amateur television, SDR, and embedded FPGA communities. Full credit and gratitude go to all original authors and fork contributors:

## Original Upstream Project — Tezuka Firmware (`F5OEO/tezuka_fw`)
- **Primary Author**: **Evariste Courjaud (`F5OEO`)** — creator of [F5OEO/tezuka_fw](https://github.com/F5OEO/tezuka_fw), the universal PlutoSDR / LibreSDR / Zynq firmware builder, Buildroot image, HDL integration, and Tezuka Web Dashboard (`Dashboard/`, `web/dashboard/`, licensed under GPL-3.0).
- **`F5OEO/tezuka_fw` Contributors** (from upstream git history):
  - `F5OEO` (Evariste Courjaud)
  - `xwings`
  - `gretel`
  - `Tom Hensel`
  - `Mario Behn` (`mbehn1976`)
  - `Alexander Voronov`
  - `Dawid SQ6EMM` (`Dawid`)
  - `DO2THX`
  - `Leonardo`
  - `pa3gsb`
  - `sv1eia`
  - `F4HSL-Yves`
  - `Vasyl Samoilov` (`vas`)
  - `Wouter van Gulik`
  - `Johan`
  - `dead9ixels`
- **Upstream `F5OEO/tezuka_fw` Community Acknowledgments**:
  - **Daniel Estévez (`EA4GPZ`) & Maia-SDR Contributors** — [Maia-SDR](https://github.com/maia-sdr/maia-sdr) (`maia-httpd` web server, FPGA DSP & waterfall UI).
  - **Gwenhael Goavec-Merou** — inspiration via [oscimp/PlutoSDR](https://github.com/oscimp/PlutoSDR).
  - **LamaBleu** — Buildroot and PlutoSDR contributions.
  - **[hz12opensource/libresdr](https://github.com/hz12opensource/libresdr)** — LibreSDR overclock and FPGA inspiration.

## DVB-T Fork Contributions (`ne0phaze/tezuka_fw`)
- **`ne0phaze` (`W7ITL`)** — creator and maintainer of this DVB-T fork:
  - Standalone full-duplex FPGA 2K DVB-T RX (`rtl/dvbt_rx_*.v`, `0x43C30000`) and TX (`rtl/dvbt_tx_*.v`, `0x43C40000`) cores with full in-fabric hardware RX/TX FEC (PRBS, RS(204,188), Forney interleaving, punctured K=7 Viterbi/convolutional coding) and 57-tap `-67.6 dB` polyphase `3×` FIR filtering.
  - Static ARM Cortex-A9 NEON RX & TX daemons (`sw/dvbt_rx_daemon.c`, `sw/dvbt_tx_daemon.c`, `sw/dvbt_tx_fec.h`, `sw/dvbt_auth.h`) with onboard CBR RTMP/UDP/TCP/WebSocket ingest, 32-byte NUL-padded SDT (`PID 0x0011`) repeater callsign injection, RBAC + Cloudflare single-port gateway, and Admin SDR Hardware Mode (Arm / Disarm raw I/Q bypass).
  - On-board `/DVB-T/` web UIs (`web/index.html`, `web/tx_standalone.html`, `web/webcam_browser.html`), local 1-slice H.264 WASM SIMD128 browser encoder (`sw/wasm_h264/`), Tezuka Dashboard DVB-T integration (`web/dashboard/`), pure-Rust cross-platform `dvbt-cam` desktop webcam app (`app/dvbt_cam_rs/`), and automated repeater color calibration toolkit (`tools/obs_color_*.ps1`).
  - One-command installer (`install.sh`), deployment scripts (`sw/deploy_to_libresdr.sh`), and bootable SD card release packager (`scripts/build_sd_release.py`).
- **`cpicoto`** — major DVB-T fork contributor:
  - Dual-port RF switching (`RX1/RX2`, `TX1/TX2`) and dual-port idle/boot mute safety.
  - **Pluto+ (`xc7z010`)** TX-only and **PlutoSky R2 (`xc7z020`)** full RX+TX FPGA bitstream targets & Vivado integration.
  - In-line FPGA RX scattered-pilot channel-estimate smoothing (`CTRL[10:9]`), 1× full-rate 3–8 MHz TX (`CAP_VER[5]`), adaptive soft-bit gain / 4-bit NEON Viterbi fallback, and live catch-up / latency telemetry.
  - Board & PL performance API (`sw/dvbt_perf.h`, `/api/perf`, `/api/perf/stream`, `scripts/fpga_util_json.py`).
  - Optional Repeater MPTS Multiplexer (`sw/dvbt_mux.h`, `sw/dvbt_si.h`, DVB SI tables, PCR clock recovery, default audio PMT ordering) and SSDP / DNS-SD LAN discovery (`sw/dvbt_ssdpd.c`).
  - Automated CI simulation workflows (`.github/workflows/ci.yml`, `scripts/ci/`), OTA test matrix, and link/latency/IQ measurement suite (`tools/`).

## Upstream Hardware, SDR & Media Libraries
- **Analog Devices, Inc.** — [analogdevicesinc/hdl](https://github.com/analogdevicesinc/hdl) (`axi_ad9361`, `util_ad9361_adc_pack` / `dac_upack`, `axi_dmac`), [libiio](https://github.com/analogdevicesinc/libiio) (`iiod`, `iio_readdev`, `iio_writedev`), and the Linux `ad9361-phy` IIO driver.
- **GNU Radio & `gr-dtv` Contributors** — ETSI EN 300 744 DVB-T reference specifications & verification baselines.
- **FFmpeg Developers** — [FFmpeg](https://ffmpeg.org/) (`ffmpeg` 6.1.2 minimal static ARM remux-only build for zero-transcode RTMP → CBR MPEG-TS ingestion).
- **`mpegts.js` / `flv.js` Contributors** — in-browser MSE MPEG-TS playback engine.
- **`minih264e` Contributors** — single-slice H.264 encoder core compiled to WASM SIMD128 (`sw/wasm_h264/`).
