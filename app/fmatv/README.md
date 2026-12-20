# fmatv - analogue FM-TV (FM ATV) for the Zynq / AD936x

`fmatv` transmits and receives analogue FM television, the mode the Icom IC-905
calls FM-TV: PAL or NTSC composite video, wideband frequency modulated, with an
FM audio sub-carrier. It runs on the radio (libiio) and in a file-to-file mode
on any computer, which is what `test/selftest.sh` uses.

## Signal

| | PAL | NTSC |
|---|---|---|
| Lines / fields | 625 / 50 Hz, interlaced | 525 / 59.94 Hz, interlaced |
| Colour | PAL, 4.43361875 MHz, V-switch burst | NTSC, 3.579545 MHz |
| Audio sub-carrier | 6.0 MHz, +-50 kHz (`--asub`, `--adev`) | 4.5 MHz |
| Video FM | positive polarity, 8 MHz p-p default (`--dev`), sync tip lowest | same |
| Sample rate | 20 MSPS default (`--rate`) | same |

Both fields carry the half-line equalizing/broad pulse structure, so a real
receiver sees a properly interlaced picture.

## Build

    . <sdk>/host/environment-setup && make -C app/fmatv    # on the target, needs libiio
    make -C app/fmatv HOST=1                                # host, file I/O only
    app/fmatv/test/selftest.sh                              # TX -> RX loopback, PAL and NTSC

In Buildroot enable `BR2_PACKAGE_FMATV` (selected by the `DATV` package).

## Use

    # colour bars + 1 kHz tone on 1255 MHz, PAL
    fmatv tx -s pal -f 1255e6 --tone 1000

    # live video: any source through ffmpeg, as raw 640x480 rgb24 frames
    ffmpeg -i in.mp4 -vf fps=25,scale=640:480 -pix_fmt rgb24 -f rawvideo - |
        fmatv tx -s pal -v - -a /tmp/audio.fifo

    # receive; raw frames on stdout, 48 kHz s16le mono audio to a file
    fmatv rx -s pal -f 1255e6 -a /tmp/rx.pcm | ffplay -f rawvideo -pixel_format rgb24 -video_size 640x480 -

### Compressed audio + video (MPEG-TS), like DATV

With `BR2_PACKAGE_FMATV_TS` the board also gets ffmpeg and `fmatv-ts`, which
carries one multiplexed stream over UDP instead of raw frames:

    # PC: any H.264/AAC (or MPEG-2/MP2) transport stream to the board
    ffmpeg -re -i in.mp4 -c:v libx264 -preset veryfast -b:v 2M -c:a aac -f mpegts udp://192.168.1.156:1234
    # board: decode it and transmit FM-TV
    fmatv-ts tx 1234 -f 1255e6

    # board: receive FM-TV and stream it to the PC
    fmatv-ts rx udp://PC-IP:1234 -f 1255e6
    # PC
    ffplay udp://@:1234

The board only decodes (tx) or encodes (rx, MPEG-2 + MP2 by default, `VCODEC`,
`VBITRATE`, `ACODEC`) at 640x480; keep the stream at or below that size. NTSC:
`STD=ntsc`. Not tested on hardware; it needs a Cortex-A9 with CPU to spare next
to the 20 MSPS FM demodulator.

`-u ip:192.168.2.1` drives a remote radio. `-o file.cs16` / `-i file.cs16`
write / read int16 IQ files instead of the radio. `fmatv -h` lists all options
(`--size`, `--gray`, `--fields-out`, `--swap`, `--alevel`, `-g` gain, ...).

## IC-905 notes and limits

* The IC-905 FM-TV mode is analogue FM video with an audio sub-carrier. The
  exact sub-carrier frequency, deviation and de-emphasis of the radio were not
  available when this was written, so the defaults above are the common
  amateur FM-ATV values and every one can be changed. Verify them against the
  IC-905 with a real signal and adjust `--asub`, `--adev` and `--dev`.
* No pre-/de-emphasis is applied.
* The RX only auto-scales its deviation from the sync tip; set `--dev` close to
  the transmitter's value for the first lock.
* Tested only as a TX-to-RX loopback on files (colour bars within 12 levels,
  audio tone recovered at 1 kHz). Not tested on hardware. CPU load at 20 MSPS on
  a Cortex-A9 was not measured; lower `--rate` or `--size` if it cannot keep up.
* The decoder cannot tell the two interlaced fields apart; use `--swap` if
  woven frames show the field order reversed.
