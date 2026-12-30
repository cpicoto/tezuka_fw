# The DVB-T2 hardware decoder: an optional FPGA file

The processor of the Zynq-7020 boards decodes DVB-T2 up to about 2 to 4 MHz at 16-QAM. With this FPGA file the FPGA does
the heavy part (deinterleaving, demapping, LDPC), and the board receives 6 MHz DVB-T2 in every constellation up to
256-QAM. What was measured is in [verified_results.md](verified_results.md).

The FPGA does not have room for everything, so there is a choice:

| | Normal FPGA file (default) | FPGA file with the decoder |
|---|---|---|
| DVB-T receive and transmit | yes | yes |
| DVB-T2 transmit | yes | yes |
| DVB-T2 receive | in software | in hardware; modes it cannot do go to the software by themselves |
| FM and AM ATV | yes | **no** |
| Maia SDR: waterfall, spectrum, recorder, classifier | no, since the release after dvbt.14 | no |

Boards: LibreSDR, PlutoSky R2 and Fishball 7020 (`libre_dvbt`, `plutoskyr2_dvbt`, `fishball7020_dvbt`).

## Choosing

In the Dashboard: Versions page, card "DVB-T2 reception", in a browser that is paired as an administrator. Or over SSH:

```sh
dvbt_t2fpga on        # or off; then restart the board
dvbt_t2fpga status    # {"available":true,"enabled":true,"active":false,"failed":false}
reboot
```

The choice is the file `/boot/dvbt/t2_decoder`. It stays through firmware updates.

API (transmit daemon, port 8089, administrators): `GET /api/admin/t2_decoder` gives `available` (this image has the
file), `enabled` (chosen), `active` (loaded now), `failed` and `restart_needed`. `POST` with `{"enabled":true}` or
`false` chooses; 409 when the image has no such file. The receiver reports the decoder in `t2.hw_backend` of its status:
`supported` is true with this FPGA file, `active` while it decodes.

## How it is loaded

U-Boot always loads the normal file. `S49dvbt_t2fpga` then loads the other one into the running system, before the
Maia driver, maia-httpd and the DVB-T daemons start: it mutes the transmitter, detaches the drivers of the converter and
DMA cores, writes the file through the kernel's FPGA manager, attaches the drivers again and checks the receiver's
capability register. The transmit driver does not always attach the first time, so the script tries it up to five times
more; a board that still has no transmit driver counts as a failed load. On the LibreSDR the load also resets the control
of the reference clock (`gpsdo_boot.sh`), so the script stops that program before the load and starts it again after it.
`app/dvbt/test/t2fpga.sh` checks these steps on a PC.

A failure cannot lock a board out. The script writes `/boot/dvbt/t2_decoder.trying` first and removes it when all is
well. If the load fails, or the board hangs and the watchdog resets it, the next start finds that file, stays with the
normal FPGA file, and the Dashboard says so. Choosing the decoder again clears it.

The FPGA file is part of the root file system (`/usr/share/dvbt/dvbt2_rx_top.bin.xz`, from
`board/tezuka/<board>/dvbt2/`), so it always matches the daemons of the same image.

## Building the FPGA file

`fpga/dvbt/scripts/build_bitstream.sh` with two more variables, otherwise as in
[plutoskyr2_dvbt_build.md](../plutoskyr2_dvbt_build.md):

```sh
DVBT_RX_ENABLE_T2_BE=1 DVBT_NO_MAIA=1 BOARD=plutoskyr2 ... fpga/dvbt/scripts/build_bitstream.sh
xz -9e -k -c <build>/system_top.bin > board/tezuka/plutoskyr2/dvbt2/dvbt2_rx_top.bin.xz
```

The current files (24 Dec 2026, Vivado 2023.2, timing met):

| Board | LUT | Block RAM tiles | DSP | WNS | WHS |
|---|---|---|---|---|---|
| LibreSDR | 48104 (90.4 %) | 112.5 (80.4 %) | 196 (89.1 %) | +0.072 ns | +0.035 ns |
| PlutoSky R2 | 44889 (84.4 %) | 112.5 (80.4 %) | 184 (83.6 %) | +0.100 ns | +0.036 ns |

The design of the decoder: [fpga/dvbt/docs/t2_rx_back_end.md](../../fpga/dvbt/docs/t2_rx_back_end.md).
