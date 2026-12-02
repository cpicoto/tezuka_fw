# Engineering Architecture & Reference (`ne0phaze/tezuka_fw` — DVB-T Fork)

This document summarizes the hardware platform, FPGA/software architecture, verified RF/broadcast specifications, and key engineering constraints for the standalone DVB-T fork of `F5OEO/tezuka_fw`.

---

## 1. Hardware & Toolchain Requirements

- **SDR**: LibreSDR Rev.5 — Zynq-7020 (`XC7Z020CLG400-2`, Silicon Rev 3.1, `devmem 0xF8000530 = 0x23727093`), dual-core ARM Cortex-A9 with NEON, 1 GB DDR3 (~718 MB free), AD9363A RFIC.
- **Firmware Base**: `F5OEO/tezuka_fw` (`tezuka-v0.3.24`), Dropbear SSH (**always use `scp -O`**, no SFTP subsystem).
- **Persistent Storage on LibreSDR**:
  - `/` is ramfs (wiped on reboot).
  - `/mnt/jffs2` (~692 KB free) holds `/mnt/jffs2/autorun.sh` and auth/config persistence.
  - **`/boot` (SD card)** holds `/boot/dvbt/` (`dvbt_rx_daemon`, `dvbt_tx_daemon`, `dvbt_ssdpd`, `ffmpeg_remux`, `fpga_util.json`, web UI + WASM worker assets, SD test cards) and `/boot/system_top.bin`.
  - `./sw/deploy_to_libresdr.sh <sdr-ip> [firmware/system_top_v7.bin]` deploys and persists everything into `/boot/dvbt/` + `/mnt/jffs2/autorun.sh`.
- **Build Host**: Any x86_64 Linux host (Ubuntu 22.04/24.04) provisioned with `./scripts/setup_host.sh --with-rtl` (`gcc/g++`, `arm-linux-gnueabihf-gcc`, `verilator`, `iverilog`, `gnuradio`, `libfftw3-dev`, `libiio-utils`, `ffmpeg`, `socat`, `podman` for Emscripten WASM builds) plus **Vivado 2023.1** (~80 GB free disk) for FPGA rebuilds.
- **Desktop App (`app/dvbt_cam_rs/`)**:
  - Official Linux (`dvbt-cam-linux-x64`) and Windows (`dvbt-cam-win-x64.exe`) binaries are pure Rust with **zero external crates**, built locally via `make -C app/dvbt_cam_rs linux windows` (requiring `rustc/cargo` + `x86_64-pc-windows-gnu` + `x86_64-w64-mingw32-gcc`) or via GitHub Actions (`.github/workflows/build_dvbt_cam.yml` — `ubuntu-24.04` + `windows-latest` MSVC).

---

## 2. Current Release State (`v1.11`, FPGA v7)

### Standalone FPGA v7 Bitstreams (`firmware/system_top_v7.bin` + `firmware/system_top_v7_plutoskyr2.bin`)
- **LibreSDR Rev.5 (`firmware/system_top_v7.bin` + `firmware/fpga_util.json`)**: SHA-256 `9a1b1f01b9ce3efaa0e09e7bb6a00e30e42517a339953bf105389860de24b160` (`4,045,568` bytes).
- **PlutoSky R2 (`firmware/system_top_v7_plutoskyr2.bin` + `firmware/fpga_util_plutoskyr2.json`, PR #12)**: SHA-256 `43fc21f471762de3157e874df05feff6c7588e9182cb63a6ba9198faf2b5af49` (`2,836,864` bytes), Vivado 2023.2 (`xc7z020`, WNS `+0.100 ns`, WHS `+0.022 ns`, LUT 74%, DSP 82%, BRAM 62%); same RX (`0x00060007`) + TX (`0x0006003F`) cores, auto-detected by `install.sh` (which ships its remote script inside the upload tarball and mutes both TX ports before the boot sleep for always-on PA variants).
- **Admin SDR Hardware Mode (Arm / Disarm) & Repeater Multiplexer (`v1.11`, PRs `#10`–`#12`)**:
  - **Admin-Only Arm / Disarm (`GET/POST /api/admin/sdr_mode`)**: Exclusively visible in the **Operator** Admin panel (strictly `DVBT_ROLE_ADMIN`, blocked for non-admin & unauthenticated Cloudflare requests). Disarm unkeys TX, closes DAC DMA, pauses RTMP remux, stops `dvbt_rx_daemon`, forces `0x43C30000 = 0` & `0x43C40000 = 0` raw I/Q bypass, mutes TX once, and suspends AD9363A SPI reads so external SDR apps (e.g. OnAir) can connect directly over `iiod`. Re-Arm (and TX key-up self-healing) steps AD9361 through `3.072 MSPS` to cleanly disable any 2×/4× FIR filters, restores `6.857143 MSPS` on both RX & TX (`trx_rate_governor = nominal`, FPGA 1× `cf-ad9361-*`), restarts `dvbt_rx_daemon`, and enforces exclusive RX/TX scan-element channel pairs in `sw/iio_dma.h`.
  - **Repeater MPTS Multiplexer (`sw/dvbt_mux.h`, `sw/dvbt_si.h`, PRs `#10`–`#11`)**: Off by default; Admin-only `POST /api/mux/config` adds up to 3 extra UDP MPEG-TS services alongside Service 1 (SID 435, PMT `0x640`, V `0x641`, A `0x642`, data `0x643`), full DVB SI (PAT/PMT/SDT/NIT/EIT/TDT/TOT), PCR clock recovery, and `default_audio` PMT track ordering (`tools/ts_si_check.py`, `tools/pmt_timeline.py`, `scripts/ci/sim_all.sh`, `scripts/ci/matrix.py`, `docs/mux.md`, `docs/ci.md`).
- **Post-Route Timing & Resources (Vivado 2023.1, `xc7z020clg400-2`)**:
  - `42,513 / 53,200` LUTs (`79.91%`, `-310` LUTs vs v6 `42,823`), `52,144` FFs (`49.01%`), `87 / 140` BRAMs (`62.14%`, `-2` BRAMs vs v6 `89`), `191 / 220` DSPs (`86.82%`, `-2` DSPs vs v6 `193`), WNS **`+0.299 ns`**, WHS **`+0.033 ns`**, WPWS **`+0.264 ns`**, **`0`** failing endpoints (`0` `[Synth 8-6849]` warnings in RX/TX OOC).
  - Precomputed hierarchical PL utilization report bundled at `firmware/fpga_util.json` (12 PL blocks, digest-matched to `system_top_v7.bin`) and installed to `/boot/dvbt/fpga_util.json` for `GET /api/perf` and `/api/perf/stream`.
- **RX PL Core (`0x43C30000`, `MAGIC=0x44564254`, `CAP_VER=0x00060007`)**:
  - Full 2K QPSK OFDM demodulator + **HW RX FEC** (punctured K=7 Viterbi + Forney deinterleaver + RS(204,188) + PRBS descrambler) in PL fabric (`rtl/dvbt_rx_*.v`, `vivado/integrate_dvbt_rx.tcl`).
  - Supports RX1/RX2 RF port select, 1× / 3× FIR decimation, and **in-line scattered-pilot channel-estimate smoothing** (`CTRL[10:9]`: off / 3 / 5 / 7 taps, PR #6, upstream of both HW RX FEC and `-N` SW FEC).
- **TX PL Core (`0x43C40000`, `MAGIC=0x44565458`, `CAP_VER=0x0006003F`)**:
  - Full 2K **QPSK / 16-QAM / 64-QAM** OFDM modulator + **HW TX FEC** (PRBS + RS(204,188) + Forney + punctured K=7 conv encoder, FEC `1/2, 2/3, 3/4, 5/6, 7/8`, GI `1/32..1/4`, BW `1–8 MHz`, TX1/TX2 RF port select) + **1× full-rate 3–8 MHz TX** (`CAP_VER[5]`, `xfft` `bit_reversed_order` + `FFT_OUT_BITREV=1` 4-symbol `time_mem` pipeline, PR #7) in PL fabric (`rtl/dvbt_tx_*.v`, `vivado/integrate_dvbt_tx.tcl`).
- **Auto-Detection & Post-v1.7 Software Upgrades (PRs `#3`–`#9`)**:
  - `sw/dvbt_rx_daemon.c` stays in **HW RX FEC** by default on v6/v7 (`CAP_VER[2]`), probes `CTRL[10:9]` for FPGA pilot smoothing (`-P 1|3|5|7`, default 5), writes 1 Hz `/tmp/dvbt_rx_perf.json` telemetry with 1.5 s no-data unlock timeout, and adds adaptive soft-bit gain (`-A`), 4-bit NEON Viterbi (`-V 4`), live pre-Viterbi BER/SNR, and rate-1/2 soft-offset realignment for the optional `-N` / pre-v6 SW FEC fallback path. Scales up to `MAX_HTTP_CLIENTS=32`, `MAX_HTTP_WORKERS=48`, `listen(64)`.
  - `sw/dvbt_tx_daemon.c` stays in **HW TX FEC** by default on v6/v7 (`CAP_VER[4]`, `CAP_VER[5]` full-rate 3–8 MHz gate), dynamically scales HW TX FEC DMA blocks (`16..256` pkts, ~15 ms/block across 1–8 MHz & QPSK/16/64-QAM), adds live RTMP/browser null-packet catch-up (`-C`), fast TCP EOF unkey, `latency`/`clkref`/`session` telemetry, `GET /api/perf` + `GET /api/perf/stream` (SSE) with PL `fpga` stats, and proxies up to `64` `/rx/*` & Maia connections.
  - Measurement & bench tools added in `tools/` (`latency_probe.py`, `link_bench.py`, `pilot_ab.py`, `stream_monitor.py`, `iq_analyze.py`, and upgraded `board_test.py` with `quality` stage and `on_air` guard).
  - Windows OBS Repeater Color Calibration toolkit added in `tools/` (`obs_color_audit.ps1`, `obs_color_fix.ps1`, `obs_color_lut.ps1`, and automated `obs_color_calibrate.ps1`) with full backup/`-Revert` support: enforces explicit `Rec. 709` / `partial` range + factory DirectShow `IAMVideoProcAmp` defaults and installs GPU-accelerated `65×65×65` `.cube` `Apply LUT` filters (`0%` CPU) using monotone PCHIP inverse tone curves + gamma-encoded 3×3 color matrix (with automatic iterative LUT composition, `-Fresh` override, and auto-detection of the newest `repeater_color_cal_*.json`) neutralizing MacroSilicon **MS2109** (`VID_534D&PID_2109`, Upper `437.750 MHz`) yellow-green cast and **MS2130** (`VID_345F&PID_2130`, Lower `435.250 MHz`) black-floor washout.

### Browser & Desktop Webcam Clients
- **Browser Webcam (`web/webcam_browser.html`)**:
  - Includes a local **1-Slice H.264 WASM SIMD128 Web Worker** (`web/h264_1slice.wasm` `118 KB` + `web/h264_1slice.js` + `web/h264_1slice_worker.js`, built from `sw/wasm_h264/` with Emscripten `-O3 -msimd128 -msse2`).
  - Runs a ~15 ms silent offscreen 1-frame `probeSingleFrameSlices()` check on page load/start so `Auto` mode jumps immediately to WASM on Chrome/Chromium Linux (`<2 s` latency, `1` slice/frame, zero OpenH264 multi-slice banding).
- **Official Rust Desktop App (`app/dvbt_cam_rs/`, `v1.10+`, Linux x64 + Windows x64)**:
  - Replaced legacy C++20/WebKit2GTK & WebView2 binaries with a zero-crate Rust daemon (`~4 MiB` RSS, `0` idle wakeups, gzip-compressed embedded UI always served from binary unless `DVBT_CAM_WEB_DIR` is set) opening GPU-accelerated Chrome/Chromium/Edge/Brave `--app=` windows with pre-granted loopback camera permission in `Default/Preferences`.
  - Direct GPU `getUserMedia` idle preview (`1920×1080 @ 30 fps`, `0%` FFmpeg CPU, kept alive after Stop TX), lock-gated RX monitor, non-destructive V4L2 `VIDIOC_TRY_FMT` limited-range (`16–235`) detection + `-color_range tv` input flag, `-filter_complex_threads 2` (**7.7×** lower TX FFmpeg CPU: `345% → 43%` of 1 core, `97 → 33` threads), pure-COM Windows `IKsControl` + `IAMCameraControl` + `IAMVideoProcAmp` OBSBOT XU/PTZ controls, and 1-click **Export Debug** + **Log Dir** with preview vs RX color snapshots and `ffprobe` VUI probe.
  - **Multi-Source TX & Repeater Auto-Calibration (`v1.10`)**: Supports **USB Webcam**, **Slideshow Folder** (mixed images & video clips, `2/5/7/10s` + full clip, native OS folder picker), **Screen / Window Share** (`getDisplayMedia()` + Web Worker 30 fps keep-alive feeder with same-socket HTTP routing in `server.rs`) with shared **Webcam PiP** (`Off`, 5 positions, 3 sizes, Swap), 7 synced **Broadcast Test Cards** via unified **Pause / Release Cam**, and 1-click **Auto Calibrate (435.25 → 437.75)** with an overlay-safe 65-patch BT.709 card (`#000000` outer overlay bands, optical Lower/Upper stage tags) + **Export Cal Bundle (.zip)** packaging the JSON, embedded `obs_color_calibrate.ps1`, and Windows `.bat` launchers.
  - RX Monitor Pop-Out (`?popout=rx`) in both `web/webcam.html` and `web/webcam_browser.html` hides inline RX card, resizes & centers Local Webcam preview (`minmax(0, 760px)`) above controls until closed, and gates optical `getImageData()` GPU readbacks to when overlay/ping is enabled to prevent latency spikes.

### Verified Live Load-Test Benchmarks (`v1.7`)
- Tested live on 1255 MHz (`4.524 Mbps` RX) with live 435.25 MHz TX running concurrently:
  - **v1.6 (ARM NEON) → v1.7 (FPGA v6 HW FEC)** on Cloudflare (1–6 viewers): ARM CPU **`92.7–104.8%` → `4.8–10.5%`** (**10×–19.3× reduction**), RSS `7.57 MB → 4.5 MB`, poll p95 `57–139 ms → 33–38 ms`, `0` RF/sync/CC errors.
  - **32-Viewer Ramp (`20 → 25 → 32`)**:
    - **LAN HTTP (`:8088`)**: `32/32` viewers = **`144.6 Mbps`** (`4.518 Mbps`/viewer, `65.5%` CPU, `5.64 MB` RSS, `0` sync/CC/RF errors).
    - **Cloudflare HTTPS**: `32/32` viewers = **`139.2 Mbps`** (`4.349 Mbps`/viewer, **`47.0%` CPU**, `5.64 MB` RSS, `0` sync/CC/ring/RF errors).
    - **LAN HTTPS (`:8489`)**: Software ChaCha20 TLS in `socat` on Cortex-A9 saturates at **~80–86 Mbps (~17–19 full-rate local HTTPS viewers)**.
  - Total verified across FPGA v6 runs: `1,277,779` live RF TS packets (`0` bad RS packets) and `10.91M` healthy viewer TS packets on LAN HTTP & Cloudflare (`0` sync losses, `0` CC errors).

---

## 3. Verified RF & Broadcast Specifications

### Channel A — Mountain Repeater Output (RX)
- **Frequency / BW**: `1255.000 MHz`, **6 MHz BW** (`6.857143 MSPS`)
- **Modulation**: `2K`, `QPSK`, **`FEC 1/2`**, `GI 1/32` (`Ng=64`, `Nsym=2112`, `4.524 Mbps` net TS)
- **Service**: Program `1255`, `1920x1080 @ 29.97 fps` H.264/AVC + `192 kbps` MP2

### Channel B — Mountain Repeater Input (TX & Local RX Self-Test)
- **Frequency / BW**: `435.250 MHz`, **2 MHz BW** (`2.285714 MSPS` baseband, exact `1/3` of `6.857143 MSPS`)
- **Modulation**: `2K`, `QPSK`, **`FEC 2/3`**, `GI 1/32` (`2.011 Mbps` net RF TS mux)
- **Station Callsign**: Configured via Operator / `/boot/dvbt/tx_callsign.txt` (Service ID `435`, PMT `0x0640`, Video `0x0641`, Audio `0x0642`)
- **Strict Repeater IRD Compatibility Requirements (Never Regress)**:
  1. **Active payload bitrate**: Combined Video + Audio **strictly ≤ 1.50 Mbps** (remainder NULL `0x1FFF` padding).
  2. **Frame rate**: Strictly `29.97 fps` (`30000/1001` NTSC CFR) with `h264_metadata=tick_rate=60000/1001:fixed_frame_rate_flag=1`, `nal-hrd=cbr`, `pic-struct=1`, `aud=1`, Constrained Baseline `level 4.0`.
  3. **Single-slice H.264**: **`slices=1:sliced-threads=0`** (**NO** `-tune zerolatency`!).
  4. **SDT (`PID 0x0011`)**: Must use **32-byte NUL-padded** `service_provider` and `service_name` strings (`CALLSIGN\x00...`).

---

## 4. Critical Engineering Pitfalls Already Solved (Do Not Regress!)

1. **AD9363A Shared BBPLL Clock**: Keep `sampling_frequency` permanently locked at `6.857143 MSPS` in duplex mode. TX 2 MHz uses a 65 dB Kaiser 3× upsampler (`68.2 dB` shoulder); RX uses a 33-tap Kaiser 3× FIR decimator.
2. **Multi-Slice Banding on Repeater IRD**: Never use `ffmpeg -tune zerolatency` (enables `sliced-threads=1`). On Chrome/Chromium Linux WebCodecs (OpenH264 emits multi-slice frames), keep the `probeSingleFrameSlices()` pre-probe + local WASM SIMD128 1-slice worker in `web/webcam_browser.html`.
3. **Glitched `ÿ` (`0xFF`) in Repeater Service Name**: Always keep 32-byte NUL-padded SDT (`PID 0x0011`).
4. **TX Underruns (`Pilot coherence lost`)**: Never pass `-re` to TX `ffmpeg`; the SDR DAC/DMA paces the pipeline. For 16-QAM/64-QAM PC streaming, keep `buffer_size=524288` on UDP and `16..256` pkt dynamic HW TX FEC DMA blocks.
5. **RX Pop-Out Latency Spikes**: Never run continuous `ctx.getImageData()` GPU readbacks when TX optical overlay/ping is off, and disable hidden status/DOM polling inside `?popout=rx`.
6. **ARM Cortex-A9 NEON Viterbi (fallback path)**: Keep the zero-load `veorq_u8` inner butterfly in `sw/dvbt_rx_daemon.c` (LUTs stall A9's single load/store pipe).
7. **AD9363A TX Powerup Ordering**: Always mute to `-89 dB`, power up `altvoltage1 powerdown 0` **first**, then write target `hardwaregain` and read back to confirm.
8. **Browser `mpegts.js` Worker URL**: Blob workers require an absolute URL (`window.location.origin + '/stream.ts'`).
9. **Deploy Script Sysfs Permissions**: Guard `/sys/bus/iio/.../out_voltage1_hardwaregain` writes with `[ -w ... ]` in `sw/deploy_to_libresdr.sh`.
10. **Linux V4L2 Limited-Range MJPEG & FFmpeg `-filter_complex_threads`**: Many UVC webcams (e.g. OBSBOT Tiny SE) report `V4L2_COLORSPACE_SRGB (8)` + `quant=0 (DEFAULT)` which the Linux kernel maps to limited TV range (`16–235`); always pass `-color_range tv` **before** `-f v4l2` (not `setparams` after decode) and always pass **`-filter_complex_threads 2`** alongside `-filter_threads 2` so FFmpeg doesn't spawn `24×N` threads on high-core CPUs during `filter_complex`.
11. **Standalone `dvbt-cam` Embedded UI Precedence**: Always serve embedded `assets/webcam.html.gz` unless `DVBT_CAM_WEB_DIR` is explicitly set (prevents loading stale `../web/webcam.html` when launched from a sibling directory), and pre-grant loopback camera permission in Chromium `Default/Preferences` instead of `--use-fake-ui-for-media-stream`.

---

## 5. Known Open Items / Next Candidates (`v1.11`)

1. **Optional End-to-End Frame-Drop Telemetry in `sim/load_sim.py`**:
   - Add H.264 PES `PTS` cadence-gap tracking (`ΔPTS > 1.5 × 3003`) and `/api/tx/status` (`underruns`/`ring.drops`) polling (plus optional Playwright `video.getVideoPlaybackQuality().droppedVideoFrames`) if glass-to-glass frame-drop benchmarking is requested.
2. **Optional macOS `dvbt-cam-rs` Target**:
   - Add `#[cfg(target_os = "macos")]` AVFoundation capture + VideoToolbox hardware encoding + Chrome/Safari `--app=` window to `app/dvbt_cam_rs/` if macOS support is needed.
