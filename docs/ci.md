# CI and the hardware bench

Two workflows:

| Workflow | Runs on | When | What |
|---|---|---|---|
| `CI (simulation)` — `.github/workflows/ci.yml` | GitHub-hosted Ubuntu 24.04 | every push to `main` and every pull request | everything that needs no hardware |
| `Hardware bench (manual)` — `.github/workflows/bench.yml` | a self-hosted runner on the bench PC | only when started by hand (Actions → Hardware bench → Run workflow) | the over-the-air tests on the real boards: the bench stages, then (optional) the test matrix |

## Simulation (`scripts/ci/sim_all.sh`)

Same script in CI and locally (Linux / WSL: gcc, g++, libfftw3-dev, Verilator 5, python3 + numpy, ffmpeg;
`arm-linux-gnueabihf-gcc` for the ARM build):

```bash
scripts/ci/sim_all.sh              # build verify qam rx tx mux
scripts/ci/sim_all.sh tx mux       # just some suites
```

| Suite | Checks |
|---|---|
| `build` | `make host` and `make arm` with `-Werror` |
| `verify` | `make verify`: Python syntax, 3× TX → decimator → FEC 2/3 software loopback, RTL lint (RX + TX) |
| `qam` | `make verify-qam`: HW TX FEC bit-exact (15 modes), v6 TX QPSK / 16-QAM / 64-QAM |
| `rx` | RS(204,188) 0..9-byte error torture + PRBS (Verilator) |
| `tx` | `sim/run_tx_verify.sh`: TX testbenches with HW FEC on (LibreSDR) and off (Pluto+), the 6 MHz continuous-rate underrun matrix, end-to-end decode at 3× and 1× rate |
| `mux` | `scripts/ci/sim_mux.sh`: two synthetic sources at −40 / +60 ppm with 3 ms jitter through `sim/tb_mux`, `tools/ts_si_check.py` (TR 101 290 tables, CRC, continuity, PCR interval / accuracy), both services listed and decoded |

The RX full-PL and RX HW FEC testbenches (`make verify-rx-fec`) need IQ / soft-bit captures that are not in
the repository, so they stay local.

## Hardware bench (`scripts/ci/bench.py`)

| Stage | Test |
|---|---|
| `health` | `tools/board_test.py <board> health` on both boards (read-only) |
| `quality` | the quality gate on TX2 → RX2 at the bench channel (default 906 MHz, −30 dB): Pluto+ → LibreSDR, then the LibreSDR self-loop |
| `repeater` | `tools/repeater_sim.py`: the LibreSDR receives 2 MHz on 906 MHz while transmitting 6 MHz on 921 MHz, relaying what it receives, then the same with mux mode and a second service; optional B210 recording |

Safety built in: manual start only; one run at a time (`concurrency: rf-bench`); it waits until both
transmitters have been off air for 2 minutes and does nothing if they stay busy (10 min); only TX2 is keyed,
at −30 dB, into the in-room antennas / loads; every stage restores the boards' TX, RX and mux settings.

Run it by hand without GitHub:

```powershell
python scripts/ci/bench.py --pluto <pluto-ip> --libre <libresdr-ip> --stages health,quality,repeater
```

## Over-the-air test matrix (`scripts/ci/matrix.py`)

Every transmission mode against every reception mode on the equipment attached to the bench PC. The cells
are in `scripts/ci/matrix.json`; each names its TX (board / mode), RX, driver, the equipment that must
answer, the feature-branch binaries it needs and, for RF outside the in-room bench, the approval it needs.

| Cell | TX | RX | Equipment | Tags | Measures / passes when |
|---|---|---|---|---|---|
| `dvbt-{pluto,libre}-{2,6}m-qpsk-{12,23}` (8) | Pluto+ or LibreSDR DVB-T QPSK, 2 / 6 MHz, FEC 1/2 / 2/3 | LibreSDR DVB-T, HW FEC (`-libre-` = self-loop) | Pluto+ (TX), LibreSDR | dvbt (core: 2 MHz 2/3) | `board_test.py quality` (TX2 → RX2): no lost lock, ≤ 0.1 % bad packets, at least 80 % of the transmitter's mux rate in packets/s, median TS latency ≤ 200 ms, key-up ≤ 1 s, unkey ≤ 0.5 s. Steps −30 / −20 / −10 dB until it passes (above −30 dB only with `--allow bench_power`); records lock time from key-up, packets/s, RS fixes, RSSI, latency and every try. An RTL-SDR, if present, sweeps the channel meanwhile (in-band level, 99 % occupied bandwidth, shoulder) |
| `dvbt-{pluto,libre}-{2,6}m-{16,64}qam-{12,23}` (16) | Pluto+ or LibreSDR DVB-T 16 / 64-QAM | none: TX checks only | Pluto+ or LibreSDR | dvbt | the LibreSDR's RX core is QPSK-only, so `board_test.py tx`: symbols at the mode's rate, no FPGA underruns, header / sequence errors or DAC clips, STOP and the out-of-band inhibit mute. `--iq-gain` sets the TX IQ gain for the run (the board's own value is put back) |
| `dvbt-libre-pluto-iq` | LibreSDR DVB-T 6 MHz | Pluto+ `dvbt_iq` + PC demod | Pluto+, LibreSDR | dvbt, rxmode, core | the app's path: `dvbt_rxmoded` in `dvbt_iq` on the channel (status `iq.port` 30431, `fs_hz` 6857143, cs16, channel, `bw_hz`); 3 s of IQ through iiod (`tools/iiod_capture.c`) → `pl_demod_live` → `dvbt_rx_daemon -i`: ≥ 1000 TS packets, ≥ 99 % good; `rx_mode` stays `dvbt_iq` while the PC reads |
| `detect-dvbt-pluto` | LibreSDR DVB-T | Pluto+ auto | Pluto+, LibreSDR | rxmode, core | `dvbt_rxmoded` auto: detector verdict `ofdm` (fresh, < 6 s) and `rx_mode` `dvbt_iq` |
| `fm-libre-pluto` | LibreSDR FM ATV, 915 MHz | Pluto+ `fmatv capture` | Pluto+, LibreSDR | fmatv, core | `fmatv play` of a colour-bar + tone clip; 0.5 s captured at 30.72 MS/s and decoded on the PC (`fmatv rx`): line lock (≥ 50 % of the active lines), the 8 bars within 30 RGB levels, ≥ 90 % of the sound power at the tone |
| `fm-pluto-libre` | Pluto+ FM ATV, 915 MHz | LibreSDR `fmatv capture` | Pluto+, LibreSDR | fmatv | the same, the other way |
| `detect-fm-pluto` | LibreSDR FM ATV, 915 MHz | Pluto+ auto | Pluto+, LibreSDR | rxmode, fmatv | `dvbt_rxmoded` auto switches to `fm_atv` (`mode_seq` moves) and its fmatv child locks |
| `arb-pluto-fmrx-dvbttx` | Pluto+ DVB-T (auto-key) | Pluto+ FM ATV | Pluto+ | rxmode, fmatv | FM ATV receiving; a UDP stream reaches the armed TX → `rx_paused_for_tx`, fmatv stopped, TX on air on TX2 at the bench channel; input stops → unkey → FM ATV receive resumes |
| `fm-libre-rc832` | LibreSDR FM ATV 5665 MHz, 0 dB | RC832 FPV receiver (E3) via the USB3 capture card | LibreSDR, RC832 | fmatv, fpv | `tools/fpv_capture_check.py`, 30 s: ≤ 2 % no-signal frames, ≥ 99 % steady, ≤ 4 sync slips / min; sound reported, not judged. Outdoor antenna: needs `--allow outdoor_5g` |
| `fm-libre-ic905` | LibreSDR FM ATV 2424 MHz | IC-905 | LibreSDR, IC-905 | fmatv, icom | PENDING: IC-905 CI-V tuning + its ATV sound on USB audio; outdoor 2.4 GHz approval |
| `am-libre-pluto` | LibreSDR AM ATV | Pluto+ AM ATV | Pluto+, LibreSDR | amatv | PENDING: disabled until a PC Electronics unit is available to test (AM-ATV on `feat/amatv` 4f5bd64, offline-tested only) |
| `dstar-ic9700-libre` | IC-9700 D-STAR | LibreSDR IQ + D-STAR decoder | LibreSDR, IC-9700 | dvoice | PENDING: `feat/digital-voice`; keying the IC-9700 needs operator approval |
| `dvbt-libre-hides` | LibreSDR DVB-T | HiDes HV-120 | LibreSDR, HiDes | dvbt, hides | PENDING: HiDes lock readout through HiDesReceiver |
| `dvbt-hides-libre` | HiDes HV-320 | LibreSDR DVB-T | LibreSDR, HiDes | dvbt, hides | PENDING: HiDes TX keying through HiDesReceiver |
| `dvbt-pluto-b210-mer` | Pluto+ DVB-T | B210 MER | Pluto+, B210 | dvbt, b210 | PENDING: the repeater stage records it; standalone cell to come |

Results: **PASS / FAIL** against the criteria above (metrics in the cell's JSON); **SKIP**: equipment not
answering, an artifact missing, an approval not given, a board's tmpfs too full, or someone else's `fmatv`
running; **PENDING**: the mode is still being built; **BUSY**: a transmitter was (or went) on air, so
nothing was keyed (or the cell was stopped); **ERROR**: the driver itself broke (a bench problem, not a
verdict on the mode).

Equipment is found over HTTP (boards), DirectShow (the RC832's `USB3 Video`) and PnP (IC-905, IC-9700, B210
`VID_2500`, HiDes `COM26`).

Band edges: full-profile FM ATV (NTSC, 6.5 MHz sound) puts 99.9 % of its power within −8.4 / +10.5 MHz of the
carrier. At the 906 MHz bench channel that reaches 897.6 MHz, below the 902 MHz edge of the 33 cm band. So the
FM cells transmit on 915 MHz (906.6–925.5 MHz). The runner refuses an FM ATV carrier whose occupied band
leaves the amateur bands, both when it loads `matrix.json` and at playout. The 906 MHz bench channel stays
for 2 MHz DVB-T.

Safety, on top of the bench's: the idle gate before the first cell; a watch during every cell that stops the
cell's FM playout within a second and ends the cell BUSY if DVB-T goes on air on a board the cell did not
key; TX2 only, −30 dB, the bench channel (906 MHz), except cells whose approval was given for that run; DVB-T
keyed on the wrong port or frequency is unkeyed at once. Everything goes back afterwards: TX settings (armed
or not), RX settings, the boards' own daemons (the claim-protocol builds run from `/tmp/ww7/matrix` only for
the cell) and the tmpfs files. A daemon someone already runs from `/tmp/ww7` is left alone, and nothing
outside `/tmp/ww7/matrix` is touched. SSH: key auth only.

### Artifacts and running it

The FM ATV and receive-mode binaries come from a feature branch until it is merged.
`scripts/ci/stage_artifacts.py` builds them from the branch's committed tree (`git archive`, never a working
copy) on Linux or in WSL, and writes `manifest.json` (ref, commit, SHA-256 of each file):

```powershell
python scripts/ci/stage_artifacts.py --ref feat/fmatv --out bench_out\artifacts   # static ARM FFmpeg: --ffmpeg-arm (default /root/fmatv-ffmpeg)
python scripts/ci/test_matrix_offline.py --artifacts bench_out\artifacts            # the analysis paths, offline
python scripts/ci/matrix.py --pluto <pluto-ip> --libre <libresdr-ip> --artifacts bench_out\artifacts --plan
python scripts/ci/matrix.py --pluto <pluto-ip> --libre <libresdr-ip> --artifacts bench_out\artifacts --tags core
```

`test_matrix_offline.py` runs the decoders on stand-in signals: a clean FM ATV signal from `fmatv tx --iq`
(must pass), noise and a signal without sound (must fail), DVB-T 6 MHz IQ from `sw/dvbt_tx.py --dry-run`
(GNU Radio; must decode), noise (must fail), and the plan's SKIP rules. `--plan` probes the equipment and the
boards read-only (SSH, TX state, `:8088`, tmpfs, running `fmatv`) and shows what each cell would do.

In the workflow, **Run workflow** with `matrix_cells` (e.g. `*`), `matrix_tags` (default `core`),
`matrix_allow` (approvals for that run only), `matrix_plan` to key nothing, and `artifacts_ref`. Leave
`stages` empty to run only the matrix. The `matrix` job stages the artifacts, runs the offline checks, then
the matrix, and uploads `matrix_results.json`, the per-cell JSON and the decoded FM frames. The runner also
needs WSL with gcc, g++, `arm-linux-gnueabihf-gcc`, the libav*/libsw* and `libiio` dev packages, GNU Radio,
python3 + numpy, and the static ARM FFmpeg (`scripts/build_ffmpeg_arm.sh`).

### Setting up the runner (once, on the bench PC)

1. GitHub → the repository → Settings → Actions → Runners → **New self-hosted runner** → Windows x64, and
   follow the commands it shows. When `config.cmd` asks for labels add **`rf-bench`**.
2. Run it as **your own Windows user** (`run.cmd`, or the service with your account) so it uses your SSH key
   for the boards and your Python (with `numpy`, and `uhd` for the B210).
3. Repository → Settings → Secrets and variables → Actions:
   - Variables: `BENCH_PLUTO_HOST`, `BENCH_LIBRE_HOST` (board addresses).
   - Secrets, only if dashboard access control is on: `DVBT_USER`, `DVBT_PASSWORD`.
   - Optional environment variables on the runner machine: `BENCH_PYTHON` (path to the Python to use),
     `BENCH_B210_FPGA` (B210 FPGA image path, for the B210 recording).

The bench job only runs in `ne0phaze/tezuka_fw` (manual `workflow_dispatch`) and never for pull requests, so code from a fork's
pull request cannot reach the runner.
