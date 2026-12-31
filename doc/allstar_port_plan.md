# AllStarLink node on the DVB-T boards: port plan

Status: plan for review. Nothing is built, no package exists yet, no board was
touched. Branch `claude/allstar-arm-node-0c79fe`, cut from
`origin/feat/plutoskyr2-dvbt` at `043f526`.

## Decisions so far (user, 11 Dec 2026)

- **Code base: ASL3**, built for 32-bit ARM (question 1 closed).
- **AllStar and DVB-T run at the same time** on the same board. Read as: one
  firmware image carries both; the separate `*_dvbt_asl` defconfig is a
  development convenience only (question 4, wording to be confirmed).
- **USB radio interface** (question 5): first left out, added later as `RADIO=usb`
  with `chan_simpleusb`: `doc/allstar_usb_radio.md`. `chan_usbradio` is not built.
- **Extras wanted** (question 8): EchoLink, autopatch and TTS. See section 7a.
- Still open: questions 2, 3, 6, 7 and 9, each with a recommended answer in
  section 10.

## Results so far (11-12 Dec 2026)

Phase 1 (build) is done and the part of phase 2 that needs no board is done.
All of it in WSL, in a separate clone (`/root/tezuka-asl`); no board touched,
nothing pushed.

| Check | Result |
|---|---|
| Asterisk in this Buildroot (2026.05.2) | 22.10.1, the exact release ASL3 pairs with `app_rpt` 3.10.9 |
| Cross-build for armv7 hard-float | `app_rpt.so`, `chan_usrp.so`, `chan_echolink.so`, `res_rpt_http_registrations.so` build and link; `file` reports ELF 32-bit ARM EABI5; every symbol resolves against the Asterisk binary and libcurl |
| 32-bit problems the compiler can see | Two, both a 64-bit `time_t` printed with `%ld` in `app_rpt.c`; fixed by `0001-app_rpt-print-time_t-differences-portably.patch`. Zero warnings after the patch with `-Wall` |
| Timing without DAHDI | `res_timing_timerfd` is built (the package turns it on) and `timing test` under emulation gives 50 ticks in 1000 ms |
| Asterisk modules in the image | 59 (55 of Asterisk's about 310, chosen with menuselect from `modules.keep`, plus the 4 ASL3 ones) |
| Ramdisk (`uramdisk.image.xz`) | **32.64 MB** with the node, 25.89 MB without: **+6.75 MB**. (Asterisk's music-on-hold files alone would have added 13.9 MB more; they are switched off.) |
| Root filesystem unpacked (RAM) | 91 MB with the node, 72 MB without: +19 MB |
| `/boot` during an update | image 45.9 MB + staged 37.3 MB + backup 37.3 MB = 120.5 MB: over the 118 MB card unless the updater drops the old backup first (it does when space is short; then 83 MB). Risk 2 stands. |
| Starts as a node (emulated) | Under `qemu-arm` user mode with ASL3's stock configs: `app_rpt` loads, node 1999 runs as a hub on `Local/pseudo`, clean stop |
| Linking (emulated) | Two emulated nodes on localhost: `ilink 3` gives `ESTABLISHED` on both sides (OUT on one, IN on the other), unlink works |

### Update, 28-29 Dec 2026

The branch was merged up with `feat/plutoskyr2-dvbt` (hardening flags, trimmed
ffmpeg) and rebuilt, and validation tests were added: `tools/asl3/`, described
in `doc/allstar_validation.md`. 71 checks at that point, all passing on the build machine.

| Check | Result |
|---|---|
| Ramdisk now | **27.8 MB** with the node; boot files 43.3 MB; root filesystem 79 MB unpacked. Two copies of the boot files fit the 118 MB `/boot`, three do not, so an update on that card cannot also keep a backup on it. The sizes in the table above are from 12 Dec. |
| Hardening | The node modules follow the image's options: full RELRO, stack protection, fortified libc calls. Still zero compiler warnings. |
| ASL3's patches to Asterisk | **Found by the tests.** On Buildroot's stock Asterisk a node ignored the `rxchannel` in its own stanza and kept the template's. ASL3's Asterisk package patches the configuration reader; its four `config_c_*` patches for 22.8 and later are now applied (`package/asl3-app-rpt/asterisk-patches/`). The 12 Dec emulation runs did not show it because the test node used the template's channel anyway. |
| `chan_usrp` | The stock `modules.conf` has `noload = chan_usrp.so`; the node's own module list (phase 3) must load it. It listens on all interfaces, unless its peer address starts with 127: then on 127.0.0.1 only (corrected on 29 Dec, phase 4 needs no firewall and no patch). |
| Audio through a link (emulated) | A keyed 1 kHz tone sent into node 1999 over `chan_usrp` comes out of node 1998 over `chan_usrp`, across an IAX2 link: 200 frames sent, about 205 frames with the tone received. This is the path the DVB-T audio bridge will use. |

Phase 4, the direction from AllStar to DVB-T, was also written on 29 Dec 2026:
`asl_dvbt_bridge` in `package/asl3-node/src`, "link audio" in `dvbt_mux.h`,
`DVBT_AUDIO` in `node.conf`. It follows the recommended answers 3i and 3iii in
section 10: the sound has an input of its own in the multiplexer, so a PC can go
on using the aux port, and it never keys the transmitter. What differs from the
drawing in section 5: the bridge sends bare MPEG audio frames, not a transport
stream, and the multiplexer stamps them with the clock of the signal they join.

The direction from DVB-T to AllStar was left out at first, because a plain on/off
setting would send every received user, flagged or not. You asked for it later on
29 Dec 2026, configurable and with an API, and it is built that way
(`asl_dvbt_rx`, `DVBT_RX_AUDIO`, "DVB-T sound to AllStar" in
`doc/allstar_node.md`): off by default, then only callsigns on the board's list,
or the one a paired program names for a limited time. The board takes the
callsign from the received signal, and a signal without one never passes. There
is no setting for everybody.

Later on 29 Dec 2026, a LibreSDR variant was added, `libre_dvbt_asl`, so the
board test can run on .156 before the on-air PlutoSky. In the evening
`fishball7020_dvbt_asl` followed (ramdisk 28.2 MB, boot files 47.5 MB); with
`main` merged the other two are at 29.8 and 29.6 MB, 46.3 and 46.0 MB. Both variants now pass
all 75 checks.

| Check | Result |
|---|---|
| Missing DVB-T2 decoder file | **Found while adding the variant, fixed.** `package/dvbt/dvbt.mk` picks the board's DVB-T2 hardware decoder file from the defconfig name and did not know names ending in `_dvbt_asl`, so node images built before this lack `dvbt2_rx_top.bin.xz`. `test_image.sh` now compares the file. |
| Sizes with that file | Ramdisk 29.1 MB (LibreSDR) and 29.0 MB (PlutoSky R2), boot files 45.7 and 45.6 MB. These replace the figures in the table above; two copies still fit a 118 MB `/boot`, three do not. |

Phase 3, the part that needs no board and no node number, was written on
29 Dec 2026: `package/asl3-node`, described in `doc/allstar_node.md`. What
differs from section 3 below: Asterisk runs as its own user, not root; its
files are in `/run/asl3`, which other users cannot plant files in, not `/tmp`;
the manager port is off (the dashboard page does without it), so `node.conf` has
no AMI secret; `chan_usrp` is not loaded until phase 4; and the shared public
logins of ASL3's stock `iax.conf` are left out. The announcement sounds come
from the `asl3-asterisk` repository, because the archive ASL3's own installer
points at no longer exists. Still open in phase 3: registration with a real
number, a link to a real node, a real boot, and a firmware update. With the
sounds the ramdisk is 29.6 MB (LibreSDR) and 29.5 MB (PlutoSky R2), boot files
46.1 and 46.0 MB; two copies still fit a 118 MB `/boot`. 129 checks pass on
each image.

Not covered by emulation, so still to do on a board (needs your OK): real
memory and CPU figures, audio quality on a real link, registration with a
real node number, a 24 h soak. The resident size seen under emulation
(52 MB) is the emulator's, not Asterisk's.

What is in the tree: `package/asl3-app-rpt/` (package, hash file, the patch,
`Makefile.modules`, `modules.keep`), `configs/plutoskyr2_dvbt_asl_defconfig`
and `configs/libre_dvbt_asl_defconfig`, one line in `Config.in`, one per
variant in `boards.json`, and the tests in `tools/asl3/`.

Goal: run a full AllStarLink node (Asterisk with `app_rpt`, its channel
drivers and the node's supporting services) on the two Cortex-A9 cores of the
`*_dvbt` boards, next to the DVB-T receiver, transmitter and repeater.

How to read the facts below: **measured** = read from this tree or from the
existing WSL build outputs on 11 Dec 2026; **upstream** = read on the
project's own repository or documentation page that day (URL given);
**estimate** = not measured yet, with the phase that measures it.

## 1. Which AllStar code base

### Recommendation: current ASL3 (`app_rpt` 3.10.x on Asterisk 22 LTS)

| Candidate | State | Verdict |
|---|---|---|
| **ASL3**: `AllStarLink/app_rpt` (GPL-2.0) on Asterisk 22 LTS | Maintained. Latest `app_rpt` 3.10.9, packaged as `22.10.1+asl3-3.10.9-1`. No kernel module since 3.8. | **Port this.** |
| ASL 1.x / 2.0 beta: `OldASLRepo/Asterisk` (Asterisk 1.4.23pre fork, GPL-2.0) | Unmaintained. Needs DAHDI kernel modules. This is the tree that shipped armhf Raspberry Pi 2/3 images. | No: 2009-era Asterisk against GCC 15, glibc with 64-bit `time_t` and OpenSSL 3, plus an out-of-tree kernel module that does not build on 6.12. |
| HamVoIP | armhf binaries only; source not published. | No: nothing to port, and the licence position is disputed. |

Why ASL3 even though "32 bits" suggests the old armhf images:

- **No DAHDI.** `app_rpt` PR #865 (merged 16 Feb 2026, released as 3.8.3 on
  9 Apr 2026) replaced the DAHDI pseudo channels with Local channels and the
  softmix bridge. The sample `modules.conf` now has
  `load = res_timing_timerfd.so`, `noload = res_timing_dahdi.so`,
  `noload = chan_dahdi.so`, `require = bridge_softmix.so`. Hub nodes use
  `rxchannel = Local/pseudo`. (upstream:
  https://github.com/AllStarLink/app_rpt/pull/865 and
  `configs/rpt/modules.conf`)
- **Buildroot already packages the exact Asterisk release.** This tree pins
  Buildroot 2026.05.2, whose `asterisk` package is **22.10.1** (measured:
  `make printvars VARS=ASTERISK_VERSION`), the very release ASL3 pairs with
  `app_rpt` 3.10.9 (`22.10.1+asl3-3.10.9`).
- **`app_rpt` is an overlay, not a fork.** Its `rpt_install.sh` copies
  `apps/`, `channels/` (with `xpmr/`), `res/`, `utils/` and headers into a
  stock Asterisk tree and applies four small `Makefile.diff` patches. A
  Buildroot package can do exactly that.

The cost of this choice: **ASL3 does not support 32-bit ARM.** The install
documentation says "the project does not support armv7l/armhf platforms" and
ships amd64 and arm64 packages only (upstream:
https://allstarlink.github.io/install/debian/install/). No known 32-bit bug
was found in the issue tracker, which means untested rather than working. Any
32-bit fix (format strings, `time_t`, pointer-size assumptions) is ours to
write and, ideally, to send upstream. Asterisk itself is routinely built for
armv7 by Buildroot and OpenWrt, so the exposure is the `app_rpt` code only.

### Is there local "32 bits allstar" code?

Looked under `C:\Users\cpico\source\repos`. Nothing there is AllStar node
source:

- `iaxrpt`, `iaxclient`, `iaxclient_2`, `iaxwrap`, `iax64test`, `IAXTestApp`:
  IAX **client** code (the Windows side that HiDesReceiver uses).
- `Aursinc-AllStar-Node`: SA818 radio-module programming tools for an Aursinc
  node, no Asterisk source.
- `allstar-pages`: empty.

So the plan fetches ASL3 from `github.com/AllStarLink/app_rpt` and Asterisk
from `downloads.asterisk.org` (through Buildroot's own package). If "32 bits
allstar code" meant a specific tree you have elsewhere, say so (open
question 1).

## 2. The target

Measured from `configs/plutoskyr2_dvbt_defconfig` (the other two `*_dvbt`
defconfigs follow it) and from `/root/tezuka/output/plutoskyr2_dvbt` and
`/root/tezuka-qam/output/libre_dvbt` in WSL:

| Item | Value |
|---|---|
| CPU | Zynq-7000, 2 x Cortex-A9, NEON, hard-float (`BR2_cortex_a9`, `BR2_ARM_FPU_NEON`) |
| Toolchain | Bootlin external, armv7-eabihf, **glibc**, bleeding-edge (GCC 15), C++ and wchar present |
| `time_t` | 64-bit (`BR2_TIME_BITS_64=y`) |
| Kernel | ADI Linux 6.12, `CONFIG_HZ=1000`, `HIGH_RES_TIMERS=y`, `TIMERFD=y`, `PREEMPT=y`, `MODULES=y` |
| Kernel, USB audio | `SND_USB_AUDIO=y`, `HIDRAW=y`, `USB_HIDDEV=y` already built in; USB port is `dr_mode = "otg"` on all three boards |
| Libraries already in the image | OpenSSL 3, libcurl 4.8 (+ `curl`), libxml2, libuuid, ncurses, libusb-1.0, libstdc++, ffmpeg (libavcodec 60), CA certificates |
| Already running | chronyd, avahi, dropbear, mosquitto, the DVB-T daemons, maia-httpd, iiod |
| Not in the image | Python, Perl, alsa-lib, sqlite, jansson, libedit, portaudio, systemd |

Two things differ from the brief and matter:

- **The root filesystem is not squashfs.** It is an initramfs
  (`uramdisk.image.xz`, cpio + xz, `CONFIG_SQUASHFS` is not set). It is
  writable but lives entirely in RAM and is rebuilt at every boot. So every
  megabyte Asterisk installs costs RAM as well as `/boot` space, and anything
  written outside `/boot` or `/mnt/jffs2` is lost on reboot.
- **RAM is not the same on the three boards.** PlutoSky R2 and LibreSDR have
  1 GiB (`reg = <0 0x40000000>`); the Pluto+ has 512 MiB (`0x20000000`). On
  the PlutoSky R2 device tree 256 MiB is reserved `no-map` for the maia-sdr
  recorder, leaving about 768 MiB for Linux.

### Budget (measured where possible)

| Item | Today | With AllStar (estimate) |
|---|---|---|
| Root filesystem, unpacked (in RAM) | 72 MB (`usr/lib` 39, `usr/bin` 7, modules 5, `/root` 7) | +15 to +25 MB |
| `uramdisk.image.xz` | 25.9 MB | +5 to +9 MB |
| `/boot` content of one image (`sdimg/`) | 39 MB | 44 to 48 MB |
| Asterisk resident memory | - | 30 to 60 MB with a trimmed module set |

`/boot` is the tight one. Besides the running image (39 MB) the firmware
updater stages the new `uImage`, `uramdisk.image.xz` and `uEnv.txt` (about
31 MB today) in `/boot/dvbt_update/staging` and keeps the previous ones in
`backup/` (`doc/dvbt_fwupdate.md`, which records 56 MB free on the PlutoSky
R2 card). On the 118 MB partition that is 39 + 31 + 31 = 101 MB today. With a
ramdisk 9 MB larger it becomes 48 + 40 + 40 = 128 MB: it no longer fits with
an old backup present, and works only because the updater deletes the
previous backup when space is short (then 88 MB at the peak). So the node
fits, but the margin for a second growth is gone. This is risk 2 below and is
measured in phase 1 before anything is installed.

Not measured yet, because it needs a board: free RAM and idle CPU with the
DVB-T stack running. Both come from `free` and `GET /api/perf`, read-only,
with your OK (open question 6).

AllStarLink's own minimum is 512 MB RAM and one CPU (upstream install docs),
written for a full Debian system; a trimmed Asterisk needs far less.

## 3. Packaging

House style follows `package/dvbt/` (`Config.in`, `.mk`, init script).

### Packages

| Package | What it is |
|---|---|
| Buildroot `asterisk` (unchanged package) | Asterisk 22.x. Selects jansson, libcurl, libedit, libilbc, libpjsip, libxml2, openssl, sqlite, libuuid (upstream `Config.in`). Requires glibc or uClibc: fine here. |
| `package/asl3-app-rpt/` (new, in this tree, **built in phase 1**) | Fetches `app_rpt` at a pinned tag with a hash and builds the modules out of tree against the Asterisk build directory's headers (`Makefile.modules`). Installs `app_rpt.so`, `chan_usrp.so`, `chan_echolink.so`, `res_rpt_http_registrations.so`. The `rpt` sounds come in phase 3, `res_usbradio.so` and `chan_simpleusb.so` came later, for `RADIO=usb`. Licence GPL-2.0. |
| `package/asl3-node/` (new, phase 3) | `S98allstar` init script, `asl_node` runner, config templates, ASL3's announcement sounds. Later: the status/control helper (section 7) and the DVB-T audio bridge (section 5). |

Two Buildroot details, as settled in phase 1:

- Buildroot's `asterisk.mk` passes `--without-timerfd`, and `app_rpt` wants
  `res_timing_timerfd` now that DAHDI is gone. No private copy of the
  Asterisk package was needed (an earlier draft of this plan proposed one):
  `external.mk` includes this tree's `package/*/*.mk` after Buildroot's own
  packages, so `asl3-app-rpt.mk` appends `--with-timerfd` to
  `ASTERISK_CONF_OPTS` and adds a post-configure hook that runs Asterisk's
  `menuselect` to build only the modules listed in `modules.keep`. Both
  apply only when `BR2_PACKAGE_ASL3_APP_RPT=y`. One consequence: no helper
  file in a package directory may be named `*.mk`, or Buildroot includes it.
- `chan_simpleusb` / `chan_usbradio` moved to libusb-1.0 and PortAudio in
  3.10.x, so `chan_simpleusb` brings alsa-lib and portaudio into the image.

### Where it is enabled

The option `BR2_PACKAGE_ASL3_APP_RPT` (and later `BR2_PACKAGE_ASL3_NODE`),
**off in every existing defconfig**.
For development: new variants `plutoskyr2_dvbt_asl_defconfig` and
`libre_dvbt_asl_defconfig` (each board's dvbt defconfig plus the node) with
their own `boards.json` entries, so the
released `*_dvbt` images, their size and their updater channel do not change
until you decide the node ships in them (open question 4).

Even when built in, the node **does not start** unless `/boot/asl/node.conf`
exists. A board without that file behaves exactly as today.

### Configuration that survives the RAM root and firmware updates

Same pattern as `/boot/dvbt` (`mux.json`, `paired.json`):

```
/boot/asl/node.conf        node number, callsign, node password, AMI secret   (secret)
/boot/asl/rpt.local.conf   optional: your own rpt.conf stanzas, appended
/boot/asl/iax.local.conf   optional: extra IAX peers / users                  (secret)
/boot/asl/ext.local.conf   optional: extra dialplan
/boot/asl/astdb.sqlite3    Asterisk database, copied back on clean stop only
```

- The image carries templates in `/etc/asterisk/` with **no secrets and no
  node number**: `rpt.conf`, `iax.conf`, `extensions.conf`, `manager.conf`,
  `rpt_http_registrations.conf`, `modules.conf` (explicit `load =` list).
- `S98allstar` builds `/tmp/asterisk/etc` at start from the templates plus
  `node.conf` and the `*.local.conf` files, then runs
  `asterisk -C /tmp/asterisk/etc/asterisk.conf`. Logs, spool and run files go
  to `/tmp` with a size cap; nothing is written to the SD card while running.
- The firmware updater replaces boot files, not `/boot/asl`, so settings
  survive updates the same way `/boot/dvbt` does (to be confirmed against
  `dvbt_fwupdate`'s file list in phase 1).
- **Secrets never enter git**: the repo gets `node.conf.example` only, and
  `.gitignore` gets `node.conf`. FAT has no file permissions, the same
  exposure `/boot/dvbt/paired.json` already has; the dashboard never returns
  the passwords, only whether they are set.
- AMI (`manager.conf`) binds to 127.0.0.1 only. Its secret is generated on
  the board at first start if `node.conf` does not give one.

## 4. Kernel dependencies

| Option | Cost |
|---|---|
| **No DAHDI** (ASL3 3.8 or later, timerfd timing) | Nothing in the kernel: `TIMERFD`, `HIGH_RES_TIMERS` and `HZ=1000` are already set. Needs `res_timing_timerfd` built (section 3). **Recommended.** |
| DAHDI with `dahdi_dummy` timing | An out-of-tree kernel module. Buildroot has dahdi-linux 3.3.0; 3.4.0 is reported not to build on 6.12 without patches (`dahdi-sysfs.c`, `hrtimer_init`; OpenWrt carries fixes). It would have to be rebuilt with every kernel bump and added to the signed image. Only the old ASL 1.x code base needs it. |

One correction found when reading the 3.10.9 source: `app_rpt` still
**includes `<dahdi/user.h>`** (ioctl numbers used only when a DAHDI channel is
configured). So DAHDI's user-space header is needed to compile, taken from the
dahdi-linux 3.4.0 release tarball (`downloads.asterisk.org`); no DAHDI module
is built or loaded.

No kernel change is planned for phases 1 to 3. A USB radio interface
(phase 5, optional) needs no kernel change either, only host mode on the OTG
port.

## 5. The radio interface

This is the real design question: there is no USB sound fob, so where do the
node's audio and its COS/PTT come from?

### What exists today (read from the code, not assumed)

- **HiDesReceiver is an IAX client, not a node.** It loads `iaxclient`
  (`IaxClientImports.cs`), registers and calls an existing AllStar node, and
  uses `iaxc_key_radio` / `iaxc_unkey_radio` and `iaxc_push_audio`, the same
  way `iaxrpt` does. DVB-T receiver audio reaches it through Voicemeeter;
  audio from AllStar comes back through Voicemeeter bus B2 into OBS
  (`Docs/AUDIO_ROUTING.md`). It also polls the node's status
  (`AllStarMonitor.cs`).
- **Its hard rule:** a user without the audio-redirect flag must never have
  their audio sent to IAX, netmode included, no exceptions.
- **On the board, "IAX" is only a label.** `dvbt_tx_daemon.c:3029` names mux
  source 1's audio "IAX" by default. The actual input is the repeater's
  **aux stream**: an MPEG-TS on UDP port 5010 whose first audio stream goes
  on air as PID 0x645, labelled "AllStar" in the WW7T directory
  (`dvbt_aux.h`, `doc/dvbt_repeater.md`). Today a PC produces that TS. There
  is no IAX code on the board.

So the PC currently does two jobs for AllStar: it sends received DVB-T audio
to the node, and it feeds AllStar audio back to the transmitter. A node on
the board can take over both.

### Options

| | Option | For | Against |
|---|---|---|---|
| a | Network-only hub node (`rxchannel = Local/pseudo`) | No hardware, no interaction with RF. Proves the whole port: build, registration, links, memory, CPU. | Not a radio node by itself. |
| b | The board's own DVB-T path through `chan_usrp` | Uses what the repeater already has: 0x645 on air for AllStar audio, received audio from the RX daemon. Removes the PC from the AllStar audio loop. No new hardware. | Needs a bridge process and a decision on COS, PTT and the redirect rule. |
| c | USB radio interface (`chan_simpleusb`) on the USB port | The standard AllStar radio port; an FM radio or an SA818 module becomes a real RF port. | The port is OTG and is the gadget port today; needs host mode, alsa-lib, portaudio, and hardware on a board whose USB may already be in use. |
| d | AD9361 as an FM voice radio | No extra hardware. | The one transceiver is already running DVB-T at 6.857 Msps on both RX and TX; an FM channel would need its own FPGA path or would take the radio away from DVB-T. Not compatible with an on-air DVB-T repeater. |

### Recommendation

**First step: (a), a hub node with no radio port.** It is the only option
with no RF and no safety question, and every later option needs it working.

**Second step: (b) through `chan_usrp`**, which is how DVSwitch-style
bridges attach to `app_rpt`. `chan_usrp` exchanges UDP packets on localhost:
a 32-byte header (`"USRP"`, sequence, `keyup`, type; network byte order)
followed by 160 samples of 16-bit 8 kHz audio per 20 ms. Asterisk sends
packets only while the node's transmit side is keyed; any audio packet we
send keys the node's receive side, and stopping unkeys it (upstream:
`channels/chan_usrp.c`).

A small bridge, `asl_dvbt_bridge`, sits between that socket and the DVB-T
daemons:

```
linked nodes --IAX--> asterisk/app_rpt --USRP udp--> asl_dvbt_bridge
     --> 8 kHz PCM --> audio encoder --> MPEG-TS --> udp 127.0.0.1:5010 (aux)
     --> dvbt_tx_daemon mux --> PID 0x645 "AllStar" on air

DVB-T received audio (RX daemon TS) --> decode to 8 kHz PCM
     --> gate (redirect rule) --> USRP udp --> app_rpt --> linked nodes
```

Design rules proposed for (b), each one yours to confirm (open question 3):

1. **AllStar never keys the DVB-T transmitter.** AllStar audio is carried on
   0x645 while the transmitter is already on the air for its own reasons
   (repeating a signal, or netmode). `app_rpt`'s PTT is used only to decide
   when there is audio to encode. This keeps the deadman, time-out timer and
   netmode logic exactly as they are.
2. **Receive direction is off by default.** Received DVB-T audio goes to
   AllStar only when the same condition HiDesReceiver applies is met. The
   board has no users with a redirect flag, so (as built) it has a list of
   callsigns of its own, or a paired program that knows the flags opens the
   gate. While the gate is closed no audio packet is sent to `chan_usrp`.
3. The aux input today takes one TS with video and audio. If the PC keeps
   sending the spectrum video on 5010, the bridge's audio has to be merged
   with it; this needs either a second aux input in the mux or the bridge
   muxing both. Sized in phase 4, not before.

(c) stays as an optional later phase. (d) was added later as a choice in place of
DVB-T, never next to it: `doc/allstar_fm_radio.md`.

## 6. CPU budget

The two cores are shared with `dvbt_rx_daemon` (runs at nice -10),
`dvbt_tx_daemon`, the repeater mux and `ffmpeg_remux`. No CPU figure for
that load is recorded in the tree's docs, so none is quoted here; it is
measured in phase 0.

Expected cost of the node (estimates, to be replaced by measurements):

| Part | Expected load |
|---|---|
| Asterisk idle, registered, no link | well under 1 % of one core |
| One ulaw link (no transcoding) | about 1 % |
| Links in GSM / ADPCM / G.726 (transcoding 8 kHz mono) | a few % per distinct codec, not per link |
| `asl_dvbt_bridge` audio encode, one mono stream | a few % (codec choice in phase 4; MPEG-1 layer II is cheaper than AAC) |

How it is measured: add `asterisk` and `asl_dvbt_bridge` to `g_perf_procs`
in `app/dvbt/src/dvbt_perf.h` (currently `dvbt_rx_daemon`, `dvbt_tx_daemon`,
`ffmpeg_remux`, `dvbt_ssdpd`, `socat`, `maia-httpd`, `iiod`), so `/api/perf`
and the dashboard's performance view show the node's CPU, memory and threads
next to the DVB-T processes, at 1 Hz with history.

Rules:

- Asterisk runs at normal priority, without `-p` (realtime). The DVB-T
  receiver keeps its nice -10. If the cores saturate, AllStar audio degrades
  first and DVB-T does not.
- Pass criterion for every phase: with the node running and a link up, the
  DVB-T figures (`bad packets`, MER, TX underruns in `/api/perf`) are the same
  as without it, on 64-QAM at the highest bitrate in use.
- `modules.conf` loads an explicit short list. No pjsip, no CDR/CEL, no
  voicemail, no ODBC.

## 7. Which daemons make a full node

| ASL3 on Debian | On the board |
|---|---|
| `asterisk` + `app_rpt` | Same, from the packages in section 3, started by `S98allstar`. |
| Node registration | Built into Asterisk: `res_rpt_http_registrations` (HTTPS POST every 60 s; needs libcurl with TLS, CA bundle, DNS and a correct clock, all present). This is the method upstream recommends; IAX registration stays available as a config choice. |
| `asl3-update-nodelist` (systemd timer, writes `rpt_extnodes`) | Not needed: `node_lookup_method = dns` resolves nodes through `nodes.allstarlink.org`. Set explicitly, because the docs and the sample config disagree on the default. |
| Stats posting | Built into `app_rpt`: `statpost_url` in `rpt.conf`, off unless set. |
| Allmon3 (Python service + Apache/Nginx websocket proxy) or Supermon (PHP) | Not ported: no Python, PHP or web server here. Replaced by `/api/asl/*` on the existing TX daemon (port 8089, pairing auth) and an AllStar page in `Dashboard/`. |
| `asl3-menu`, `asl3-tts`, Cockpit | Not ported. The dashboard page covers node setup. |
| Time sync | chronyd, already in the image. Registration over HTTPS needs the clock right; `S98allstar` waits for it. |
| Firewall / port forward | Inbound UDP 4569 (IAX2) on the router for incoming links. Documented, not automated. |

### 7a. Extras (wanted)

| Extra | What it needs | Note |
|---|---|---|
| EchoLink | `chan_echolink` (in `app_rpt`), zlib, an EchoLink-validated callsign and password in `/boot/asl/`, UDP 5198/5199 inbound and TCP 5200 outbound | GSM codec needed: add `libgsm` and `codec_gsm`. |
| Autopatch | `app_rpt`'s own autopatch plus a telephone trunk in `/boot/asl/` (an IAX2 or SIP provider account) | An IAX2 trunk needs nothing more. A SIP trunk needs pjsip, the largest optional part of Asterisk: built only if you want SIP (open question 9). |
| TTS | ASL3's `asl3-tts` wraps the Piper neural TTS engine, which targets 64-bit CPUs and is far too heavy for a Cortex-A9 | Proposed instead: announcements rendered off the board (PC or dashboard upload) and stored as ulaw files in `/boot/asl/sounds/`; `app_rpt` plays them like any other sound (open question 9). |

### Status and control API

`app_rpt` registers two AMI actions (upstream: `apps/app_rpt/rpt_manager.c`):
`RptLocalNodes`, and `RptStatus` with `Command:` `XStat` (connections,
direction, time, linked nodes, variables such as RX keyed), `SawStat` (last
keyed per link) or `NodeStat` (counters). Control is the ordinary AMI
`Command` action with `rpt cmd <node> ilink <fn> <remote>`.

Built on 29 Dec 2026, without AMI: `asl_node json ...` asks Asterisk's console and
answers in JSON, and `app/dvbt/src/dvbt_asl.h` runs it for these requests:

```
GET  /api/asl/status          node, registered, links, keyed state, counters
POST /api/asl/connect         {node, mode}     admin only
POST /api/asl/disconnect      {node}           admin only
GET  /api/asl/config          settings without secrets; admin only
POST /api/asl/config          writes /boot/asl/node.conf, restarts the node; admin only
POST /api/asl/power           {action}         start, stop, restart; admin only
```

`dvbt_tx_daemon.c` is being changed by other sessions on
`feat/plutoskyr2-dvbt` right now. To avoid colliding, phases 1 to 3 add no
code to it: the helper is a separate program and the daemon change is one
small proxy route, made last and rebased on whatever that branch is then.

## 8. Phases, each with its test

| Phase | Work | Test (pass = all true) |
|---|---|---|
| 0. Baseline (Asterisk version: done; board readings: waiting for OK) | No code. Read Buildroot's Asterisk version and options. With your OK, read-only on one board: `free`, `df /boot`, `/api/perf` at idle, while receiving, while repeating 64-QAM. | Numbers recorded in this document. |
| 1. Build (**done**) | Buildroot `asterisk` (timerfd on, modules trimmed from `asl3-app-rpt.mk`), `asl3-app-rpt`, new `plutoskyr2_dvbt_asl_defconfig`. WSL only, own clone (`/root/tezuka-asl`), not `/root/tezuka`. | Image builds clean; `app_rpt.so`, `chan_usrp.so`, `res_rpt_http_registrations.so` are ARM EABI5 hard-float; no new compiler warning class left unexamined in `app_rpt` (pointer/integer size, format, `time_t`); ramdisk and `sdimg` sizes recorded against section 2. |
| 2. Runs, no network identity (emulation: **done**; board: waiting) | Start Asterisk under `qemu-arm` user mode in WSL with the board's sysroot, then (your OK) on a board from `/tmp`, nothing installed, with a private node number (1999-style, not registered). | `rpt localnodes` lists the node; `core show version`; no crash in 24 h; RSS and CPU recorded; DVB-T figures unchanged. |
| 3. Hub node on the network | `asl3-node`: init script, templates, `/boot/asl/node.conf`. Real node number. | HTTP registration succeeds; an outbound link to a test node (for example a parrot node) passes audio both ways; an inbound link works after the port forward; survives reboot and a firmware update; node stays off when `node.conf` is absent. |
| 4. DVB-T audio bridge (**both directions written 29 Dec**, tested in emulation) | `asl_dvbt_bridge` and `chan_usrp`; AllStar audio to aux 0x645; receive direction behind the gate. | AllStar audio plays on a HiDes receiver from PID 0x645; with the gate off, a packet capture on `lo` shows zero USRP audio packets from the bridge; with it on, a linked node hears the received audio; AllStar activity never changes TX keying; DVB-T figures unchanged. |
| 5. Dashboard (**written 29 Dec**, tested in emulation) | `/api/asl/*`, AllStar page, `g_perf_procs`. | Links can be listed, connected and disconnected from a paired device; an unpaired device gets 401; passwords are never returned. |
| 6. Extras | EchoLink (`chan_echolink`), autopatch trunk, announcement files; upstreaming the 32-bit fixes. | EchoLink test server (node 9999) echoes audio; an autopatch call completes; an uploaded announcement plays on a link. |

Phases 2 to 4 each need a board and your explicit OK; .158 is your on-air
station, so the proposal is to use .156 or .130 first.

## 9. Risks, in order

1. **`app_rpt` on 32-bit is untested upstream.** Subtle size and `time_t`
   bugs may only show at run time (timers, statistics, the `USRP` and voter
   packet structs). Mitigation: warnings as review items in phase 1, a 24 h
   soak in phase 2, fixes kept as patches in `package/asl3-app-rpt/` and
   offered upstream.
2. **`/boot` space.** Image, staged update and backup take 101 of 118 MB
   today; a larger ramdisk fits only once the old backup is deleted.
   Mitigation: trim Asterisk hard, measure in phase 1, and test an update
   from and to the larger image before the node goes into a released image.
3. **CPU contention with DVB-T.** Unknown until measured. Mitigation: node at
   normal priority, DVB-T figures as the pass criterion, ulaw-only links as
   the fallback.
4. **RAM on the 512 MiB Pluto+.** The initramfs plus the DVB-T stack plus
   Asterisk may not fit comfortably. Mitigation: measure in phase 0; the node
   may be offered on the 1 GiB boards only.
5. **Audio leaving the station by mistake.** The redirect rule is a hard
   requirement. Mitigation: receive direction off by default, enforced in the
   bridge (no packets sent), tested by packet capture.
6. **Maintenance.** `app_rpt` changes quickly (DAHDI removal, USB driver
   rewrite, both in 2026) and tracks Asterisk 22 point releases. Mitigation:
   pin a tag and hash, bump deliberately.
7. **Buildroot Asterisk package drift.** A private copy has to be re-synced
   at Buildroot bumps. Mitigation: keep the diff against Buildroot's package
   small and documented.
8. **Collision with the other sessions** on `dvbt_tx_daemon.c`, the
   dashboard and `dvbt.mk`. Mitigation: separate packages and programs; the
   few shared-file edits come last.
9. **Exposure.** IAX2 open to the internet and AMI on the board. Mitigation:
   AMI on localhost only, generated secret, no default passwords, IAX
   `[radio]`-style guest contexts not enabled.

## 10. Questions: answered, and still open with a recommended answer

Answered by the user on 11 Dec 2026:

- **1. Code base:** ASL3, built for 32-bit ARM.
- **5. USB radio interface:** not needed. Not built.
- **8. Extras:** yes to EchoLink, autopatch and TTS (section 7a).

Still open. Each has a recommended answer so a yes or no is enough:

| # | Question | Recommended answer | Why |
|---|---|---|---|
| 2 | Node identity and target board | **A new node number, on the repeater board (LibreSDR, .156) first.** Not .158 until it has run for a week elsewhere. | A new number leaves the node HiDesReceiver calls today untouched, so the two can be linked and compared, and nothing on the air changes until you move over. .158 is the on-air station. |
| 3i | May AllStar key the DVB-T transmitter? | **No, never.** AllStar audio rides on PID 0x645 only while the transmitter is on for its own reasons. | Keeps the deadman, time-out timer and netmode rules exactly as they are; a stuck link can not hold the transmitter on. |
| 3ii (**decided 29 Dec**: configurable, with an API; built as a list of callsigns or a program's permission) | What lets received DVB-T audio go out to AllStar? | **A single setting, off by default, plus the same condition HiDesReceiver uses once the board knows the transmitting user.** Until the board can identify the user and their redirect flag, the only way audio leaves is HiDesReceiver, as today. | Your standing rule: a user without the audio-redirect flag must never go out over IAX, no exceptions. The board has no user accounts with that flag, so it must not guess. Enforced in the bridge (no packets sent), tested by packet capture. |
| 3iii | Does the PC keep sending spectrum video on the aux port? | **Assume yes.** The bridge gets its own audio-only input into the mux rather than replacing the aux stream. | Does not break the current PC feed; costs a second aux input in `dvbt_mux.h`, sized in phase 4. |
| 4 | One image or two | **One image carries DVB-T and AllStar; the node stays off until `/boot/asl/node.conf` exists.** `plutoskyr2_dvbt_asl` stays as the development build until phase 3 passes, then the package moves into the `*_dvbt` defconfigs. | Your answer was that both must run at the same time, and (as I read it) that a separate image is not needed. The measured cost is about 7 MB of ramdisk (section 2). Please confirm the reading. |
| 6 | Read-only look at a board (`free`, `df /boot`, `/api/perf`) | **Yes, on .156**, no restart, no transmit, nothing written. | The RAM and CPU baselines are the two numbers still missing; everything else in section 2 is measured. |
| 7 | Web control | **An AllStar page on the existing dashboard**, no Allmon3/Supermon. | Those need Python or PHP and a web server on the board, or AMI exposed to the LAN. The dashboard already has pairing auth. Allmon3 on a PC can be added later by opening AMI to one address. |
| 9a | Autopatch trunk | **IAX2 trunk.** | Needs no extra code. A SIP trunk means building pjsip, the largest optional part of Asterisk. |
| 9b | TTS | **Announcements rendered off the board and uploaded as sound files.** | ASL3's TTS engine (Piper) is built for 64-bit CPUs and would not run usefully on a Cortex-A9 next to DVB-T. |

## Sources fetched for this plan

Read only, nothing downloaded into the tree:

- `github.com/AllStarLink` organisation listing; `app_rpt` (releases, PR #865,
  `rpt_install.sh`, `configs/rpt/modules.conf`, `channels/chan_usrp.c`,
  `res/res_rpt_http_registrations.c`, `apps/app_rpt/rpt_manager.c`);
  `asl3-asterisk` (README, releases); `Allmon3` README.
- `allstarlink.github.io`: install requirements, node resolution, HTTP and
  IAX registration pages.
- `community.allstarlink.org` thread on the 2026-04-09 update and DAHDI.
- `gitlab.com/buildroot.org/buildroot` at tag 2026.02: `package/asterisk`,
  `package/dahdi-linux`, `package/dahdi-tools`.
- `community.asterisk.org` thread on dahdi-linux 3.4.0 and Linux 6.12.
- `github.com/OldASLRepo/Asterisk` (description and licence).
