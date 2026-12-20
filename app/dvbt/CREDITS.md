# DVB-T: credits

The DVB-T receiver and transmitter in this tree (`app/dvbt`, `package/dvbt`,
the `dvbt.xsa` FPGA images and the Dashboard's DVB-T pages) come from the
WW7ATS DVB-T project, maintained by Wade, W7ITL (`ne0phaze`), at
[ne0phaze/tezuka_fw](https://github.com/ne0phaze/tezuka_fw), branch
`dvbt-fork`. The sources here are taken from commit `39e67c5` of that branch.

## Wade, W7ITL (`ne0phaze`): creator and maintainer of the DVB-T project

- The full-duplex 2K DVB-T FPGA cores: RX at `0x43C30000` and TX at
  `0x43C40000`, with in-fabric FEC (energy dispersal, RS(204,188), outer
  interleaving, punctured K=7 convolutional coding and Viterbi decoding) and
  the polyphase 3x FIR. The `dvbt.xsa` images in `board/tezuka/*/bitstream/`
  are built from these cores.
- The RX and TX daemons (`src/dvbt_rx_daemon.c`, `src/dvbt_tx_daemon.c`,
  `src/dvbt_tx_fec.h`, `src/dvbt_auth.h`): RTMP, UDP, TCP and WebSocket
  ingest, SDT callsign injection, user roles and the TX safety timers.
- The on-board web pages (`web/index.html`, `web/tx_standalone.html`,
  `web/webcam_browser.html`) and the in-browser H.264 encoder (`wasm_h264/`).
- The Tezuka Dashboard DVB-T integration that `Dashboard/dvbt.jsx` follows.

## cpicoto: DVB-T project contributor

- Dual-port RF switching (RX1/RX2, TX1/TX2) and TX mute at idle and boot.
- The PlutoSky R2 (RX and TX) and Pluto+ (TX only) FPGA targets.
- The performance API (`src/dvbt_perf.h`), the repeater multiplexer and DVB SI
  tables (`src/dvbt_mux.h`, `src/dvbt_si.h`) and SSDP discovery
  (`src/dvbt_ssdpd.c`).
- The tezuka integration here: `package/dvbt`, the `*_dvbt` board variants
  and the Dashboard feature flag.

## Built on

- **Evariste Courjaud (`F5OEO`)** and the tezuka_fw contributors: the
  firmware, Buildroot tree and Dashboard this runs in.
- **Daniel Estevez (`EA4GPZ`)** and the Maia-SDR contributors: the maia-hdl
  project the DVB-T cores are added to, and `maia-httpd`.
- **Analog Devices**: the AD9361 HDL, libiio and the `ad9361-phy` driver.
- **GNU Radio `gr-dtv`** contributors: the ETSI EN 300 744 reference used to
  verify the cores.
- **FFmpeg** developers: the RTMP and MPEG-TS remuxer (`ffmpeg_remux`). With
  **x264** and **x265** it also makes the test cards.
- **mpegts.js** contributors: in-browser MPEG-TS playback (tezuka's copy).
- **minih264e** contributors: the H.264 encoder core in `wasm_h264/`.

## DVB-T2

The DVB-T2 transmitter and receiver (`src/dvbt2_*`, `fpga/dvbt/rtl/dvbt2_*`)
stand on the DVB-T cores and daemons above and on these projects:

- **`gr-dvbt2` by Ron Economos (`drmpeg`)**: the LDPC, BCH, bit interleaver and
  constellation tables in `app/zynqrx/src/t2fec_tables.cpp` are extracted from
  it (GPL-3.0).
- **GNU Radio `gr-dtv`** contributors, whose DVB-T2 blocks are also drmpeg's
  work: the reference every stage of our transmitter was compared with, the
  source of the L1 signalling tables in `src/dvbt2_frame.h`, and the
  transmitter of the GNU Radio bench signals.
- **OnAir**, through **`zynqrx` (`F5OEO`, with contributions from
  F4HSL-Yves)** in `app/zynqrx`: the T2 coding library we compile into the
  daemons: LDPC encoder and NEON decoder, BCH, interleavers, mapper and soft
  demapper (GPL-3.0).
- **Verilator**: the simulations of the FPGA cores.
- **Ettus Research UHD**: the USRP B210 used as test transmitter and recorder.
- **VideoLAN VLC**: tuning, playback and recording on the commercial receiver.

The documentation of `aicodix/ira` and `xdsopl/LDPC` (Ahmet Inan) helped to plan
the hardware LDPC decoder. No code was taken from them.

The waveform follows ETSI EN 302 755 and TS 102 831.

All of it is GPL-3.0-or-later, like tezuka_fw.
