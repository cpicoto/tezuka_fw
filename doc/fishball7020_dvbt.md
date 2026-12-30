# Fishball / PlutoSky 7020 DVB-T image (fishball7020_dvbt)

The counterpart of `plutoskyr2_dvbt` for the Fishball and PlutoSky boards with a Z7020: the stock `fishball7020` image
with the DVB-T / DVB-T2 transmitter and receiver.

```sh
./build.sh fishball7020_dvbt
```

[plutoskyr2_dvbt.md](plutoskyr2_dvbt.md) applies as written: what is on the image, the services, both RF channels, the
web pages and the updates.

## What differs from plutoskyr2_dvbt

| | |
|---|---|
| Defconfig | `configs/fishball7020_dvbt_defconfig` |
| FPGA | `board/tezuka/fishball7020/bitstream/dvbt.xsa`, built from `fpga/dvbt` with `BOARD=fishball7020`. The DVB-S2 modulator and the DVB-S2 symbol front end of the stock design are left out to make room |
| SD card | all files of `sdimg/` on a FAT32 card; the board has no other boot source for this image |

FM and AM ATV work as on the LibreSDR: see [libre_dvbt.md](libre_dvbt.md#fm-atv), also for what is missing without the
Maia SDR core. The FPGA file is built with `DVBT_NO_MAIA=1 DVBT_FM=1` since the release after dvbt.14.
For AM ATV the amplifier must stay linear.

**Boards with a power amplifier:** on some versions of this board the amplifier is always on. Start with a high
attenuation, and never connect TX to a receive input without attenuators.
