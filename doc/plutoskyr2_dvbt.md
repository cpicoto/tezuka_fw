# PlutoSky R2 DVB-T image (plutoskyr2_dvbt)

A variant of the PlutoSky R2 image whose FPGA carries the DVB-T 2K receiver
and transmitter cores instead of DVB-S2, in the same way `fishball_sync_7020`
carries `tezuka_sync`. The stock `plutoskyr2` image is unchanged.

```bash
./build.sh plutoskyr2_dvbt
```

The DVB-T cores, daemons and web pages are the WW7ATS DVB-T project by Wade,
W7ITL (`ne0phaze`), [ne0phaze/tezuka_fw](https://github.com/ne0phaze/tezuka_fw)
branch `dvbt-fork`, with contributions from cpicoto. Full credits:
[app/dvbt/CREDITS.md](../app/dvbt/CREDITS.md).

## What is on the image

| Piece | Where |
|---|---|
| FPGA | `board/tezuka/plutoskyr2/bitstream/dvbt.xsa`, loaded by U-Boot as `system_top.bin` (also shipped as `dvbt_top.bin`; the stock one as `tezuka_top.bin`) |
| DVB-T daemons | `package/dvbt`, built from `app/dvbt`: `dvbt_rx_daemon` (:8088), `dvbt_tx_daemon` (:8089, RTMP :1935), `dvbt_ssdpd`, started by `S99dvbt` |
| Web pages | `/root/DVB-T`, served by maia-httpd; the Dashboard shows DVB-T Transmitter, Receiver and Webcam in place of the DATV Controller |
| FM ATV | `package/fmatv` and its MPEG-TS bridge |
| RF mode | `mode=2r2t` in the image's `uEnv.txt` (both AD9361 channels) |

`S99dvbt` mutes both TX outputs before anything else: the PlutoSky R2 has an
always-on PA, and the AD9361 boots with its TX LO on at -10 dB. Settings that
must survive a reboot (callsign, users, presets, RF) live in `/boot/dvbt` on
the SD card.

The image is SD-only: with ffmpeg the root filesystem does not fit the QSPI
budget, so no `pluto.frm` is produced.

## Installing over an older tezuka

Copy the files from `images/sdimg/` (or `build/plutoskyr2_dvbt.zip`) to the SD
card's FAT partition, replacing what is there.

Boards that ran tezuka v0.3.5 or older kept their U-Boot environment in
`uboot.env` on the SD card, and their QSPI environment partition may still
hold an old Analog Devices environment with a valid checksum. The current
U-Boot reads its environment from QSPI, so it would boot with those old
commands and stop before Linux. Before the first boot, erase that partition
from the running old image:

```bash
grep qspi-uboot-env /proc/mtd      # expect mtd1
flash_erase /dev/mtd1 0 0
```

U-Boot then starts from its built-in defaults. The boot menu counts down 10
seconds and boots the SD card on its own.

On an old image, the Ethernet IP may have come from `ipaddr_eth` in the SD
card's `uboot.env`. The new U-Boot does not read that file, so eth0 uses DHCP
until `ipaddr_eth` is set again with `fw_setenv`.

Each board derives its Ethernet MAC from the serial in
`/mnt/jffs2/serial.txt`. Two boards cloned from one flash image share a
serial and so a MAC: give one a new serial (the boot scripts generate one when
the file is missing) and reboot it.
