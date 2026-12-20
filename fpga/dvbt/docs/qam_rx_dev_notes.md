# 16-QAM / 64-QAM reception: development notes and findings

Companion to `qam_rx_port_plan.md`, whose sections 7 to 9 hold the results (checks, thresholds,
timing, utilization). This file keeps what was learned on the way: the traps, the wrong first
tries, and how the pieces were checked, so the next change to the receiver does not rediscover them.
Branch `feat/dvbt-qam-rx`, December 2026.

## 1. Reference and verification approach

- **Independent reference first.** Every RTL piece was checked against GNU Radio gr-dtv, not only
  against our own transmitter. Our TX and RX share authors and could share a mistake (bit order,
  interleaver direction) and still agree with each other. gr-dtv caught nothing wrong in the end,
  but it made the bit order and the interleaver direction facts instead of assumptions.
- **Three layers of checks**, cheapest first:
  1. Python soft-bit model (`sim/dvbt_qam_softbits_ref.py`): LLR signs against gr-dtv's bit
     deinterleaver output and against gr-dtv TX's own coded bits.
  2. Golden vectors (`sim/grdtv/make_qam_vectors.py`) with `sim/tb_qam_vectors.cpp`: the demapper
     and the symbol/bit deinterleaver RTL are compared bit for bit, one TPS frame per case.
  3. Full receiver bench (`tb_dvbt_rx_axi`, HW FEC): TS packets out, 0 bad, in every mode, also
     with gr-dtv's transmitter as the source.
- **Bit-exact integer model.** The Python model has a float and an integer path. The integer path
  reproduces the RTL's shift-add threshold, clamp and scaling, so a vector mismatch points at the
  RTL and not at a rounding difference.

## 2. Findings about the standard and the reference

- **gr-dtv TX's first OFDM symbol is invalid**: its data cells are off the constellation grid.
  gr-dtv's own receiver never decodes it (it drops the first frames while acquiring). Checks that
  compare coded bits start at symbol 1, and MER numbers from gr-dtv IQ exclude symbol 0.
- **Threshold unit**: with H the raw scattered-pilot estimate (the 4/3 boost left in, as
  `pilot_eq.v` has it), the per-axis decision step is u = 0.75 |H|^2 / sqrt(10) (16-QAM) or
  / sqrt(42) (64-QAM). The shift-add form, T = 2u:
  16-QAM T = hh/2 - hh/32 + hh/256, 64-QAM T = hh/4 - hh/64 - hh/256 (within 0.5 %, no DSP).
- **Bit interleaver direction**: the standard gives the forward offsets {0, 63, 105, 42, 21, 84};
  the receiver needs the gather (inverse) offsets {0, 63, 21, 84, 105, 42}. Demux order is
  b0 b2 b4 b1 b3 b5 (64-QAM), b0 b2 b1 b3 (16-QAM), b0 b1 (QPSK). Getting the inverse wrong
  still decodes nothing at all, so it is easy to spot, but only with an independent reference
  does one know which side is wrong.
- **Symbol interleaver**: an even symbol's carrier q came from slot H_inv(q), an odd symbol's from
  H(q). Doing both on the write side with one slot ROM ({w / 126, w % 126}) keeps the read side a
  plain sequential walk, which the FEC serializer needs.

## 3. RTL lessons

- **FEC serializer throughput.** The first serializer, with a one-word prefetch, delivered one
  group every 3 FEC clocks. That overflowed the FIFO even on QPSK at the bench's 2x FEC clock,
  so it was a design error, not a QAM load problem. A 2-word queue (read the FIFO whenever fewer
  than 2 words are waiting) gives one soft pair per FEC clock in every mode.
- **FEC clock headroom.** 64-QAM 7/8 needs 7938 Viterbi steps per 2K symbol. The board's FEC clock
  (50 MHz, 7.3x the sample clock) has room; the bench at 2x does not. QAM bench runs use 5x.
  An overflow shows in STATUS[26]; check it in any new bench case.
- **LLR scaling before the Viterbi input.** The AGC holds mean |Z| for QPSK; QAM's decision
  step is smaller, so QAM gets 2^k more gain (k = 1 for 16-QAM, 2 for 64-QAM). A further x2 helps
  at code rates 3/4 to 7/8 and hurts at 1/2 and 2/3, so the extra gain follows the configured code
  rate (`llr_hi_rate`). This was found by SNR sweeps, not by theory: run `sim/snr_sweep.sh` again
  after any change to the soft-bit path. Swept again with the 4-bit, 128-step decoder (x4 at the
  high rates, x2 at all rates): the same setting is still the best.
- **At 7/8 the traceback, not the 3-bit input, was the limit.** 16-QAM 7/8 was 1.9 dB and
  64-QAM 7/8 about 2 dB above the ETSI Gaussian thresholds. Going to a 4-bit input alone gained
  only 0 to 0.5 dB in the RTL bench. A C model of the inner code (`vitsim`, see section 13 of the
  port plan) showed why: the traceback ran 64 steps from state 0, so bits were decided 64 to 127
  steps back, and at 7/8 (6 of every 14 mother bits punctured) the survivors have not merged by
  then. With unquantized input that alone put 64-QAM 7/8 more than 1.3 dB above an ideal decoder.
  128-step blocks and traceback (decided 128 to 255 steps back) plus 4-bit input bring 16-QAM 7/8
  and 64-QAM 7/8 within 0.9 and 0.7 dB of ETSI, 1 and 1.5 dB better than before. Starting the
  traceback from the best state would also work but needs a 64-way compare tree.
- **gr-dtv is not the bar at 7/8**: on the same noisy signals gr-dtv (hard-decision Viterbi) needs
  16.0 dB (16-QAM 7/8) and 22.0 dB (64-QAM 7/8) SNR; the RTL now needs 14.0 and 20.0 dB.
- **MER on QAM** needs a per-axis slicer to the constellation's levels (d = 1, 3, 5, 7) with the
  sums weighted by d; then the QPSK formula MER = ZH^2 / (2 ZZ HH - ZH^2) holds unchanged.
  It reads about 1 dB under the SNR as on QPSK.
- **MER bench windows**: at 2 MHz bandwidth the decimator filters out-of-band noise, so MER reads
  about 4.8 dB above the set SNR; at GI 1/8 it reads about 1.5 dB lower (on QPSK too). These cases
  are reported, not pass/fail; the pass window is checked at 6 MHz, GI 1/32 only.
- **Guard interval and the FFT window** (88fbe6f): gi_sync started the FFT window GI/8 samples
  before the end of the guard interval (up to 64 samples at GI 1/4). An early start of d samples
  turns carrier k by 2 pi k d / 2048, and pilot_eq interpolates the channel between scattered
  pilots 12 carriers apart within one symbol, so the estimate was off by up to 2.4 rad between
  pilots. QPSK and 16-QAM hid it in their margin; 64-QAM at GI 1/4 read 11 dB MER at 25 dB SNR
  and never locked. It showed only on the air (the LibreSDR repeating 6 MHz 64-QAM GI 1/4): the
  QAM bench had used GI 1/32 everywhere except one 16-QAM case at GI 1/8. A B210 capture of the
  real signal run through the RTL bench, next to gr-dtv on the same capture, separated receiver
  from RF in minutes. Now 8 samples at every GI. Bench every new mode at every guard interval.
- **Constellation change without reset**: CTRL[15:14] takes effect at the next symbol and the FEC
  search flushes when the bits per group change. The daemon sets it with the code rate from TPS.
- **Verilator lint**: function calls with blocking assignments inside always blocks raise
  BLKSEQ; moving them to continuous wires (as in the MER slicer) keeps the build warning-free.

## 4. Tooling traps

- **Verilator 5.020** sometimes aborts with "Internal Error: attempted to destroy locked Thread
  Pool" on a model that builds fine when rerun. `run_checks.sh` and `snr_sweep.sh` retry a failed
  build once (`vb()`); clear the obj directory if a retry also fails.
- **CRLF checkouts**: a Windows checkout (core.autocrlf=true) gives CRLF shell scripts that bash
  rejects. Run them from a WSL/Linux checkout or from an LF copy, and do not commit the copy.
- **Git Bash path mangling**: Git Bash rewrites `/root/...` arguments to `wsl.exe` into Windows
  paths. Drive WSL from PowerShell.
- **Vivado 2023.2** runs only when launched from PowerShell through `C:\msys64\usr\bin\bash.exe`;
  from Git Bash it exits silently.
- **Vivado IP cache hides submodule changes**: the DVB-T RX block is synthesized out of context
  and cached in `maia-sdr/maia-hdl/adi-hdl/ipcache`. A change to a submodule only (here
  `gi_sync.v`) still hit the cache ("Using cached IP synthesis design for IP system_dvbt_rx_0_0"):
  the build met timing and produced a bitstream bit-for-bit equal to the old one. After any RTL
  change, compare `system_top.bin` (not `.bit`, whose header carries the date) with the previous
  build's, check the synth log for that line, and move the `ipcache` entries whose `.xci` names
  `system_dvbt_rx_0_0` out of the way before building.
- **Stopping a build**: killing the bash that runs `build_bitstream.sh` leaves Vivado running.
  A second build in the same folder then fails (`Failed to create Customization object ...`)
  or races the orphan. Stop the whole process tree (`taskkill /T /F` on the `cmd.exe` parent of
  `vivado.exe`) and check no `vivado.exe` is left before starting again.
- **FFT window backoff vs pilot spacing** (found on the air, 88fbe6f): see the guard interval
  item in section 3.
- **Board file copies**: the boards have no sftp-server, so PuTTY `pscp` needs `-scp` (legacy
  protocol). `plink`/`pscp` take the host key with `-hostkey SHA256:...` (read it with
  `ssh-keyscan -t ed25519 <ip> | ssh-keygen -lf -`).
- **Ramdisk inspection**: `uramdisk.image.xz` has a 64-byte U-Boot header and `/etc/os-release` is
  a symlink: `tail -c +65 uramdisk.image.xz | xz -dc | cpio -i -d usr/lib/os-release`.

## 5. Loading a test image on a board (as done on the PlutoSky R2 at .158)

The `*_dvbt` images carry `dvbt_fwupdate` (see `doc/dvbt_fwupdate.md`), whose trial-boot path
gives an automatic rollback, so a hand-loaded test image goes through the same mechanism:

1. `devmem 0x43C40000` must read 0 (TX idle). Note `/boot` free space (about 115 MB card
   partition; the updater's `dvbt_update/backup` holds the previous image).
2. Copy every file being replaced (and the old `dvbt_update/backup`) to the PC; compare md5s.
3. Copy only the changed files (`uImage`, `uramdisk.image.xz`, `uEnv.txt`, `system_top.bin`,
   `dvbt_top.bin`; never `BOOT.bin`, which cannot be rolled back) to `/boot/dvbt_update/staging`,
   check each md5 against the build's list.
4. Write `/boot/dvbt_update/pending` in the format `install_staged` uses (build, version,
   os_version = the new rootfs VERSION, from_version, files, added), remove `tried`, move the
   current files to `dvbt_update/backup` and the staged ones into `/boot`, `sync`.
5. Check TX idle again, reboot. U-Boot marks `tried` and boots the new image; `boot_check` confirms
   it after 60 s of good health (TX core and daemons up, port 8089, update server reachable) and
   records it in `installed.json`. If the new image never comes up, the next boot loads the
   backup; if it comes up unhealthy for 600 s, it restores the backup and reboots.

Keep the official build number in `pending` (the test image is not a newer official build), so the
next signed update from the server is still offered.
