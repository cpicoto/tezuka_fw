# LibreSDR DVB-T image (libre_dvbt)

The LibreSDR (Z7020) counterpart of `plutoskyr2_dvbt`: the stock `libre` image with the DVB-T 2K
receiver and transmitter cores in the FPGA in place of DVB-S2, and the DVB-T daemons, pages and FM
ATV in place of the DATV controller.

```bash
./build.sh libre_dvbt
```

Everything except the board files is shared with the PlutoSky R2 image, so
[plutoskyr2_dvbt.md](plutoskyr2_dvbt.md) applies as written: what is on the image, `S99dvbt`
muting both TX outputs at start, settings in `/boot/dvbt`, device pairing and its API, the
SD-only image, and installing over an older tezuka.

## What differs from plutoskyr2_dvbt

| Piece | LibreSDR |
|---|---|
| Defconfig | `configs/libre_dvbt_defconfig`: `libre_maiasdr_defconfig` with the same four changes as `plutoskyr2_dvbt` (FPGA project `dvbt`, `package/dvbt` and FM ATV instead of DATV, no QSPI image, `postimage-dvbt.sh` for `mode=2r2t`) |
| FPGA | `board/tezuka/libre/bitstream/dvbt.xsa`, built from `fpga/dvbt` with `BOARD=libre` (see `doc/plutoskyr2_dvbt_build.md`; only `BOARD`, the build folder and the destination change). Shipped as `system_top.bin` and `dvbt_top.bin`; the stock bitstream stays as `tezuka_top.bin` Contains DVB-T and DVB-T2 ([what is verified](dvbt2/verified_results.md)) |
| Board files | `board/tezuka/libre` (device tree, U-Boot, the TX-NCO and GPSDO overlay; the TX-NCO controller stays off unless enabled in `/etc/libresdr-tx-nco.conf`) |
| Hostname | `libresdr` |

## FM ATV

The image's FPGA file is built with `DVBT_NO_MAIA=1 DVBT_FM=1` since the release after dvbt.14: the image also transmits
and receives FM ATV, chosen on the pages or in the API like DVB-T and DVB-T2: see [dvbt_api_standard.md](dvbt_api_standard.md#fm-atv).
There is no room for the Maia SDR core beside it. The board starts without its driver and web service
(`/usr/sbin/maia_core` finds out), so the Maia waterfall, spectrum page, recorder and signal classifier are missing, and
the [spectrum service](dvbt_spectrum_service.md) has no picture. A file with Maia and without FM and AM ATV can still be
built: leave both variables out.

- The signal is about 17 MHz wide with the default settings. Check it against the band plan.
- Received pictures are 480 points wide, about what NTSC carries. 720 can be chosen, but the processor cannot hold it.
- Transmitting and receiving share one sample clock and the processor: reception pauses while the board transmits.
- Browsers cannot show the received picture (MPEG-2). Use a player such as VLC with `/stream.ts`.

## AM ATV

The same FPGA file also has AM ATV, NTSC and PAL, about 6 MHz wide with one sideband:
see [dvbt_api_standard.md](dvbt_api_standard.md#am-atv). It has been tested in simulation, not on the air.

- The frequency is that of the picture carrier.
- Use a linear amplifier and drive it well below saturation.

## Boards that ran the older DVB-T install

A LibreSDR that ran the stand-alone DVB-T install may have a `/mnt/jffs2/autorun.sh` that copies
files from the SD card over the image's at every boot: a `LIBRESDR-DVBT` block copies daemons and
pages from `/boot/dvbt`, a `LIBRESDR-SVCMON` block starts a service monitor and replaces
`/root/index.html` (the Dashboard) with `/boot/dvbt/tezuka_index.html`. Rename the file (for example
to `autorun.sh.dvbt-old`) once the image's own DVB-T and Dashboard are wanted; only with the owner's
OK. The settings in `/boot/dvbt` (callsign, presets, RF) stay where they are and the image's daemons
read them.
