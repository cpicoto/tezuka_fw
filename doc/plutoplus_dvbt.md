# Pluto+ DVB-T image (plutoplus_dvbt)

The Pluto+ (Z7010) counterpart of `plutoskyr2_dvbt` and `libre_dvbt`, **transmit only**: the
xc7z010 is too small for the DVB-T receiver core (about 20k LUT on its own), so the FPGA carries the
DVB-T 2K transmitter in place of DVB-S2, without the TX hardware FEC (`ENABLE_HW_FEC=0`; the TX
daemon encodes in software).

```bash
./build.sh plutoplus_dvbt
```

Everything except the board files is shared with the other DVB-T images, so
[plutoskyr2_dvbt.md](plutoskyr2_dvbt.md) applies for the TX side: `S99dvbt` muting both TX outputs
at start, settings in `/boot/dvbt`, device pairing and its API, the SD-only image, and installing
over an older tezuka.

## What differs

| Piece | Pluto+ |
|---|---|
| Defconfig | `configs/plutoplus_dvbt_defconfig`: `plutoplus_maiasdr_defconfig` with FPGA project `dvbt`, `package/dvbt` and FM ATV added, no QSPI image, `postimage-dvbt.sh` for `mode=2r2t` |
| FPGA | `board/tezuka/plutoplus/bitstream/dvbt.xsa`, built from `fpga/dvbt` with `BOARD=plutoplus` (see `doc/plutoskyr2_dvbt_build.md`; only `BOARD`, the build folder and the destination change). Shipped as `system_top.bin` and `dvbt_top.bin`; the stock bitstream stays as `tezuka_top.bin` |
| Receiver | None: `S99dvbt` finds no RX core at `0x43C30000` and starts only the TX daemon (:8089). The Dashboard's DVB-T Receiver entry and port 8088 have nothing behind them on this board; use another board or an SDR to receive |
| Narrow channels | 62.5 to 667 kHz, as on the other boards (`doc/dvbt_api_standard.md`). Built and simulated, not tested on the air on this board |
| DVB-T2 | Not available: no room for the DVB-T2 symbol mode in the FPGA (`ENABLE_T2=0`) |
| MER | Not available (it is measured by the receiver) |
| Boot | SD card only (no `pluto.frm`). A Pluto+ that boots from QSPI uses the SD files once U-Boot's `modeboot` is `sdboot` (boot menu entry "Boot from SD") |
