# FM ATV with compressed audio/video transport

`fmatv` transmits and receives **analog FM television** through the AD936x.
On the network side it accepts and produces a single **MPEG transport stream
containing compressed video and audio**, as the DATV tools do. The compression
is not sent over RF: TX decodes it into interlaced NTSC or PAL composite video
and an FM sound subcarrier; RX reverses that and encodes MPEG-2 video plus
48 kHz mono MP2 audio. Both output streams share the RF sample clock.

**Experimental, not yet hardware-qualified.** Host waveform/codec round trips
are not proof of IC-905 interoperability or real-time performance on the
dual Cortex-A9. All DSP and codecs run on the ARM, without new FPGA cores.
The default 320x240 codec resolution limits codec cost, not the RF sample
rate or analog bandwidth. Do not interpret this as a DVB-T or DVB-S feature.
There is no Dashboard control, boot service, automatic PTT, or simultaneous
TX/RX mode in this first implementation.

## Firmware build

Enable `BR2_PACKAGE_FMATV=y` in the selected board's Buildroot configuration.
It is deliberately opt-in and **not** selected by DATV or the existing board
defconfigs: FFmpeg and wideband software DSP are unsuitable for the flash-only
builds without measuring image size and CPU load first.

The package selects libiio, FFmpeg and libswscale. Buildroot also builds
libswresample by default. If you have restricted FFmpeg's component lists,
keep:

| Component | Required entries |
| --- | --- |
| Encoders | `mpeg2video,mp2` |
| Decoders | `mpeg2video,mp2,h264,aac` (H.264/AAC are input alternatives) |
| Parsers | `mpegvideo,mpegaudio,h264,aac` |
| Muxer / demuxer | `mpegts` |
| Protocols | `file,udp,tcp,rtp` |

The application's startup reports missing codecs or protocols explicitly.
No external FFmpeg processes, named pipes, or temporary audio files are
needed on the board.

For host builds, install the development packages for libiio, libavformat,
libavcodec, libavutil, libswscale, libswresample and pkg-config. Then:

```sh
make -C app/fmatv
make -C app/fmatv test
# A build without radio access:
make -C app/fmatv IIO=0 B=build-host
```

For cross-compilation use the board SDK's `environment-setup` and its
pkg-config, or let the Buildroot package supply them. Never reuse host
objects for a target build.

## IC-905 settings

The [IC-905 advanced manual, Operating ATV](https://www.manualslib.com/manual/3044465/Icom-Ic-905.html?page=19)
describes analog FM ATV on 1200 MHz and higher bands and requires matching
**ATV Audio Sub Carrier Frequency** at both stations. It also warns against
4.5 MHz sound with PAL/SECAM and against FIL 3 with 6.5 MHz sound.

Select ATV on the IC-905, matching RF frequency and video standard. Start
with its widest ATV receive filter (FIL 1). This application defaults to
NTSC (525 lines, 59.94 fields/s), 4.5 MHz sound, positive video modulation,
8 MHz sync-to-white frequency span per volt, and 50 kHz peak sound deviation.
PAL uses 625 lines, 50 fields/s and defaults to 6 MHz sound. SECAM is not
implemented.

`--asub 6.5e6`, `--asub 0` (sound off), `--dev`, `--adev`, `--polarity -1`,
and `--emphasis 50` or `75` let you match the station. Audio is flat by default.
The manual does not establish the exact RF deviation or audio emphasis for
this implementation; these defaults are **starting points, not a certified
IC-905 profile**. Confirm video brightness, color, sound and occupied RF
bandwidth with a real IC-905 before operational use.

## Before using the radio

Stop `zynqrx`, `pluto_stream`, raw-IQ recording/generation, and any other
consumer of the IIO DMA devices. Use the system's normal service/process
controls; do not replace a running service binary. `fmatv` selects RX1 or
TX1 and requires signed 16-bit little-endian IQ scan channels.

The radio is placed in FDD mode, FIRs are disabled, and rate/bandwidth/gain
and the selected LO are configured. **The RX and TX converters share the
sample clock.** This changes radio state; restart your previous services
afterward to restore their own settings. TX is muted during setup and on
normal/error shutdown; SIGKILL or power loss cannot run cleanup.

Use an attenuated cable or dummy-load setup for the first test. The default
TX gain is -30 dB; set suitable attenuation for your hardware. Do not
connect an IC-905 power output directly to an SDR input.

## Compressed stream to the board: TX

Start the receiver of the compressed network stream on the **board**:

```sh
fmatv tx --std ntsc --freq 1255e6 \
  --input 'udp://0.0.0.0:1234?fifo_size=100000' --gain -30
```

On the **PC**, replace `BOARD_IP` and `input.mp4`:

```sh
ffmpeg -re -i input.mp4 \
  -vf 'scale=320:240,fps=30000/1001' -c:v mpeg2video -b:v 1M -bf 0 \
  -c:a mp2 -ar 48000 -ac 1 -b:a 128k \
  -f mpegts 'udp://BOARD_IP:1234?pkt_size=1316'
```

An OBS MPEG-TS/UDP output using H.264 video and AAC audio can also be used.
Choose the matching frame rate (PAL: 25; NTSC: 30000/1001), low latency and
a short GOP. Input pictures are scaled, and audio is resampled/downmixed.
Decoded timestamps select pictures and audio on one bounded timeline.
Video-only inputs transmit silence; that is logged explicitly.

Without `--input`, TX generates color bars. `--tone 1000` adds a test tone.
An input file stops at EOF. A stalled network input stops TX with an error
after the read timeout (5 seconds; startup probing allows 10 seconds),
rather than silently transmitting a frozen picture indefinitely.

## Compressed stream from the board: RX

On the **board**, replace `PC_IP`:

```sh
fmatv rx --std ntsc --freq 1255e6 \
  --output 'udp://PC_IP:1235?pkt_size=1316'
```

On the **PC**:

```sh
ffplay -fflags nobuffer -flags low_delay \
  'udp://0.0.0.0:1235?fifo_size=100000'
```

VLC can open `udp://@:1235`. RX emits MPEG-2/MP2 multiplexed in one stream,
not a raw RGB pipe plus a separate audio connection. `--size 320x240` and
`--bitrate 1000000` are the defaults. No-signal acquisition initially emits
black video; a lost picture is cleared after three frame periods. Sound
is not squelched and may contain noise without a signal.

The receiver estimates sync/blank levels, uses color burst for the chroma
reference, and reconstructs the two interlaced fields. This is a basic
software decoder, not a broadcast-quality time-base corrector: noisy RF,
frequency offset, multipath and standards variations need hardware testing.

## Offline verification

No RF is transmitted with `--iq FILE`. Files are little-endian interleaved
signed 16-bit I,Q, without a header. The same rate, standard, sound,
deviation and polarity must be used in both directions.

```sh
fmatv tx --input input.ts --iq test.iq --frames 30
fmatv rx --iq test.iq --output received.ts
ffplay received.ts
```

At the default 30.72 MS/s IQ occupies about 123 MB/s. The test suite uses
temporary directories and actual FFmpeg codecs to check PAL/NTSC color
recovery, sound recovery, H.264/AAC input, MPEG-TS audio/video timestamps,
UDP in both directions, video-only input, EOF, invalid input and interrupted
network startup. Hardware validation must additionally establish sustained
DMA throughput, CPU load and sample overruns, final firmware image size, and
bidirectional IC-905 reception with the selected deviation/subcarrier.
