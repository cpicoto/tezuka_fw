# Changelog — ne0phaze/tezuka_fw (DVB-T Fork)

All notable changes to the **Tezuka DVB-T fork of `F5OEO/tezuka_fw`** and companion tools are documented in this file.

---

## [Unreleased]

### RX MER telemetry in the FPGA (`rtl/pilot_eq.v`, `rtl/dvbt_rx_core.v`, `rtl/dvbt_rx_axi.v`, `sw/dvbt_rx_daemon.c`)
- The equalizer measures the modulation error ratio of the received QPSK carriers: three sums over 64 OFDM symbols at RX `0x30`..`0x38`, a reading counter at `0x3C`, and `CAP_VER` bit 3 (RX `CAP_VER` `0x0006000F`). Decision-directed and divider-free: `MER = ZH^2 / (2 ZZ HH - ZH^2)`, so the pilot boost and FFT scaling cancel; carriers count in proportion to their channel power, as the CSI-weighted soft bits do.
- `dvbt_rx_daemon` reports it as `mer_db` in `/api/status` (`fpga.mer` = supported), in both FEC modes. In HW-FEC mode it is the only signal-quality figure: `pre_vit_ber` and `snr_est_db` need the software Viterbi.
- Verified in simulation (`tb_full_pl`, `tb_dvbt_rx_axi`): on the TX core's own output with white noise it agrees with `tools/iq_analyze.py` (lin1 estimator) within 0.3 dB from 8 to 28 dB SNR, and on a B210 recording of a PlutoSky R2 at 2 MHz it reads 12.01 dB against the analyzer's 11.98 dB. About six more DSP slices; not yet built with Vivado or run on hardware.
- `install.sh` treats RX `CAP_VER` `0x0006000F` as the current v7 bitstream.
- `tb_dvbt_rx_axi` takes the capture start sample as its 2nd argument and checks the MER registers; `tb_full_pl` prints each reading.

---

## [v1.11] — 2026-12-02

### Admin SDR Hardware Mode (Arm / Disarm for External SDR Apps) & AD9363A Clock Restore (`sw/dvbt_tx_daemon.c`, `sw/dvbt_rx_daemon.c`, `sw/iio_dma.h`, `web/dashboard/pages2.jsx`)
- **Admin-Only Arm / Disarm Control**: Added `GET`/`POST /api/admin/sdr_mode` (strictly `DVBT_ROLE_ADMIN`, blocked for non-admin and unauthenticated Cloudflare/internet requests, audited in Access Log) and an Admin-only **SDR Hardware Mode (DVB-T / External SDR)** card inside the **Operator** Admin panel.
- **Disarm (External SDR / Raw I/Q Bypass)**: Cleanly unkeys TX, closes DAC DMA, pauses RTMP remux, stops `dvbt_rx_daemon`, forces FPGA RX (`0x43C30000`) and TX (`0x43C40000`) cores to raw I/Q bypass (`0`), mutes TX once, and suspends all AD9363A SPI/sysfs traffic so external SDR apps (such as OnAir) can connect directly over `iiod`.
- **Bulletproof AD9363A Clock & FIR Restore on Re-Arm / Key-Up**: Steps through `3.072 MSPS` before disabling all AD9361 FIR filters (`in_out_voltage_filter_fir_en`, `in_voltage_filter_fir_en`, `out_voltage_filter_fir_en`), restores both RX and TX sample clocks (`6.857143 MSPS`) + `trx_rate_governor = nominal` + FPGA 1× `cf-ad9361-dds-core-lpc` / `cf-ad9361-lpc` rates, and ensures exclusive RX/TX IIO scan-element channel pairs in `sw/iio_dma.h`. Live RX/TX sample rate and FIR status are displayed in the Admin card.

### PlutoSky R2 support (`install.sh`, `scripts/build_bitstream.sh`, `firmware/system_top_v7_plutoskyr2.bin`)
- `BOARD=plutoskyr2 scripts/build_bitstream.sh`: the FPGA v7 DVB-T RX + TX cores on the PlutoSky R2 (xc7z020, AD9361), DVB-S2 modulator disabled as on the LibreSDR. Vivado 2023.2, maia-sdr ba62a78: timing met (WNS +0.100 ns, WHS +0.022 ns), LUT 74 %, DSP 82 %, BRAM 62 %. The upstream ADF4001 10 MHz reference controller is unchanged (locks, falls back to the free-running VCTCXO when the reference is removed, re-locks).
- `install.sh` detects the board and installs its bitstream and `fpga_util_plutoskyr2.json` with the full DVB-T daemon/UI set. The boot hook and the live restart now mute **both** TX ports, the hook as soon as it runs rather than after its 8 s delay (always-on PA boards).
- `install.sh` ships its board-side script inside the upload tarball: as the SSH command it had reached 8.9 KB, next to Dropbear's 9000-byte `MAX_CMD_LEN`, past which the board drops the connection.
- The `*Pluto*` TX-only checks no longer catch "PlutoSky Rev.2" (in `install.sh`, `deploy_to_libresdr.sh`, `build_sd_release.py`, and `dvbt_tx_daemon.c`), so its RX daemon and RX bypass work cleanly. `firmware/*.json` keep LF endings in a Windows checkout (the CRLF copy failed `sha256sum -c`).

### Over-the-air test matrix (`scripts/ci/matrix.py`, `scripts/ci/matrix.json`, `docs/ci.md`)
- Every TX mode against every RX mode on the bench equipment, one cell at a time behind the bench idle gate. The cells:
  - the DVB-T grid (2 / 6 MHz x QPSK / 16 / 64-QAM x FEC 1/2, 2/3, Pluto+ and LibreSDR): QPSK as links into the LibreSDR's HW-FEC receiver, QAM as transmitter checks;
  - receive-mode, FM ATV and RC832 FPV cells;
  - pending HiDes / Icom / B210 cells.
- RF safety:
  - an air watch stops a cell when another transmitter keys or telemetry is lost, and mutes a wrong-port / wrong-frequency key-up;
  - an RF inhibit around cancelled keying;
  - a direct AD9363 mute after a forced kill;
  - an attenuation ladder above -30 dB only with `--allow bench_power`;
  - FM ATV carriers refused outside the amateur bands.
- `board_test.py`: `--bw` / `--fec`, a packet floor from the transmitter's mux rate, the RX lock time, a bandwidth-aware symbol check.
- New tools: `tools/make_test_pattern.py` (a test card muxed at the channel rate, with the transmission settings on screen) and `tools/b210_capture.py`.
- Bench verification: LibreSDR QPSK 2 / 6 MHz clean at -30 dB and repeater mux verified on air with 26/26 TR 101 290 checks.

### Repeater multiplexer: extra services and full DVB SI (`sw/dvbt_mux.h`, `sw/dvbt_si.h`, `dvbt_tx_daemon`)
- **Mux mode** (off by default; `POST /api/mux/config {"enabled":true}`): the main input stays service 1 (SID 435, PMT 0x640, V 0x641, A 0x642, data 0x643: today's layout), and up to three more MPEG-TS programs over UDP (default `:5002`) become services 2..4, e.g. the repeater PC's spectrum-analyzer screen + IAX audio (`tools/repeater_feed.ps1`). One service per source clock.
- Tables: PAT, PMTs (with ISO 639 per audio and the WW7T entry), SDT (32-byte NUL-padded names, running_status), NIT (terrestrial delivery descriptor, service list, EACEM LCN), EIT p/f, TDT / TOT (once the clock is set), and the WW7T `0xFD` mux directory on 0x643 naming the default service / video / audio PIDs.
- PCR clock recovery per source (rate from per-block minimum delay, PLL-steered output clock), PCR-only packets when PCRs are > 30 ms apart, PMT sent before a new stream map's packets, CC regenerated, per-source rate caps (service 1 never capped), input continuity errors counted. RTMP / browser remuxers run VBR in mux mode.
- `default_audio` steers receivers: the default service's chosen track is listed first in its PMT (new version on change), and receivers such as the HiDes IT9070 IRDs, which play the first audio listed, switch within ~1 s without losing lock. `tools/pmt_timeline.py` shows each PMT version of a capture; `sim_mux.sh` checks the switching.
- `GET /api/mux/status`, `GET/POST /api/mux/config`, `/api/tx/status` `mux_enabled`. Tools: `sim/tb_mux.c`, `tools/ts_si_check.py` (TR 101 290 checks), `tools/repeater_feed.ps1`. Docs: `docs/mux.md`.
- Offline 10 min (sources at -40 / +60 ppm, 3 ms jitter): 22/22 checks, PCR accuracy ~110 ns, both services decode with 0 errors. On air, Pluto+ TX2 -> LibreSDR RX2, 906 MHz 6 MHz QPSK 1/2: 4.52 Mbit/s received, 0 CRC / continuity errors, both services, NIT, LCN and directory decoded; service 2 turns "not running" when its sender stops. With mux mode off, `board_test` TX2 23/23 as before.

---

## [v1.10] — 2026-11-30

### Desktop App Multi-Source TX, Broadcast Test Cards & Automated Repeater Color Calibration (`app/dvbt_cam_rs/`, `web/webcam.html`, `tools/obs_color_calibrate.ps1`)
- **Lock-Gated RX Live Monitor**:
  - Eliminated continuous background RX reconnect polling when the repeater is idle; `dvbt-cam` now connects to `/proxy/rx/stream.ts` only while SDR RX reports an active lock (`fpga.gi_locked && ts_locked`) and tears down cleanly to standby on unlock.
- **Broadcast No-Signal / Off-Air Test Cards & Unified Pause/Release Cam**:
  - Added a 7-card selector synced across RX standby, TX output, and Pop-Out RX windows: **Studio Dark**, **USA SMPTE Bars**, **USA 1950s Off-Air**, **UK BBC Test Card F**, **UK IBA Colour Bars**, **UK/EU PM5544 Circle**, and **Color & Contrast Calibration** (clean full-frame cards with no redundant center text).
  - Combined Pause Cam and Release Cam into a single **Pause / Release Cam** ↔ **Resume Cam** toggle that releases the USB webcam and transmits whichever test card was last selected (hot-swappable live on air at strict `30000/1001` CFR without dropping TX).
- **Slideshow Folder & Screen / Window Share with Webcam PiP**:
  - **Slideshow Folder**: Point TX/preview to any local folder (native OS folder picker on Linux & Windows) of mixed images and video clips with `2s` / `5s` / `7s` / `10s` durations + full video clip playback at strict `30000/1001` CFR.
  - **Screen / Window Share**: Native OS screen or window picker (`getDisplayMedia()`) streamed over an unthrottled Web Worker 30 fps HTTP/1.1 Keep-Alive pipe (immune to Wayland/DXGI black windows and background-tab throttling, with safe same-socket HTTP routing in `server.rs`).
  - **Webcam PiP**: Overlay live USB webcam PiP on Slideshow or Screen Share (`Off`, 5 positions, `Small 20%` / `Medium 28%` / `Large 38%`, plus **Swap** to put Webcam full-screen with source in PiP).
- **Automated Repeater Color & Contrast Calibration (`Auto Calibrate 435.25 → 437.75`)**:
  - Overlay-safe 65-patch BT.709 calibration card framed strictly inside `x=44..1556, y=108..768` with solid `#000000` outer bands clearing top repeater clocks and bottom station banners.
  - One-click **Auto Calibrate (435.25 → 437.75)** keys TX on `435.250 MHz` (Lower MS2130) with an optical stage tag, waits until the tagged calibration card appears steadily on RX, switches to `437.750 MHz` (Upper MS2109), waits for the repeater switchover (rejecting stale Lower frames), captures both 65-patch profiles, automatically stops & mutes TX, and unlocks **Export Cal Bundle (.zip)**.
  - **Self-contained `.zip` Calibration Bundle**: Exports `repeater_color_cal_YYYYMMDD_HHMMSS.zip` directly to Log Dir containing the calibration JSON, embedded `tools/obs_color_calibrate.ps1`, ready-to-click Windows `.bat` launchers (`DryRun`, `Apply`, `Fresh`, `Revert`), and `README.txt`.
  - **New `tools/obs_color_calibrate.ps1`**: Auto-detects the latest calibration JSON (no `-JsonPath` required), solves per-channel monotone PCHIP inverse tone curves + neutral-preserving gamma-encoded 3×3 color matrix (eliminating linear-light pastel wash-out), writes **`65×65×65`** GPU `.cube` 3D LUTs (`0%` CPU in OBS), automatically composes refinements onto active LUTs (`L_new = L_delta(L_old)`, with `-Fresh` override), and backs up both the OBS scene JSON and prior `.cube` files for 1-command `-Revert`.
- SDR firmware remains **FPGA v7 (`system_top_v7.bin` + `fpga_util.json`)**, packaged as `tezuka-libre-dvbt-v1.10.zip` alongside `dvbt-cam-linux-x64` (`~869 KB`) and `dvbt-cam-win-x64.exe` (`~812 KB`, Windows inbox DLLs only).

---

## [v1.9] — 2026-11-29

### Official Cross-Platform Rust Desktop App (`app/dvbt_cam_rs/` — Linux x64 & Windows x64)
- Replaced the legacy GTK3/WebKit2GTK & WebView2 C++20 desktop binaries with a **zero-crate pure-Rust** standalone app (`dvbt-cam-linux-x64` `~739 KB`, `dvbt-cam-win-x64.exe` `~681 KB`):
  - **Tiny footprint**: `~2.7–4.5 MiB` daemon RSS, `0` idle wakeups (`poll(-1)` + self-pipe on Linux; blocking `accept()` with loopback wake on Windows), gzip-compressed embedded UI assets (in-process `tiny_gunzip`), and bounded 8-worker HTTP pool.
  - **GPU-accelerated frameless desktop window (`native_window.rs`)**: launches isolated Chrome/Chromium/Edge/Brave `--app=` windows (no WebKit2GTK software rendering bottleneck, no `WebView2Loader.dll` or VC++ Redistributable needed). Pre-grants local loopback camera permission cleanly in `Default/Preferences` (zero unsupported-flag warning bar, zero permission popup). Closing the window tears down FFmpeg, mutes SDR TX, and stows OBSBOT cameras automatically.
  - **Direct GPU `getUserMedia` idle preview (`web/webcam.html`)**: `1920×1080 @ 30 fps` hardware-composited local webcam preview with `0%` FFmpeg CPU; stopping TX seamlessly restores local preview without killing the camera view.
  - **Accurate V4L2 TV-range colorimetry & 7.7× lower TX CPU (`engine.rs`)**:
    - Non-destructive `VIDIOC_TRY_FMT` / `VIDIOC_G_FMT` probe detects Linux V4L2 limited-range (`16–235`) MJPEG webcams (e.g. OBSBOT Tiny SE reporting `V4L2_COLORSPACE_SRGB` + `DEFAULT` quantization) and passes `-color_range tv` before `-f v4l2`, restoring crisp `0–255` preview range matching `getUserMedia` 1:1 and eliminating double-squashed TX H.264 levels.
    - Added **`-filter_complex_threads 2`** alongside `-filter_threads 2` and `-threads 2`, cutting live 1080p NVENC TX FFmpeg CPU **7.7×** (`345%` → `43%` of one core, `97` → `33` threads, `-117 MiB` RSS) while keeping native `1920×1080 @ 30 fps` capture and `960×540` live-TX preview.
  - **Full Windows x64 DirectShow & pure-COM OBSBOT/UVC backend (`cam_ctrl.rs`, `engine.rs`)**:
    - Imports **only** standard Windows inbox DLLs (`KERNEL32`, `msvcrt`, `ntdll`, `ole32`, `OLEAUT32`, `WS2_32`), runs as a clean Windows GUI executable (`CREATE_NO_WINDOW` on child tools), resolves `ffmpeg.exe`/`ffprobe.exe` next to the `.exe` first then `PATH`, and implements raw COM `IKsControl` + `IAMCameraControl` + `IAMVideoProcAmp` for full OBSBOT XU + UVC PTZ/Zoom/WB/Exposure/Focus + VISCA-over-IP.
    - Verified live on Windows 10/11 DirectShow (`1920×1080 @ 30 fps`, `124 ms` keyup, `0` underruns/clips/drops) and Linux (`NVENC` `133 ms` keyup, `0` underruns/clips/drops).
  - **1-Click Debug Export & Color Comparison (`web/webcam.html`, `engine.rs`)**:
    - Added header **Export Debug** and **Log Dir** buttons that save a single clean JSON directly to the chosen folder (or `~/Downloads`) with no off-screen OS file dialogs or duplicate downloads, embedding preview vs repeater RX color snapshots, RGB/luma histograms, process CPU/RSS metrics, and live `ffprobe` VUI stream metadata.
- Updated `.github/workflows/build_dvbt_cam.yml` to build both Linux (`ubuntu-24.04`) and Windows (`windows-latest` MSVC) Rust binaries cleanly with zero external crate downloads.
- SDR firmware remains unchanged from **FPGA v7 (`v1.8`)** (`system_top_v7.bin` + `fpga_util.json`, packaged as `tezuka-libre-dvbt-v1.9.zip`).

---

## [v1.8] — 2026-11-29

### FPGA v7 Bitstream (`firmware/system_top_v7.bin` + `firmware/fpga_util.json`)
- Combined Vivado 2023.1 (`xc7z020clg400-2`) build unifying FPGA v6 Hardware RX + TX FEC with RX scattered-pilot smoothing (`CTRL[10:9]`) and TX 1× full-rate 3–8 MHz output (`CAP_VER = 0x0006003F`, `xfft` `bit_reversed_order`, `FFT_OUT_BITREV=1` 4-symbol pipeline).
- **SHA-256**: `9a1b1f01b9ce3efaa0e09e7bb6a00e30e42517a339953bf105389860de24b160` (`4,045,568` bytes).
- **Post-Route Timing & Resources (smaller & faster than v6, `0` `[Synth 8-6849]` warnings)**:
  - `42,513 / 53,200` LUTs (`79.91%`, `-310` LUTs vs v6), `52,144` FFs (`49.01%`), `87 / 140` BRAMs (`62.14%`, `-2` BRAMs vs v6), `191 / 220` DSPs (`86.82%`, `-2` DSPs vs v6).
  - **WNS `+0.299 ns`**, **WHS `+0.033 ns`**, **WPWS `+0.264 ns`**, **`0`** failing endpoints.
- Added precomputed `firmware/fpga_util.json` (12 PL blocks, generated from hierarchical post-route utilization via `scripts/fpga_util_json.py`) and updated `firmware/install_release.sh`, `sw/deploy_to_libresdr.sh`, `scripts/build_sd_release.py`, `firmware/bin/*_arm`, and `firmware/SHA256SUMS.txt`.

### Board performance API ("Task Manager") (`sw/dvbt_perf.h`, `dvbt_tx_daemon`, `dvbt_rx_daemon`)
- `GET /api/perf` (latest sample or `?history=N`) and `GET /api/perf/stream` (Server-Sent Events, 1 Hz, up to 120 s of history first) on `:8089`: CPU total / per core / split, load, memory, network per interface, Zynq temperature, per-process CPU and memory of the DVB-T processes, the receiver and transmitter pipelines, and an optional `fpga` block (TX / RX DMA rates and busy share, TX FIFO, TX underflows, RX DMA ring fill, ADC DMA overflows, XADC temperature / VCCINT / VCCAUX, bitstream utilisation, and one `blocks` row per PL block with runtime counters and its share of the device).
- The receiver writes its stats to `/tmp/dvbt_rx_perf.json` (tmpfs only: nothing on the SD card or flash; works with access control on) at least once a second from a 1 Hz housekeeping thread, in software and hardware-FEC mode. After 1.5 s without decoded data it reports `ts_locked: false` and zero rates (`/api/status` too: it used to stay "locked" with the last values).
- Utilisation from `scripts/fpga_util_json.py` (placed report; `--hier` with `scripts/fpga_util_hier.tcl` for the per-block shares) -> `/boot/dvbt/fpga_util.json`, validated against `/boot/system_top.bin` size and cached SHA-256 digest.
- Cost: about 1 % of one core. Checked on a LibreSDR v1.7 image receiving 6 MHz with HW FEC: all fields present in `/api/perf` and in the SSE events; pausing the RX daemon for 0.12 s filled the RX ring (36096 / 36096 bytes) and `overflows` went 0 -> 1.

### 6 MHz (3..8 MHz) DVB-T transmit in the FPGA (`rtl/dvbt_tx_core.v`, `vivado/integrate_dvbt_tx.tcl`, `dvbt_tx_daemon`)
- Until now only 1..2 MHz could be transmitted: at 3..8 MHz the TX core runs at 1x (one `iq_clk` per output sample, no 3x interpolation), and the 2K IFFT pipeline was too shallow for it. Every 6 MHz key-up underran and auto-muted within 0.3 s on both boards ("Auto-muted: sustained FPGA TX underruns").
- Cause: the natural-order xfft holds a symbol for ~2 x 2048 cycles (load, then a bit-reverse pass), and the core let only 3 symbols into IFFT + readout, about one short at 1x. The Verilator testbenches modelled the IFFT with zero latency, so they never showed it.
- Fix: the xfft outputs bit-reversed order and the core writes each sample to its bit-reversed `time_mem` address (`FFT_OUT_BITREV=1`; ~2048 cycles less latency, and the IP's reorder memory is gone), and the pipeline allows 4 symbols, one per `time_mem` bank, so no bank can be overwritten. 1..2 MHz output is unchanged.
- TX `CAP_VER` bit 5 = 1x full rate (0x0006003F, or 0x0005002F with `ENABLE_HW_FEC=0`); `/api/tx/status` `fpga.full_rate` and `fpga.hw_fec`. On an older bitstream the daemon refuses 3..8 MHz with "this FPGA bitstream cannot transmit N MHz" instead of keying and auto-muting. HW TX FEC is now detected only on v6, so a v5 image is never mistaken for one.
- Pluto+ (xc7z010) builds with `ENABLE_HW_FEC=0`: no room for the HW TX FEC (DSP 96 %); the daemon keeps its software FEC there. `build_bitstream.sh` also strips an old-style `if/elseif` hook completely (it left an orphan `elseif` that broke the Pluto+ build).
- New `sim/tb_tx_rate.cpp` (continuous symbols, IFFT latency model) and `sim/run_tx_verify.sh` (all TX testbenches with HW FEC on and off, end-to-end decode at 3x and 1x, rate matrix): no underruns at 1x for every guard interval; 548 / 548 packets, BER 0 at both rates.
- On air at 906 MHz (TX2 -> RX2, in-room antennas): LibreSDR v1.7 image with this change: 6 MHz QPSK 1/2 and 2/3 clean to -65 dB on its own TX2 -> RX2 with HW TX + RX FEC, 0 underflows, ~6 % board CPU. Pluto+ (ENABLE_HW_FEC=0): 6 MHz QPSK 1/2 measured by a B210 at 13.5 dB MER, 0 underruns; QPSK / 16-QAM / 64-QAM `board_test` 23/23 each. Timing: LibreSDR WNS +0.165 / WHS +0.025 ns, Pluto+ WNS +0.093 / WHS +0.016 ns.

### Receiver: scattered-pilot channel-estimate smoothing in the FPGA (`pilot_eq.v`)
- In-line FIR smoothing of the scattered-pilot channel estimate across frequency, selected by RX CTRL[10:9] (v1.7 layout; CTRL[8:6] are the HW FEC bits): off, [1 2 1]/4, [1 2 2 2 1]/8 or [1 2 3 4 3 2 1]/16 (3/5/7 taps). No extra cycles, no extra BRAM; bit-identical output when off. Software detects support by reading CTRL[10:9] back.
- `tb_dvbt_rx_axi` checks the readback; `tb_full_pl` takes the setting as its 8th argument.
- Built and timing-clean on the v5 LibreSDR image with Vivado 2023.2 (WNS +0.264 ns, WHS +0.018 ns, 0 failing endpoints; 82.9 % LUT, 193/220 DSP).
- Bench: bad packets at the edge of the link 7.8 % -> 0.9 % (lock losses 20 -> 2); LibreSDR TX2 -> RX2 self-loop stays clean 3 dB further down (-78 vs -75 dB). Verilator on real near-threshold captures: uncorrectable packets 52 -> 5 and 47 -> 9.
- Software switch (`-P`, `pilot_smooth`) is in `dvbt_rx_daemon`.

### Measurement and test tools
- `tools/latency_probe.py`: end-to-end TS latency with one clock (TCP / UDP / RTMP, `--burst-s` for an OBS-like start-up burst), key-up and unkey times.
- `tools/link_bench.py`: link threshold from the receiver's own counters; `tools/pilot_ab.py`: paired A/B of receiver settings at fixed TX levels (`--configs` for whole configurations); `tools/stream_monitor.py`: read-only monitor of a TX board and an RX board on a repeater output; `tools/iq_analyze.py`: raw IQ capture and offline MER / CFO / clock / spectrum analysis.
- `board_test.py`: `quality` stage (decode errors, lock, latency, key-up / unkey gate), `--modulation` in every keyed stage, guard interval 1/32 on the transmitter (the receiver side already used it), restores the operator's full TX settings afterwards, and refuses to key while the transmitter is on air.
- `scripts/build_sd_release.py --ramdisk src dst` refreshes a running card's ramdisk; `install_ssdp.sh` hook no longer starts a second `dvbt_ssdpd`.
- `docs/perf_baseline.md`: reference latency and link-threshold results; `docs/vivado_integration.md`: Windows rebuild notes.

### Transmitter: live catch-up, fast unkey, latency / reference / per-transmission status (`dvbt_tx_daemon`)
- Live catch-up for the local RTMP / browser remuxers: null packets are shed only while more than `catchup_ms` is queued (`-C`, default 50 ms, `0` = off; backpressure at twice that), so an OBS start-up burst no longer becomes permanent delay. External TCP keeps lossless backpressure.
- Fast unkey: RF mutes as soon as a TCP source (including the RTMP remuxer) closes and the queue drains; the idle timer (`-U`, default 2 s) stays for UDP and stalls. `unkey_reason` tells `eof`, `idle`, `stop`, `inhibit`, `restart`, `dma_error` or `underrun`.
- `/api/tx/status` adds `latency` (queue, key-up / unkey times, payload share, catch-up drops), `clkref` (LibreSDR 10 MHz reference: source, present, locked, oscillator DAC) and `session` (the current or last transmission: duration, settings, ingest and FPGA counters, kept after unkey). TX page: "10 MHz Reference" and "Last Transmission" rows; RX page: "Low latency" player toggle (0.35 s instead of 0.9 s of buffer).
- Bench, LibreSDR TX2 -> RX2 (2 MHz QPSK 2/3): RTMP with a 1.5 s OBS-like start-up burst ~1.27 s permanent extra delay -> 40 ms queue; unkey after the RTMP / TCP source closes 2.0-2.9 s -> 0.10-0.21 s; TCP TS latency median 109 ms, key-up 0.14 s. Verified on air through an ATV repeater with OBS and `dvbt-cam`.

### Receiver: adaptive soft-bit gain, 4-bit Viterbi, live BER / SNR (`dvbt_rx_daemon`)
- Adaptive soft-bit gain ahead of the Viterbi (`-A`, `soft_target`, default 140): scales the FPGA's soft bits so their mean magnitude sits where the quantised Viterbi works best.
- 4-bit soft-decision Viterbi (`-V 4`, default; NEON, same CPU as the 3-bit one, ~5.6 Mbit/s per A9 core).
- Live pre-Viterbi BER (`pre_vit_ber`, from re-encoding the decoded bits) and the QPSK Es/N0 that gives it (`snr_est_db`) in `/api/status`, reported while the TS is locked. The estimate runs on 1 decoded chunk in 8 (`-E`, `-E 1` = every chunk): on the A9 its scalar loop cost a third of a core at 4.9 Mbit/s when run on every chunk.
- `/api/status` `cpu`: process CPU and per-stage shares (% of one core) and `ber_every`.
- `-P` / `pilot_smooth`: switches the FPGA pilot smoothing when the bitstream has it (detected by CTRL[10:9] (v1.7 layout; CTRL[8:6] are the HW FEC bits) readback; ignored otherwise).
- Bench (Pluto+ TX2 -> LibreSDR RX2, 906 MHz, paired A/B at the edge of the link): soft-bit gain 4.0 % -> 0.72 % bad packets; 4-bit Viterbi 3.17 % -> 0.14 %; whole chain clean 2 dB further down (0.18 % vs 22 % bad at -42 dB).

### Receiver: rate 1/2 no longer stuck after a rate-2/3 lock (`dvbt_rx_daemon`, software FEC path)
- Each rate-2/3 puncture-phase step dropped one soft value and nothing put it back. A full 2/3 search cycle shifts twice, so once the stream offset was odd, every later rate-1/2 attempt read (Y,X') pairs and never locked ("GI locked, 0 TS packets", watchdog re-acquisition loop), e.g. tuning back to a 1/2 repeater after a 2/3 test. The decoder now tracks the soft-value offset and realigns rate-1/2 pairs to the symbol grid (the FPGA emits whole 3024-value symbols).
- LibreSDR RX2 from a Pluto+ TX2 at 906 MHz, alternating 2/3 and 1/2 at 2 and 6 MHz (-30 dB): 1 of 12 switches never locked before, 24 of 24 locked after. The HW FEC path (v6) is not affected; this is the `-N` / pre-v6 decoder.

### Security & Desktop App Hardening (`dvbt_tx_daemon`, `app/dvbt_cam/`)
- Removed `/api/tx/diag` log reader endpoint, gated `/api/metrics` to admin role, and switched desktop app diagnostic logs to opt-in browser-prompted mode.

---

## [v1.7] — 2026-11-26

### FPGA v6 — Full Hardware RX FEC & Hardware TX FEC in XC7Z020 PL (`firmware/system_top_v6.bin`)
- **Complete Hardware DVB-T RX FEC Pipeline (`rtl/dvbt_rx_depunc.v`, `rtl/dvbt_rx_viterbi.v`, `rtl/dvbt_rx_sync_forney.v`, `rtl/dvbt_rx_rs204.v`, `rtl/dvbt_rx_fec.v`)**:
  - Executes 3-bit soft depuncturing (Rate `1/2` & `2/3` with autonomous rate + puncture-phase `0/1/2` search), 64-state K=7 Viterbi (`TB=64`, zero-stall 2×`RAMB36E1`), streaming `0x47`/`0xB8` byte sync + Forney `I=12, M=17` de-interleaver (`1× RAMB18E1`), RS(204,188) Berlekamp-Massey / Chien / Forney error correction (`<= 1,364` clks worst-case 8-byte errors, single shared `gf_inv_lut`, `1× RAMB18E1`), DVB-T PRBS descrambling, and 47×32-bit direct MPEG-TS DMA directly in FPGA fabric (`3,522 LUTs`, `0 DSPs`).
  - Added AXI register interface (`CAP_VER = 0x00060007`, `CTRL[6]=hw_fec_en`, `CTRL[7]=fec_rate_23`, `CTRL[8]=fec_auto`, `STATUS[16]=ts_locked`, `STATUS[17]=active_fec_23`, `STATUS[19:18]=punc_phase`, `0x24 TS_OK_PKTS`, `0x28 TS_BAD_PKTS`, `0x2C TS_RS_FIXES`).
- **Complete Hardware DVB-T TX FEC Pipeline (`rtl/dvbt_tx_fec.v`, `rtl/dvbt_tx_core.v`, `rtl/dvbt_tx_axi.v`)**:
  - Executes 12-packet null Forney prewarm, raw `47×32b` (188-byte) MPEG-TS auto-`0x47`-aligned unpack, PRBS energy dispersal, RS(204,188) encoding, Forney `I=12, M=17` interleaving, K=7 convolutional encoding + ETSI Table 3 puncturing (`1/2`, `2/3`, `3/4`, `5/6`, `7/8`), 6-branch bit interleaver, and 2K symbol interleaver (`QPSK` / `16-QAM` / `64-QAM`) directly in PL (`CAP_VER = 0x0006001F`, `CTRL[13]=hw_fec_en`).
- **BRAM Inference Optimization & Vivado 2023.1 Timing Closure**:
  - Eliminated all `[Synth 8-6849]` DSP48-packing LUTRAM explosions in `rtl/gi_sync.v` and `rtl/pilot_eq.v` (`-5,500+` LUTs, `0` LUTRAMs in `dvbt_rx_0`).
  - Post-route `system_top_v6.bin` is **1,427 LUTs smaller than v5** even with both HW RX FEC and HW TX FEC included: **`42,823 / 53,200` LUTs (`80.49%`)**, `52,107` FFs (`48.97%`), `89 / 140` BRAMs (`63.57%`), `193 / 220` DSPs (`87.73%`, **0 new DSPs**), **WNS `+0.288 ns`**, **WHS `+0.032 ns`**, **WPWS `+0.264 ns`**, **0 failing endpoints**.
- **Zero-CPU ARM Daemons & 32-Viewer Concurrency (`sw/dvbt_rx_daemon.c`, `sw/dvbt_tx_daemon.c`)**:
  - Both daemons auto-detect FPGA v6 via `CAP_VER` (100% backwards-compatible with v4/v5 bitstreams; `-N` forces SW NEON on RX for A/B testing).
  - Raised viewer concurrency ceilings (`MAX_HTTP_CLIENTS = 32`, `MAX_HTTP_WORKERS = 48`, TX reverse-proxy cap `64`, `listen(64)`) and dynamically scaled HW TX FEC DMA blocks (`16..256` pkts, ~15 ms/blk across all 1–8 MHz & QPSK/16/64-QAM modes).
  - **Verified Live Hardware 32-Stream Full-Duplex Benchmarks (1255 MHz 4.524 Mbps RX + live 435.25 MHz TX)**:
    - **1–6 Cloudflare viewers**: ARM CPU dropped **~10×–20×** from `~95–105%` down to **`4.8%` (1v) → `10.5%` (6v)** (`4.44–4.57 MB` RSS, `0` errors).
    - **32 simultaneous LAN HTTP `:8088` viewers**: **`144.6 Mbps`** live MPEG-TS egress (`4.518 Mbps`/viewer, `32.6 ms` max gap, `20.2 ms` poll p95, `0` sync/CC/RF errors, `5.64 MB` RSS).
    - **32 simultaneous Cloudflare TLS 1.3 viewers**: **`139.2 Mbps`** live egress (`4.349 Mbps`/viewer, `45.2 ms` max gap, `0` sync/CC/ring/RF errors, **`47.0%` CPU**, `5.64 MB` RSS).

### Local 1-Slice H.264 WASM SIMD128 Browser Worker (`sw/wasm_h264/`, `web/h264_1slice_worker.js`, `web/webcam_browser.html`)
- Built a self-hosted **`118 KB`** WebAssembly SIMD128 single-slice H.264 Annex-B encoder (`minih264e` + Emscripten `-O3 -msimd128 -msse2`, zero COOP/COEP headers) running in a dedicated Web Worker (`~69.5 fps` @ 1080p, `~95.9 fps` @ 720p in V8, strict `slices=1` on every frame).
- Eliminates horizontal multi-slice banding artifacts on **Chrome/Chromium/Brave for Linux** (where browser OpenH264 forces 4–8 slices).
- Added a **~15 ms silent 1-frame pre-probe** in `Auto` mode so Chrome Linux jumps directly to the Local 1-Slice WASM Worker on the first WebSocket connect (**< 2 s latency**, zero reconnect lag) while Windows/macOS GPU and Firefox Linux remain on native 1-slice WebCodecs.

### Standalone Desktop App (`app/dvbt_cam/`), Local Client (`sw/dvbt_cam.py`) & RX Pop-Out Polish
- **16-QAM / 64-QAM Local Client Fixes**: Increased FFmpeg UDP send buffer `32 KB → 512 KB` (eliminating IDR burst drops at 4–31 Mbps), defaulted `Auto-Arm SDR TX` to `True`, and tuned low-latency VBV (`0.25×`).
- **RX Monitor Pop-Out Layout & Zero-Spike Fix (`web/webcam.html`, `web/webcam_browser.html`)**:
  - Clicking **Pop Out** on the RX Monitor card in either the native desktop app or browser webcam now stops & hides the inline RX card, resizes and centers the Local Webcam preview above the controls, and automatically restores inline RX playback when the pop-out window closes.
  - Eliminated pop-out latency spikes by gating GPU `getImageData` optical latency readbacks to when TX Time Overlay / Ping is active, disabling hidden DOM/status churn in `?popout=rx`, and smoothing `mpegts.js` live-sync rate chasing.
- Fixed MinGW Windows cross-compilation (`-DUNICODE -D_UNICODE` + `LoadCursorW` cast in `app/dvbt_cam/native_window.cpp` / `Makefile`).

---

## [v1.6] — 2026-11-26

### Multi-Viewer Streaming & Full-Duplex Performance Refactor (`sw/dvbt_rx_daemon.c`, `sw/dvbt_tx_daemon.c`)
- **Zero-Contention Shared-Ring `/stream.ts` Broadcaster**:
  - Replaced per-client ring copies and the single-threaded blocking HTTP loop in `dvbt_rx_daemon` with a single **`4.1 MB` shared MPEG-TS broadcast ring** (`~7.25 s` @ `4.524 Mbps`), up to **16 concurrent viewers**, non-blocking self-pipe wakeups, and **completely unlocked `send()` calls** (up to 128 KB bursts per wake).
  - Decoupled `/api/status`, `/api/metrics`, `/api/config`, and static UI serving onto detached **HTTP/1.1 Keep-Alive** worker threads (`timeout=15, max=200`) with single-write coalesced JSON responses and `Cache-Control: public, max-age=300` on `mpegts.js`.
  - Cached AD9361 SPI/sysfs reads (port-aware RX1/RX2) + `net_lock.json` at **1 Hz** (invalidated immediately on `POST /api/config`), reducing SPI/sysfs reads by **~96×** under multi-viewer polling.
  - Expanded FEC `PIPE_SLOTS` from `8 → 64` (`26.7 ms → 213.8 ms` @ 6 MHz), eliminating RX DMA overruns under heavy concurrent web/TLS/TX bursts.
  - Added a **25-second stalled/zombie viewer reaper** in both `dvbt_rx_daemon` (`stream_zombies_reaped` metric) and `dvbt_tx_daemon` (`SO_SNDTIMEO = 25 s` on `rx_proxy_thread`) so paused/backgrounded tabs cleanly free their slots without affecting healthy viewers.
  - Added **`GET /api/metrics`** (and extended `/api/status`) exposing live process CPU%, RSS, Viterbi/Stage-2 Mbps, pipeline depth/stalls, Stage-2 lock wait (µs), shared-ring lag, Keep-Alive reuse counts, sysfs reads, and zombie reaps.
- **ARM-Friendly TLS 1.3 & Cloudflare Single-Port Hardening (`sw/deploy_to_libresdr.sh`, `scripts/build_sd_release.py`, `install.sh`, `web/index.html`, `web/webcam_browser.html`)**:
  - Configured `OPENSSL_CONF` for `socat` TLS wrappers (`:8488` / `:8489`) to prioritize **`TLS_CHACHA20_POLY1305_SHA256`** (NEON-accelerated on Cortex-A9) and enabled `TCP_NODELAY` on both legs, cutting HTTPS `/api/status` P95 latency by >10×.
  - Added `withCredentials: true` to `mpegts.js` Blob Web Workers in both Receiver and Browser Webcam UIs, plus automatic single-port detection on public hostnames (`443`), fixing initial playback startup over Cloudflare (`HttpOnly` cookie sessions) and relaxing WAN live-chasing margins.
  - Hardened `:8089` single-port gateway (`listen(32)`, `TCP_NODELAY`, `32 KB` static & proxy buffers, 24 concurrent RX proxies, `/boot/dvbt/web/*` fallbacks, and clean `Connection: close` on `/rx/*` to prevent `cloudflared` connection-pool hijacking).
- **Verified Live Hardware Stress Benchmark**:
  - Confirmed **0 sync losses, 0 MPEG-TS continuity errors, 0 RS errors, 0 ring drops, 0 pipeline stalls** across **10 simultaneous `/stream.ts` clients (3 local browsers + 6 Cloudflare viewers) + active full-duplex Webcam TX** at `4.45–4.50 Mbps` (`7.57 MB` flat RSS).

### Multi-Viewer Load Simulator & Telemetry Harness (`sim/load_sim.py`)
- Added **`sim/load_sim.py`** supporting both self-contained local 1080p replay (`--tls`, `--via-tx-proxy`, `--slow-viewers`) and live LibreSDR / Cloudflare port-443 targeting (`--target`, `--user`, `--probe-only`, `--cookie-only`, transparent `Transfer-Encoding: chunked` decoding, cold webpage startup probe, per-PID MPEG-TS continuity verification, and JSONL + scorecard logging under `logs/`).

---

## [v1.5] — 2026-11-25

### FPGA v5 Multi-QAM TX + RX1/RX2 & TX1/TX2 RF Port Select (PR #2 by @cpicoto)
- **Unified LibreSDR FPGA Bitstream (`system_top_v5.bin`, Vivado 2023.1)**:
  - Combines **FPGA v5 QPSK / 16-QAM / 64-QAM** (`CTRL[11:10]`, `CAP_VER = 0x0005000F`) with **RX1/RX2** (`CTRL[5]`) and **TX1/TX2** (`CTRL[12]`) RF port selection in a single timing-clean XC7Z020 image (**WNS `+0.045 ns`**, **WHS `+0.037 ns`**, **WPWS `+0.264 ns`**, **0 failing endpoints**, 83.2% LUTs, 87.7% DSPs).
  - Full 2K DVB-T bandwidth support (`1`, `1.7`, `2`, `3`, `4`, `5`, `6`, `7`, `8 MHz`), all 5 FEC rates (`1/2`–`7/8`), all 4 guard intervals (`1/32`–`1/4`), and live FPGA digital IQ gain + DAC clip telemetry (`clip_count`).
  - Verilator-verified across `tb_dvbt_rx_axi` (RX1 + RX2 + bypass), `tb_dvbt_tx_axi` (TX1 + TX2 on `CTRL[12]`), and `tb_dvbt_tx_qam` (QPSK / 16-QAM / 64-QAM, 0 errors).
- **High-Bitrate TX Daemon, Dual-Port Mute & Pluto+ Support (`sw/dvbt_tx_daemon.c`, `sw/dvbt_tx_fec.h`, `sw/dvbt_rx_daemon.c`)**:
  - Bit-exact QPSK / 16-QAM / 64-QAM FEC & symbol interleaving across all 5 code rates; batched ring push and 24 KB TCP reads removing the ~6.5 Mbps TCP ceiling; 128 KB `/ws/tx` remux pipe with live muxrate respawn.
  - Merged PR #2 (`@cpicoto`): dual-port `-89 dB` idle/boot mute (TX1 + TX2), live mid-stream `TX1 ↔ TX2` switching, Pluto+ (`xc7z010`) TX-only build target (`BOARD=plutoplus`), Pluto-safe boot/install guards, and `tools/board_test.py --rf-port`.
  - Added auto-unlocking **RX RF Port** / **TX RF Port** selectors to `web/index.html`, `web/tx_standalone.html`, `web/webcam.html`, and `web/webcam_browser.html`.

### Native C++20 Standalone Desktop Webcam App (`dvbt-cam-linux-x64` & `dvbt-cam-win-x64.exe`)
- **Zero-Dependency Self-Contained Desktop Binaries (`app/dvbt_cam/`, `.github/workflows/build_dvbt_cam.yml`)**:
  - Lightweight native C++20 desktop apps (**832 KB** Linux GTK3/WebKit2GTK, **1.1 MB** Windows MSVC + statically linked Microsoft WebView2) — opens directly in its own native OS window with no web browser or Python required.
  - Full OBSBOT UVC XU control, universal USB UVC PTZ, VISCA-over-IP network PTZ, SSDP LAN discovery, FFmpeg 8.1+ compatibility, and embedded web UI assets.
- **Pop-Out RX Live Monitor & Stability Polish**:
  - Added **Pop Out** button in `SDR RX Live Monitor` (`/?popout=rx`) for a movable, resizable dark window (with **Fullscreen** toggle) on Linux and Windows.
  - Fixed Linux WebKit2GTK 4.1 + NVIDIA X11 freeze, GTK3 dark `<select>` dropdowns, `engine.mu` stop/start deadlock, Linux `SIGPIPE` / `waitpid` `ECHILD` races, Windows non-truncating `CreateFileA` overlay writes, and removed redundant `Exit App` / `Duplex` / `6.86 MSPS` boilerplate.
  - Fixed Browser Webcam multi-microphone enumeration, added HW/SW encoder toggle & backlog cap in `web/webcam_browser.html`, and added `dvbt_cam.py` + `scripts/run_webcam_windows.ps1` launchers.

### RF port select (TX1/TX2, RX1/RX2)
- The TX core can now drive **TX2** (AD9363 DAC channel 2) instead of TX1. TX CTRL bit 12 selects it (avoiding v5 `CTRL[11:10]` `mod_sel`). The unused port is driven to zero, and bypass mode still passes both channels through.
- The RX core can now demodulate **RX2** instead of RX1. RX CTRL bit 5 selects it. The bypass/IQ capture path always carries RX1.
- Both new bits go through the existing CDC shadow registers, so `dvbt_cdc.xdc` covers them. `CAP_VER` is unchanged: software detects support by writing the bit and reading it back. Older bitstreams stay on port 1.
- `dvbt_tx_daemon`:
  - `rf_port` (1|2) in `/api/tx/start`, saved in `tx_rf.json`, and `-c 1|2` on the command line.
  - The port is latched at key-up. DMA uses `voltage2/3` for TX2, and the attenuation is applied to the selected port.
  - **Both TX ports are now muted (-89 dB) when idle.** Previously TX2 sat at the -10 dB driver default and could radiate.
- `dvbt_rx_daemon`: `rf_port` in `/api/config` and `-c 1|2`. Gain mode, gain and RSSI follow the selected port.
- Both status endpoints report `rf_port` and `rf_port_select`. See docs/API.md section 9.
- `tools/board_test.py --rf-port 2` runs the TX and loopback tests on TX2/RX2. For example, Pluto+ TX2 to LibreSDR RX2 over small antennas.
- The Verilator testbench has a `chan2` mode, which checks that only the selected DAC channel carries the signal.
- Pluto+ (xc7z010): `integrate_dvbt_rx.tcl` adds `ExtraTimingOpt` placement and `AggressiveExplore` routing/phys_opt, which close timing with the extra muxes.
- Verified on hardware:
  - LibreSDR: WNS +0.256 ns / WHS +0.044 ns.
  - Pluto+: WNS +0.085 ns / WHS +0.009 ns, 77/80 DSP.
  - Pluto+ TX2 at 0 dB to LibreSDR RX2 over in-room antennas: locked, 26,954 TS packets, AD7NP found in the SDT.

### Vivado 2023.2 build with timing closure
- **`scripts/build_bitstream.sh`** builds the LibreSDR bitstream in one step.
  - It checks out `F5OEO/maia-sdr` (refactor), hooks `integrate_dvbt_rx.tcl` / `integrate_dvbt_tx.tcl` into the libre block design, runs Vivado 2023.2 and converts the result to `build/bitstream/system_top.bin` with `bootgen`.
  - It refuses to use a `maia_hdl` from another checkout.
  - It runs on Linux and on Windows (MSYS2).
- **`vivado/dvbt_timing.xdc`** adds a sample-rate multicycle (`-setup 4 / -hold 3`) on the sequential cells *inside* the DVB-T RX/TX cores and their xfft instances.
  - `integrate_dvbt_rx.tcl` step 9 adds it (implementation only, LATE).
  - The cores run on `util_ad9361_divclk`, which ADI constrains at 125 MHz, but they only operate at 6.857 MSPS. Every path stays timed (no false paths).
  - The cores are therefore rated up to 31.25 MSPS.
  - Result: Vivado 2023.2, v4 TX core, WNS +0.356 ns / WHS +0.035 ns, 0 failing endpoints. All `dvbt_cdc.xdc` rules applied, none ignored.
- `integrate_dvbt_rx.tcl` sets the `RuntimeOptimized` synthesis directive for `dvbt_rx_0`, which avoids a Vivado crash seen on Windows.
- `.gitattributes` keeps shell and Python scripts LF, so a Windows checkout no longer produces CRLF boot scripts.

### LAN device discovery (SSDP + DNS-SD)
- **`sw/dvbt_ssdpd.c`** is a static ARM daemon.
  - It handles UPnP 1.1 `NOTIFY` / `M-SEARCH`, and serves `:8087/description.xml` and `:8087/device.json`.
  - It writes an avahi `_tezuka-dvbt._tcp` service.
  - The board appears in Windows *Network* as `<callsign> DVB-T (<host>)`.
  - It advertises the operator-profile callsign and the session-auth endpoints, and never any secret.
- Install it with `scripts/install_ssdp.sh <sdr-ip>`, which adds it to `/mnt/jffs2/autorun.sh`.
- `tools/dvbt_discover.py` is the reference client.
- `sim/test_ssdp.py` is the host test suite.
- The protocol is documented in `docs/API.md` section 8.

### On-board test tool
- **`tools/board_test.py <sdr-ip> health|tx|loopback`** runs from a PC over HTTP and SSH (key auth).
  - **health:** read-only checks of core magics / `CAP_VER`, mute state, daemons, SSDP and the APIs.
  - **tx:** keys the test card into a dummy load at -30 dB and checks symbol rate, underruns, header/sequence errors, DAC clips, STOP and the inhibit mute.
  - **loopback:** also retunes RX to the TX channel and checks that the received SDT carries the station callsign.
  - RF stages refuse to run without `--dummy-loads` and always end with the TX verified muted.

---

## [v1.4] — 2026-11-23

### Ultra-Low-Latency Direct FPGA DMA (End-to-End Latency Cut from ~5.9 s to ~1.0–1.5 s)
- **Direct Zero-Copy Linux IIO MMAP DMA (`sw/iio_dma.h`)**:
  - Pure-C kernel `IIO_BLOCK_*` MMAP helper with zero external library dependencies (keeps ARM daemons 100% static).
- **Direct In-Process FPGA TX DMA (`sw/dvbt_tx_daemon.c`)**:
  - Eliminated the `128 KB` Linux pipe and `iio_writedev -b 16384` subprocess (~950 ms latency) by streaming directly into `/dev/iio:device2` (`cf-ad9361-dds-core-lpc`) using **`3 × 16-symbol` (`6,144 B` = `14.8 ms`/block, `~29.6 ms` steady-state)** DMA blocks at `SCHED_FIFO` priority 50 (verified `0` FPGA underruns, `0` `hdr_errors`, `0` `seq_errors`).
  - Tightened live TS ingest buffers: lossless TCP backpressure at `64` pkts (`~48 ms` @ 2 MHz) with `TCP_NODELAY`, and smart UDP `PID 0x1FFF` null-packet shedding above `80` pkts (`~60 ms`) with a `512`-pkt keyframe burst ceiling (`0` dropped video/audio/PSI packets).
  - Stripped `~1.2–1.8 s` of probe/mux delay from onboard `/ws/tx` and OBS RTMP `ffmpeg_remux` (`-fflags +nobuffer`, `-flags low_delay`, `-probesize 65536`, `-analyzeduration 150000`, `-flush_packets 1`, `-max_interleave_delta 50000`, `16 KB` pipe).
  - Added seamless live TX LO frequency retune (`435.25 ↔ 437.75 MHz` mid-stream in `~44 ms` while muted at `-89 dB`, without tearing down FPGA/DMA or restarting the stream).
  - Exposed `dma_mode` and `dma_block_syms` in `/api/tx/status`.
- **Direct In-Process FPGA RX DMA (`sw/dvbt_rx_daemon.c`, `install.sh`, `scripts/build_sd_release.py`)**:
  - Added `-D` direct zero-copy MMAP RX mode on `cf-ad9361-lpc` using **`6 × 32,768 B` (`3.34 ms`/block @ 6 MHz)** at `SCHED_FIFO` priority 40, eliminating `iio_readdev -b 262144` and the `1 MB` pipe (verified `>4.8M` OK TS packets @ `4.52 Mbps`).
  - Reduced Viterbi `CHUNK_PAIRS` (`65536` → `16384`, `3.34 ms`/chunk @ 6 MHz) and HTTP stream poll interval (`10 ms` → `2 ms`), exposing `dma_mode` in `/api/status`.

### Zero-Buffer WebCodecs RX & Webcam Studio Polish (`sw/dvbt_cam.py`, `web/webcam.html`, `web/webcam_browser.html`)
- **Zero-Buf (WebCodecs) Raw H.264 RX Player**:
  - Added a **`Zero-Buf (WebCodecs)`** toggle to both the Python Webcam Studio (`/ws/rx/h264` pure-stdlib RFC 6455 WebSocket + ISO/IEC 14496-15 `avcC` AVCC demuxer) and the onboard SDR Browser Webcam (`JsTsH264Demuxer` over `fetch('/stream.ts')`), decoding straight to `<canvas>` at **`0 ms` browser MSE buffer** in both Chrome and Firefox with full live optical `Δ` latency readout.
  - Added `0.5 s` timeout + `select.select` client-disconnect reaping on `/proxy/rx/stream.ts` and `/ws/rx/h264` to eliminate stale `:8088` client leaks, and tightened `mpegts.js` chasing bounds (`0.45 s / 0.12 s`) when A/V mode is used.
- **RX Autostart & Auto-Resume**: Added immediate startup polling, carrier lock-on (`fpga.gi_locked && ts_locked`) auto-resume, 3-tick MSE/WebCodecs stall watchdog, and muted autoplay fallback in both webcams.
- **Background-Safe TX & Live Controls**:
  - Replaced `requestVideoFrameCallback` in [web/webcam_browser.html](web/webcam_browser.html) with a `Blob` Web Worker `setInterval` ticker so Firefox stays on air when switching windows/tabs.
  - Enabled live TX setting updates (Bitrate, Resolution, FPS, Channel/FEC, Audio Bitrate) while streaming in both webcams.
  - Added **Release Cam**, automatic camera unlock/grab loop, and lightweight `/api/cam/claim` coordination across browser/Python clients (never interrupting active TX).

---

## [v1.3] — 2026-11-23

### FPGA v4 (`system_top_v4.bin`, Vivado 2023.1, `XC7Z020CLG400-2`)
- **TX Core (`0x43C40000`, `CAP_VER=0x00040007`)**:
  - **Raised-Cosine Symbol-Edge Windowing** (`CTRL[9:8]`, 8- or 16-sample overlap-and-add inside the guard interval with zero extra BRAM ports and untouched 2048-sample FFT window; auto-enabled to 16-sample RC by `dvbt_tx_daemon` for `~-68 dB` 2 MHz spectral shoulders).
  - **3× Polyphase FIR Fix (`rtl/interp3_fir.v`)**: Decoupled `in_valid` capture from `ph==0` shift-register advance to eliminate phase-mixing under `out_req` gaps, shared single 38-DSP multiplier bank, and added saturation detection (`out_clip`).
  - **IFFT Backpressure & DMA Header Resync (`rtl/dvbt_tx_core.v`)**: Gated `freq_mem` reads on `iff_step`, added `0xD7BF`/`0xD7B7` DMA word resync, and exposed live `CLIP_COUNT` (`0x1C`) and `ERR_COUNT` (`0x20`).
- **RX Core (`0x43C30000`, `CAP_VER=0x00040003`)**:
  - **In-Hardware Scattered-Pilot Symbol-Slip Recovery (`rtl/pilot_eq.v`)**: Continuously tracks all 4 `k mod 12` scattered-pilot phases during `ST_RUN_EQ` and auto-snaps `cur_l_mod4` within 4 symbols (~1.2 ms @ 6 MHz / ~3.7 ms @ 2 MHz) if a symbol slip occurs.
- **Safe Clock-Domain Crossing (`rtl/dvbt_rx_axi.v`, `rtl/dvbt_tx_axi.v`, `vivado/dvbt_cdc.xdc`)**:
  - Replaced plain multi-bit double-flops with coalescing req/ack shadow registers (`s_axi_aclk` → `iq_clk`) and free-running coherent telemetry snapshots (`iq_clk` → `s_axi_aclk`), bounded by `set_max_delay -datapath_only 8.0` in `vivado/dvbt_cdc.xdc` (0 hold violations across all 172,581 endpoints; `WHS = +0.025 ns`).

### Transmitter, Storage & Installer
- **Zero-Underrun TX & Auto-Key Boot Standby (`sw/dvbt_tx_daemon.c`)**:
  - Restored zero-underrun `iio_writedev -b 16384` DMA batching and replaced the lifetime underrun watchdog with a 10 s sliding window after steady-state unmute.
  - Boots **armed in Auto-Key Standby** (RF physically muted at `-89 dB` / `TX_LO powerdown = 1` until incoming video arrives); `Stop TX` returns cleanly to Auto-Key Standby, while `TX INHIBIT` disarms until cleared.
  - Unified persistent RF drive (`atten_db` + `iq_gain_db`) in `/boot/dvbt/tx_rf.json` so OBS, Browser Webcam, Python Webcam, and `/tx.html` transmit at identical power across reboots.
  - Added configurable **OBS Local RTMP Stream Key** in the Admin pane (`POST /api/admin/tx_rf`, live-restarts onboard `ffmpeg_remux` on `rtmp://<sdr-ip>:1935/live/<key>`).
  - Hardened `/ws/tx` and OBS `ffmpeg_remux` ingest (`aud=insert`, `-flush_packets 1`) and enforced webapp-only TX for remote non-admin sessions.
- **Power-Loss-Safe SD Storage (`sw/dvbt_auth.h`, `sw/dvbt_tx_daemon.c`)**:
  - Added `/boot` SD mountpoint guard (`st_dev != /`) and atomic temp-file + `fsync()` + `rename()` + directory `fsync()` writes across all `/boot/dvbt/*.json` config files.
- **Unified `./install.sh` (`v1.3 / FPGA v4`)**:
  - Single fast `tar | ssh` upload, `/boot` SD mountpoint check, automatic FPGA v3 → v4 detection (`0x43C30020` / `0x43C40024`), dual `/boot/system_top.bin` + `/boot/tezuka_top.bin` flashing, live daemon restart option without reboot, and zero `/mnt/jffs2/autorun.sh` writes on `S99dvbt` SD images.

### Browser & Python Webcams (`web/webcam_browser.html`, `sw/dvbt_cam.py`, `web/webcam.html`)
- **435.25 MHz / 437.75 MHz (Alt) TX Frequency Toggle**: Added matching pill buttons in both webcams, retooled the profile dropdown to **Bandwidth & FEC** (2 MHz `FEC 2/3` and `FEC 1/2` repeater presets, `1500 Kbps` video cap).
- **Repeater-Matched TX Date/Time Overlay & Live Optical Latency (`Δ`) Meter**:
  - Optional toggle (OFF by default) burns a flush top-right `TX YYYY-MM-DD HH:MM:SS.mmm` bar matching the repeater's style plus a 20-cell optical timestamp strip directly underneath; both webcams decode it automatically from Repeater RX video to display live `Δ` total, RF+Repeater chain, and RX buffer latency.
- **Python USB Webcam Studio Auth & RX Proxy (`sw/dvbt_cam.py`, `web/webcam.html`)**:
  - Added inline LibreSDR Bearer token sign-in (`/api/sdr/login`), fixed `mpegts.js` Web Worker absolute proxy URL and idle streaming read timeout on `/proxy/rx/stream.ts`, and synced live SDR TX attenuation.

---

## [v1.2] — 2026-11-22

### Added
- **Multi-User Account Registration & Access Review (`sw/dvbt_auth.h`, `sw/dvbt_tx_daemon.c`, `web/dashboard/`)**:
  - Public **Request Account** tab on both the server-side `:8089` login gate and Dashboard login form requiring a valid amateur radio callsign (3–12 chars, letters + digit), name (≥ 2 chars), and password policy compliance (8–128 chars, uppercase + lowercase + digit, cannot contain username, rejects common passwords).
  - Accounts enter `pending` status until an administrator approves or rejects them under **Operator → Access Control & Account Review**.
  - Five server-enforced roles: `viewer` (RX only), `maia` (RX + read-only Maia SDR waterfall), `operator` (RX + TX + Webcam), `operator_maia` (RX + TX + Webcam + read-only Maia SDR waterfall), and `admin` (full control).
  - Confirmation prompts before deleting accounts, rejecting pending requests, or granting the protected `admin` role.
- **Maia SDR Read-Only Role & Proxy (`:8089`)**:
  - Bidirectional HTTP + WebSocket reverse proxy in `dvbt_tx_daemon` for `/waterfall`, `/waterfall/*`, and Maia SDR status APIs (`127.0.0.1:80`, `-M` option).
  - Read-only enforcement for `maia` and `operator_maia` roles (`403 Forbidden` on write methods to Maia APIs); `403` for roles without Maia access.
- **Admin-Verified Callsign Lock & Callsign Change Review**:
  - Non-admin `operator` transmissions (`POST /api/tx/start`, `/ws/tx`) are locked server-side to their admin-verified callsign via a per-session `active_tx_callsign` slot without modifying the station/admin profile (`/boot/dvbt/operator.json` or `/boot/dvbt/tx_callsign.txt`).
  - Users can submit callsign change requests (`POST /api/auth/callsign_request`) that stay pending until approved or rejected by an admin (`approve_callsign` / `reject_callsign`).
  - Registering or requesting a callsign change to the station or any admin callsign is blocked (`403 Forbidden`) with a warning and logged.
- **Net-Time RX Frequency Lock (`sw/dvbt_auth.h`, `sw/dvbt_rx_daemon.c`, `sw/dvbt_tx_daemon.c`)**:
  - Admin-controlled manual lock toggle and optional scheduled net window (day, start/end `HH:MM`, UTC offset) persisted in `/boot/dvbt/net_lock.json` via `GET`/`POST /api/admin/net_lock`.
  - Blocks non-admin RX tuning (`POST /api/config` → `403 Forbidden`) while active and displays a `NET LOCK (ADMIN ONLY)` indicator on the Receiver page.
- **Admin-Only Access Log**:
  - Ring-capped audit log (`/boot/dvbt/access.log`, newest 200 entries) recording logins, failures, registrations, callsign requests/blocks, account reviews, TX/RX actions, net-lock updates, NTP syncs, and forbidden access attempts via `GET /api/admin/access_log` and `POST /api/admin/access_log/clear`.
- **Built-In Automatic NTP Time Sync (`pool.ntp.org` default)**:
  - Pure-C RFC 1035 DNS lookup (with `1.1.1.1` / `8.8.8.8` fallbacks) and RFC 4330 SNTP client (UDP port 123) with direct IPv4 anycast fallbacks (`162.159.200.1`, `216.239.35.0`, `162.159.200.123`, `129.6.15.28`) when DNS is unavailable.
  - Admin **Time & NTP Server** panel (`GET`/`POST /api/admin/ntp`, `/boot/dvbt/ntp.json`) with live DNS/gateway diagnostics and **Sync from Browser** option; adjusts pre-sync session expirations across the 1970 epoch jump.
- **`:8089` Navigation, Startup App & Auto-Return Tuning**:
  - Single-port `:8089` sidebar displays only DVB-T / permitted pages (keeping the full Tezuka Dashboard intact on LAN `:80`/`:443`), hides **DVB-T Transmitter** for non-admin users coming over Cloudflare (`CF-Connecting-IP` / `CF-Ray`), defaults the root URL to **DVB-T Webcam** (with user-selectable **Startup App** under **Operator**), and restores RX tuning to **1255.000 MHz (6 MHz, FEC 1/2)** when returning to Webcam or Receiver from other pages.
  - Added DVB-T operational guide to the in-app **Documentation** page with admin-only notes hidden from non-admins.

### Security & Hardening
- **Cookie & Header Hardening**: `HttpOnly; SameSite=Lax` (plus `Secure` behind `X-Forwarded-Proto: https` / `CF-Visitor`), `X-Content-Type-Options: nosniff`, `X-Frame-Options: SAMEORIGIN`, `Referrer-Policy: no-referrer`, per-IP exponential rate-limiting (`CF-Connecting-IP` aware), constant-work dummy hashing for unknown usernames, concurrency caps, and instant session kickout on disable/delete/demote.
- **Admin Protection**: `POST /api/operator`, `POST /api/tx/callsign`, clearing `TX INHIBIT`, `/api/admin/*`, and `/api/tx/diag` are strictly `admin`-only; existing `admin` accounts cannot be deleted or have their role changed from the web UI, and only the primary administrator can grant the `admin` role.
- **Fixed `:8089` Same-Origin Access Review Visibility**: Fixed `apiBase` empty-string falsiness check in `Operator` so Access Review and admin controls render over `:8089` and Cloudflare Tunnel.

---

## [v1.1] — 2026-11-22

### Added
- **100% Browser-Only DVB-T Webcam (`web/webcam_browser.html`, `/DVB-T/webcam.html`)**:
  - Uses browser **WebCodecs** (`VideoEncoder` H.264 Annex-B + optional `AudioEncoder` AAC) with a pure-JS 188-byte MPEG-TS muxer (`PAT`/`PMT`/`PES`/`PCR`) streaming over RFC 6455 WebSocket (`/ws/tx`) into the onboard zero-transcode `ffmpeg_remux` CBR pacer.
  - Embedded directly under **Application → DVB-T Webcam** in the Tezuka Dashboard, plus a **`Pop Out Window ↗`** floating window link and optional browser UVC Pan/Tilt/Zoom controls.
  - Auto-starts local webcam preview on page load, supports instant live camera/microphone switching, prefers GPU hardware 1-slice encoders (Windows NVENC/QSV/AMF, macOS VideoToolbox, Linux VA-API), and surfaces live H.264 slice count + one-click **`Save Debug`** and **`Save .ts`** diagnostics.
- **Single-Port All-in-One Gateway on `:8089` (Cloudflare Tunnel / Reverse Proxy Ready)**:
  - `dvbt_tx_daemon` (`:8089`) now serves the full Tezuka Dashboard (`/`), DVB-T RX (`/DVB-T/index.html`), DVB-T TX (`/DVB-T/tx.html`), DVB-T Webcam (`/DVB-T/webcam.html`), Auth (`/api/auth/*`), TX APIs (`/api/tx/*`), and Webcam WebSocket (`/ws/tx`) on one single port, with a non-blocking detached reverse proxy for `/rx/*` → `127.0.0.1:8088/*` (including live `/rx/stream.ts` with `TCP_NODELAY` and `X-Accel-Buffering: no`).
  - Automatically switches all frontend pages to same-origin port 443 routing when accessed through Cloudflare Tunnel (`HTTP <sdr-ip>:8089`), Nginx, Caddy, or Tailscale Funnel — zero extra ports, zero CORS, zero self-signed cert prompts.
  - Expanded HTTP header buffers from `4 KB` → `16 KB` on both `dvbt_tx_daemon` and `dvbt_rx_daemon` to handle large reverse-proxy/Cloudflare headers.
- **Server-Side Login & Password Protection (`sw/dvbt_auth.h`)**:
  - Shared authentication enforced across both `dvbt_tx_daemon` (`:8089`) and `dvbt_rx_daemon` (`:8088`), persisted on the SD card at `/boot/dvbt/auth.json` (`0600`) with salted **10,000-round SHA-256** password hashing and constant-time verification.
  - Cryptographically random 256-bit session tokens (`/dev/urandom`) stored in ramfs (`/tmp/dvbt_sessions.txt`), 7-day "Remember me" or 12-hour TTL, rate-limiting (5 failed attempts → 15s lockout), multi-`Cookie:` header scanning for HTTP/2 reverse proxies, and instant **Sign Out** revocation.
  - True server-side HTML login gate on `:8089` (`Cache-Control: no-store, no-cache, must-revalidate, private`) and fail-closed Dashboard auth check on public hostnames.
  - Defaults to **OFF** on fresh installs; configurable anytime in **Operator → Web Access Security (Public URL Login)**.
- **Remembered UI Settings Across RX, TX & Webcam Pages**:
  - Automatically saves and restores user selections via `localStorage` + 1-year cookie mirror (`SameSite=Lax`) on **DVB-T Receiver** (`freq`, `bw`, `fec`, `gi`, `gain_mode`, `gain_db`), **DVB-T Transmitter** (`freq`, `bw`, `fec`, `source`, `atten_db`, `auto_key` — never auto-keys on reload), **DVB-T Webcam (Browser)** (`camera`, `mic`, resolution, FPS, channel, bitrates, attenuation, Auto-Arm), and **Local Webcam Studio** (`~/.config/dvbt_cam.json`).
- **Diagnostics & API Documentation**:
  - Added read-only `GET /api/tx/diag` endpoint returning WebSocket/FPGA ingest counters plus `/tmp/dvbt_tx.log` and `/tmp/dvbt_rx.log` tails.
  - Added [`scripts/capture_webcam_diag.sh`](scripts/capture_webcam_diag.sh) for one-command HTTP diagnostic + 6s repeater RX `.ts` capture.
  - Published complete REST & WebSocket API reference in [`docs/API.md`](docs/API.md).

### Fixed
- **Browser Webcam Video Artifacts (`ffmpeg_remux` crashes)**:
  - Fixed `h264_metadata` bitstream filter crash (`low_delay_hrd_flag` mismatch with `fixed_frame_rate_flag=1`) in `ws_tx_ingest_thread` by using `h264_metadata=aud=insert:tick_rate=60000/1001`.
  - Fixed `TsMuxer` emitting an empty Audio PID (`0x0642`) in the PMT when a browser lacks an AAC encoder (causing `ffmpeg_remux` to abort with `sample rate not set` and fall back to raw un-paced TS bursts).
  - Fixed independent video/audio timestamp bases (`vBaseTsUs` / `aBaseTsUs`) with monotonic PTS guards to prevent V4L2 vs. PulseAudio clock-epoch drift.
  - Fixed WebCodecs 1080p AVC Level 4.0/4.2 codec negotiation (`avc1.42E028` / `42E02A`) and reliable **Stop** button muting (`await POST /api/tx/stop` + retry + TX ring clear).
  - Auto-detected Firefox/Safari per-port self-signed HTTPS cert blocks on `:8488`/`:8489` with one-click Trust links.
- **Camera Switching**: Fixed camera/microphone dropdown changes in both `web/webcam_browser.html` and `web/webcam.html` so switching cameras immediately updates the live preview or stream.
- **RX Daemon FPGA Lock Loss on Duplicate Launch**: Reordered `web_start()` before `fpga_open()` in `sw/dvbt_rx_daemon.c` so a duplicate daemon exiting with `EADDRINUSE` can never clear `REG_CTRL = 0` and disable FPGA soft-bit mode.
- **RX Live Video Buffer Latency**: Tightened `mpegts.js` live chasing in `web/index.html` (`maxLatency: 0.9s`, `minRemain: 0.25s`, `enableStashBuffer: false`, `liveSync: true`).
- **Installer & Boot Reliability (`install.sh`, `S99dvbt`)**:
  - Fixed `tr` character range order bug in callsign sanitizer.
  - Replaced `ps | grep | kill` in `autorun.sh` with safe `killall -q` so boot scripts cannot kill their own subshell.
  - Stripped legacy unmarked autorun blocks to prevent duplicate boot launches.
  - Added live daemon restart when choosing `N` at the reboot prompt.

---

## [v1.0] — 2026-11-21

### Initial Standalone Release
- **Full-Duplex FPGA v3 (`system_top_v3.bin`)**: Combined 2K QPSK DVB-T RX (`0x43C30000`, `MAGIC=0x44564254`, 3× HW FIR decimator) and TX (`0x43C40000`, `MAGIC=0x44565458`, 57-tap 3× Remez upsampler with 67.6 dB adjacent-channel rejection) on a permanently locked `6.857143 MSPS` AD9363A clock.
- **ARM NEON Dual-Core FEC RX Daemon (`dvbt_rx_daemon`)**: Sustained 5.30 Mbps Viterbi + Forney + RS(204,188) + PRBS at ~41% CPU / 1.5 MB RSS, built-in HTTP `/stream.ts` + Web UI (`:8088`/`:8488`).
- **Standalone FPGA TX Daemon (`dvbt_tx_daemon`)**: Onboard DVB-T TX FEC + live 32-byte NUL-padded SDT callsign stamping (`PID 0x0011`), Auto-Key VOX, TX INHIBIT lockout, RF-safe muted boot (`-89 dB`, TX LO off), zero-transcode RTMP `:1935` remuxer (`ffmpeg_remux`), direct UDP `:5000` / TCP `:9002` ingest, and 3 SD test cards.
- **First-Boot Station Setup Wizard & Tezuka Dashboard**: Custom DVB-T edition of `F5OEO/tezuka_fw` Dashboard with SD-persisted `/boot/dvbt/operator.json` + Skip (SWL) option and default channel presets (`1255.000`, `435.250`, `437.750 MHz`).
- **Cross-Platform Local USB Webcam Studio (`sw/dvbt_cam.py`, `web/webcam.html`, `sw/obsbot_ctrl.py`)**: Zero-dependency Python 3 + FFmpeg studio for Linux/Windows/macOS with NVENC/VideoToolbox/x264, direct UDP/TCP ingest, end-to-end latency meter, and auto-detected OBSBOT Tiny SE UVC XU camera controls dock.
- **Drop-onto-SD-Card Release Zip Builder (`scripts/build_sd_release.py`)**: Lossless `uramdisk.image.xz` (`xz --check=crc32` + U-Boot header) packaging with native `/etc/init.d/S99dvbt`.
