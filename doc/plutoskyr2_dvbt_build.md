# Building and loading the PlutoSky R2 DVB-T firmware (Windows workstation)

How the `plutoskyr2_dvbt` image and its FPGA bitstream are built and put on a board from the
Windows workstation used for this branch. Paths are that machine's; the steps apply anywhere.
Read this before starting a build: each trap listed here has cost a failed attempt.

## Where things are

| What | Where |
|---|---|
| Vivado 2023.2 | `D:\Xilinx\Vivado\2023.2` (on **D:**; `C:\Xilinx` holds only Vivado_Lab) |
| Bitstream build folders | `D:\Xilinx\build\<name>\`: a `run_*.sh`, a maia-sdr checkout, a Python venv, an output folder, the build log |
| Reference PlutoSky build | `D:\Xilinx\build\ww7ats-plutoskyr2` (1 Dec 2026, produced the first `dvbt.xsa`; keep it untouched) |
| MSYS2 (has `make`) | `C:\msys64` |
| Buildroot tree | WSL (root): `/root/tezuka`, output in `/root/tezuka/output/plutoskyr2_dvbt` |
| FPGA sources | `fpga/dvbt` (see its README) |

## 1. FPGA bitstream (only when `fpga/dvbt` changed)

### Set up a build folder

Start from the reference build so the maia-sdr IP cores are reused, and leave the reference intact:

```bash
N=/d/Xilinx/build/<new-name>
mkdir -p $N/out
cd /d/Xilinx/build/ww7ats-plutoskyr2
tar -cf - --exclude='maia-sdr/maia-hdl/projects/tezuka/plutoskyr2.*' \
    --exclude='maia-sdr/maia-hdl/projects/tezuka/plutoskyr2_vivado.log' maia-sdr | (cd $N && tar -xf -)
# the sources, with LF line endings (see traps)
git -c core.autocrlf=false archive --format=tar <commit> fpga/dvbt | (cd $N && tar -xf - && mv fpga/dvbt dvbt && rmdir fpga)
```

Python venv, the same packages as the reference build, with maia-hdl from **this** folder's checkout:

```bash
/c/Users/cpico/miniconda3/python.exe -m venv "$(cygpath -w $N/venv)"
$N/venv/Scripts/python.exe -m pip install amaranth==0.5.10 amaranth-yosys==0.50.0.0.post130 numpy==2.5.5 scipy==1.18.1
$N/venv/Scripts/python.exe -m pip install --no-deps -e "$(cygpath -w $N/maia-sdr/maia-hdl)"
cp $N/venv/Scripts/python.exe $N/venv/Scripts/python3.exe     # the scripts call python3
```

Run script `$N/run_skyr2.sh` (LF line endings):

```bash
#!/usr/bin/env bash
export PATH="/d/Xilinx/build/<new-name>/venv/Scripts:/usr/bin:/c/Windows/System32:/c/Windows"
export COMSPEC='C:\Windows\system32\cmd.exe'
export MAIA_REF=ba62a78            # maia-sdr commit of the current dvbt.xsa
export BOARD=plutoskyr2
export OUT_DIR=/d/Xilinx/build/<new-name>/out
export VIVADO_BIN=/d/Xilinx/Vivado/2023.2/bin
cd /d/Xilinx/build/<new-name>/dvbt
date
/usr/bin/bash scripts/build_bitstream.sh /d/Xilinx/build/<new-name>/maia-sdr
rc=$?; date; echo "EXIT=$rc"
```

### Launch it from PowerShell, through MSYS2 bash

First remove any stale project folders (`plutoskyr2.cache .gen .hw .ip_user_files .srcs .runs .sdk .xpr`
and `.Xil` under `maia-sdr/maia-hdl/projects/tezuka`). Then, in **PowerShell** (in the background, it
takes about an hour):

```powershell
& C:\msys64\usr\bin\bash.exe -c "export PATH=/usr/bin:`$PATH; /usr/bin/bash /d/Xilinx/build/<new-name>/run_skyr2.sh > /d/Xilinx/build/<new-name>/build.log 2>&1"
```

Let bash do the redirect; do not pipe through PowerShell `*>`. A few minutes in, check that
`maia-sdr/maia-hdl/ip/dvbs2rx/dvbs2rx/vivado.log` has a fresh timestamp: that is the step that fails
silently when the launch is wrong.

### Check and install the result

- `out/timing_impl.log` must say "All user specified timing constraints are met" (current dvbt.xsa:
  WNS +0.100 ns, WHS +0.049 ns; LUT 81.5 %, DSP 85.5 %, BRAM 72.9 %; the other boards are in `fpga/dvbt/README.md`).
- `out/system_top.bin` can be copied to `/boot/system_top.bin` on a board for a quick test (keep the old one).
- For the image, copy `maia-sdr/maia-hdl/projects/tezuka/plutoskyr2.sdk/system_top.xsa` over
  `board/tezuka/plutoskyr2/bitstream/dvbt.xsa`, commit it, and rebuild the image.

## 2. Firmware image (Buildroot in WSL)

The WSL tree's `origin` is an old local copy, so take the branch straight from GitHub:

```bash
cd /root/tezuka
git fetch https://github.com/cpicoto/tezuka_fw feat/plutoskyr2-dvbt
git merge --ff-only FETCH_HEAD
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin   # Windows PATH entries break Buildroot
make -C output/plutoskyr2_dvbt dvbt-rebuild all > build.log 2>&1         # incremental, a few minutes
```

After a change to the bitstream also run `make -C output/plutoskyr2_dvbt board-fpga-reconfigure` first.
`./build.sh plutoskyr2_dvbt` is the full build. Check `images/tezuka.zip` was rewritten and
`target/etc/os-release` shows the expected `VERSION` (`-dirty` means uncommitted changes went in).

## 3. Loading a board (SD boot, over SSH)

Boards are root/analog over SSH; the ramdisk regenerates its SSH host key on every boot, so expect a new
key each time (PuTTY: `plink -batch -hostkey <fingerprint>`, `pscp -scp`; dropbear has no SFTP).

**With a `uEnv.txt` older than v0.3.24-dvbt.10 on the card, power the board from a charger, not from a PC, before any
restart.** The USB cable is also the board's power supply. On a PC such a board can hang in the U-Boot menu and look
dead; see "Only the PWR light is on" below. The first restart after installing the new files already uses the new one.

1. Mute check: both `out_voltage*_hardwaregain` at -89 dB and `out_altvoltage1_TX_LO_powerdown` = 1.
2. Compare the md5 of the files in `images/tezuka.zip` (`sdimg/`) with `/boot` on the board; copy only
   what changed. Usually `uEnv.txt`, `uImage` and `uramdisk.image.xz`; a board on an older release
   needs the full set (`BOOT.bin devicetree.dtb dvbt_top.bin system_top.bin tezuka_top.bin uEnv.txt
   uImage uramdisk.image.xz overclock/*`). Back up the board's files first.
3. Copy into `/boot/staging/`, check the md5 there, then `mv` each file into `/boot`, `sync`, remove
   `staging`, and `reboot` as a separate command (a reboot chained after other commands may not run).
4. After boot: `VERSION` in `/etc/os-release`, the mute state again, `netstat -ltn` (TX TS input on
   TCP 5000, MQTT on 9001/9002), and `devmem 0x43C30020` for the RX `CAP_VER` (`0x0006007F` with 16/64-QAM; `0x0006003F` with all code rates; `0x0006001F` with MER and TPS;
   `0x0006000F` with MER only).

A board that ran an older DVB-T install may have `/mnt/jffs2/autorun.sh` (a `LIBRESDR-DVBT` block) that
copies old daemons and pages from `/boot/dvbt` over the image's at every boot and kills mosquitto. Rename
it (for example to `autorun.sh.dvbt-old`) once the image's own DVB-T is wanted; only with the owner's OK.

### Only the PWR light is on after a restart

Seen twice on a PlutoSky R2 on 15 Dec 2026 (issue 69). The board was not dead and the SD card was fine: U-Boot had
started from the card, drawn its menu and stopped in the countdown. Its console goes to USB as well
(`stdout=serial@e0001000,usbacm` in `board/tezuka/common/uboot-env.txt`), and the link to the PC gave only errors
(`EP0/in FAIL`). DVB-T images with the fix for issue 69 leave USB out of `stdin`, `stdout` and `stderr` in `uEnv.txt`
(`postimage-dvbt.sh`), so their menu shows on the serial port only. Tested on 15 Dec 2026 with v0.3.24-dvbt.10 on a
PlutoSky R2 powered by a PC: 10 of 10 software restarts and one power-on came up without a hang. How often the old
setting hung was never measured, so this supports the fix but does not prove it. With an older `uEnv.txt` on the card, check this before suspecting the card, the power supply or the board:

1. On the PC look for the USB device `VID_0000&PID_0000`, "USB download gadget", and its serial port (Windows:
   `Get-PnpDevice -PresentOnly | Where-Object InstanceId -match 'VID_0000'`).
2. Open that port at 115200 with DTR on and read for about 15 s: the U-Boot menu appears. Send one Enter for
   "Boot normaly". Linux was on the network about 25 s later.
3. Or move the USB cable from the PC to a charger, which also restarts the board (expected to work, not tested yet).

From v0.3.24-dvbt.14 the DVB-T images skip the menu (`bootdelay=0` in `uEnv.txt`): it waited 10 s, and any character
on the serial port ended the countdown for good. Seen again on 27 Dec 2026 on a board without USB data, so USB is not
the only way to stay there; that this was the cause is not proven. To have the menu, set `bootdelay=10` on the card.

## Traps that already cost a build

- **Vivado looks missing**: it is on D:, see the table above.
- **Launched from Git Bash**: Vivado prints nothing and exits; the build dies about 30 s in at the
  maia-sdr `dvbs2rx` IP core (`make: *** [Makefile:9: dvbs2rx] Error 1`). Launch from PowerShell as above.
- **`make` not found**: Git Bash has no make; the build needs MSYS2's `/usr/bin`.
- **CRLF scripts**: `git archive` in a clone with `core.autocrlf=true` exports CRLF files and the shell
  scripts fail. Use `git -c core.autocrlf=false archive`.
- **"python3 imports maia_hdl from <other folder>"**: the venv's editable maia-hdl must point at the
  build folder's own checkout; give each build folder its own venv.
- **"python3 needs amaranth"**: a fresh Windows venv has no `python3.exe`; MSYS2's python3 is found
  instead. Copy `python.exe` to `python3.exe` in `venv/Scripts`.
- **WSL Buildroot "PATH contains spaces"**: export the clean PATH shown above.
