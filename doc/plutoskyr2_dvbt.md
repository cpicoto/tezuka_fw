# PlutoSky R2 DVB-T image (plutoskyr2_dvbt)

A variant of the PlutoSky R2 image whose FPGA carries the DVB-T 2K receiver
and transmitter cores instead of DVB-S2, in the same way `fishball_sync_7020`
carries `tezuka_sync`. The stock `plutoskyr2` image boots the same FPGA as
before; its SD files gain a `dvbt_top.bin` next to `tezuka_top.bin`, because
`postimage-sd.sh` ships every `.xsa` of the board's `bitstream/` folder.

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
| FPGA | `board/tezuka/plutoskyr2/bitstream/dvbt.xsa`, loaded by U-Boot as `system_top.bin` (also shipped as `dvbt_top.bin`; the stock one as `tezuka_top.bin`). Built from `fpga/dvbt` (Verilog, Vivado scripts, benches; see its README) Contains DVB-T and DVB-T2 ([what is verified](dvbt2/verified_results.md)) |
| DVB-T daemons | `package/dvbt`, built from `app/dvbt`: `dvbt_rx_daemon` (:8088), `dvbt_tx_daemon` (:8089, RTMP :1935), `dvbt_ssdpd`, started by `S99dvbt` |
| Web pages | `/root/DVB-T`, served by maia-httpd; the Dashboard shows DVB-T Transmitter, Receiver and Webcam in place of the DATV Controller |
| DVB-T repeater | DVB-T Repeater page: receive on one channel, retransmit on another; repeater mode / netmode, service name, aux stream and test card. See [dvbt_repeater.md](dvbt_repeater.md) (user) and [dvbt_repeater_dev.md](dvbt_repeater_dev.md) (developer, API) |
| FM ATV | `package/fmatv` and its MPEG-TS bridge |
| RF mode | `mode=2r2t` in the image's `uEnv.txt` (both AD9361 channels) |
| Firmware updates | `dvbt_fwupdate` (`S99zfwupdate`): signed updates from `ad7np.us` with rollback; see [dvbt_fwupdate.md](dvbt_fwupdate.md) |

`S99dvbt` mutes both TX outputs before anything else: the PlutoSky R2 has an
always-on PA, and the AD9361 boots with its TX LO on at -10 dB. Settings that
must survive a reboot (callsign, users, presets, RF) live in `/boot/dvbt` on
the SD card.

## FM and AM ATV

FM and AM ATV work as on the LibreSDR: see [libre_dvbt.md](libre_dvbt.md#fm-atv), also for what is missing without the
Maia SDR core. The FPGA file is built with `DVBT_NO_MAIA=1 DVBT_FM=1` since the release after dvbt.14.
FM ATV has been tested on the air in both directions at 5.6 GHz, with sound; AM ATV has not been transmitted.

## Access control

The daemons are meant for a home network, and a client has to be paired with
the board before it can do anything, the way a Bluetooth device is paired:
once, after which it keeps a permanent token.

- While no device is paired, the first browser or app that asks is paired
  without a code.
- Every later device needs the 6-digit pairing code. The board shows it at
  `http://<board>:8089/pair`, to any browser on the local network (plain HTTP
  only, not through the TLS ports). A code works once and changes every
  10 minutes. Opened from a paired browser, the same page lists the paired
  devices and can unpair them.
- A paired device has full control (admin role). Tokens do not expire; the
  board stores a SHA-256 of each in `/boot/dvbt/paired.json`, up to 16 devices.
- To start over, delete `/boot/dvbt/paired.json` on the SD card: the next
  device to connect is the first again.

The code page is open to the whole local network, so pairing keeps out devices
that merely find the board, not somebody on the network who goes looking for
the code. RTMP ingest (:1935) is guarded by its stream key, not by pairing.

Pairing is on unless `/boot/dvbt/auth.json` holds `{"pairing":false}`; with
pairing off everybody is an administrator and `S99dvbt` prints a warning at
each start. There are no user accounts or passwords. `dvbt_ssdpd` announces
the pairing URLs in the `auth` block of `http://<board>:8087/device.json`.

### Pairing API (TX daemon, port 8089)

A client such as the WW7ATS app stores the token and sends it on every request
to both daemons as `Authorization: Bearer <token>`; for the MPEG-TS stream
(`.../stream.ts`) and the WebSocket ingest (`/ws/tx`) it may be given as
`?token=<token>` instead.

| Request | Who | Answer |
|---|---|---|
| `GET /api/pair/status` | anybody | `pairing`, `paired` (this token), `devices`, `code_required`, `id`, `name` |
| `POST /api/pair` `{"name":"...","code":"123456"}` | anybody | `{"ok":true,"token":"<64 hex>","id":"...","first":bool}`; `code` is not needed for the first device. 403 with `code_required` when the code is missing or wrong, 429 after 5 wrong codes, 409 when 16 devices are paired |
| `GET /api/pair/code` | local network or paired | `{"code":"123456","expires_in":s}` |
| `GET /api/pair/devices` | paired | `{"devices":[{"id","name","created","self"}]}` |
| `POST /api/pair/unpair` `{"id":"..."}` | paired | removes that device; without `id`, the caller itself |

A request without a valid token gets 401 with `"auth_required":true`: the
client then calls `/api/pair/status` and pairs again.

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

U-Boot then starts from its built-in defaults. It boots the SD card at once; images
before v0.3.24-dvbt.14 show the boot menu for 10 seconds first.

On an old image, the Ethernet IP may have come from `ipaddr_eth` in the SD
card's `uboot.env`. The new U-Boot does not read that file, so eth0 uses DHCP
until `ipaddr_eth` is set again with `fw_setenv`.

Each board derives its Ethernet MAC from the serial in
`/mnt/jffs2/serial.txt`. Two boards cloned from one flash image share a
serial and so a MAC: give one a new serial (the boot scripts generate one when
the file is missing) and reboot it.
