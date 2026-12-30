# FM ATV: how it is built and what was measured

State: 29 December 2026, `main` at 736668f. All on-air results are from 28 and 29 December 2026 (UTC).

FM ATV is analog television, NTSC or PAL, on a wide FM carrier with an FM sound carrier. A board with it transmits and
receives FM ATV beside DVB-T and DVB-T2, without changing the FPGA file. Settings and API:
[dvbt_api_standard.md](dvbt_api_standard.md#fm-atv).

The same report with the received pictures: [fm_atv_report.pdf](fm_atv_report.pdf) (3 MB).

## Summary

| Question | Answer |
|---|---|
| Does it work on the air? | Yes, at 5665 MHz, colour picture and sound, sending and receiving on the LibreSDR, the Fishball 7020 and the PlutoSky R2. PAL was tested between the first two only |
| Do other receivers take the signal? | Yes: an analog FPV receiver, a HackRF and a USRP B210, each with a colour picture |
| Best reception between boards | 167 s with 4863 pictures shown, none left out, no samples lost, `snr_db` 38 to 39 |
| Do DVB-T and DVB-T2 still work with this FPGA file? | Yes. 43 of 44 and 44 of 44 runs passed; the one miss is described below |
| Is it in a release? | No. The code is in `main`, but the `dvbt.xsa` files there do not have the cores yet, so an image built from it does not offer FM ATV |
| What is missing? | Runs of an hour, weak signals, pictures 720 points wide, receiving while transmitting. See [Limits](#limits-and-open-work) |

The Pluto+ does not have it: its FPGA is too small for all of this in one file.

## The signal

| | Default | Can be set |
|---|---|---|
| Line standard | NTSC | NTSC, PAL. The receiver finds it by itself |
| Deviation, sync tip to white | 8 MHz | 3 to 8 MHz |
| Sound carrier | 6.5 MHz, 50 kHz deviation | off, 4.5, 5.5, 6, 6.5, 7.02, 7.2 MHz; 10 to 100 kHz |
| Pre-emphasis | off | ITU-R F.405-1 |
| Polarity | white is the higher frequency | inverted |
| Width | 16.4 MHz, calculated | less deviation or a lower sound carrier makes it narrower |

At the default settings a separate receiver measured 99 % of the power within about 12 MHz. Use the calculated 16.4 MHz
to check the band plan. Of the values that can be set, only the default deviation and sound carrier were tested on the air.

## How it works

One FPGA file holds DVB-T, DVB-T2, FM ATV and AM ATV. It is built with `DVBT_FM=1 DVBT_NO_MAIA=1`. Only the sample clock
changes with the standard: 30.72 MS/s for FM ATV.

**Transmit**

```
stream or test card -> processor: decodes to 720x480 / 720x576 -> one record per picture line -> DMA
  -> FPGA: sync, burst, colour, sound carrier, FM -> radio
```

- `fmatv_tx_core.v` makes the composite signal at 13.5 MS/s, resamples it to 30.72 MS/s and modulates. It uses 8
  multipliers, and 4 more for AM.
- The input is what DVB-T takes: UDP, TCP, RTMP or a test card, up to 720x480 or 720x576 and 5 Mbit/s.
- FM has a constant level. The board takes 13.75 dB off, so that a power setting gives the same mean power as in DVB-T.

**Receive**

```
radio -> FPGA: FM demodulator, sound demodulator -> DMA
  -> processor: sync, levels, colour, fields -> MPEG-2 pictures + MP2 sound -> /stream.ts
```

- `fmatv_rx_front.v` gives composite video at 15.36 MS/s and sound at 48 kHz.
- The decoder (`dvbt_fmrx.h`) runs on both processor cores. When time is short it leaves out a picture and loses no samples.
- The pictures are coded as MPEG-2, key pictures only (`dvbt_m2v.h`). This takes 0.32 of a core, against 1.24 for the
  coder of ffmpeg at the same quality. There is no time left for H.264.
- Reception takes about 155 to 170 % of the 200 % that the two cores have. This is why pictures are 480 points wide. NTSC
  carries about 440.

**Choices that shaped it**

| Choice | Reason |
|---|---|
| Everything in one FPGA file, without the Maia core | No change of the FPGA file between standards. Maia's waterfall, spectrum page, recorder and signal classifier are lost |
| No DVB-T2 hardware decoder in this file | The two were not built together. DVB-T2 is decoded by the processor, which limits it to about 2 to 4 MHz at 16-QAM |
| Picture decoded and coded on the board | About 8 Mbit/s on the network, or less. Uncompressed pictures need 100 Mbit/s or more |

## Size and timing of the FPGA files

Builds of `main` 736668f with Vivado 2023.2, meant for the next release:

| Board | LUT | DSP | Worst setup slack | Worst hold slack |
|---|---|---|---|---|
| LibreSDR | 43362 (81.5 %) | 207 (94.1 %) | +0.156 ns | +0.049 ns |
| PlutoSky R2 | 40494 (76.1 %) | 195 (88.6 %) | +0.100 ns | +0.052 ns |
| Fishball 7020 | 40347 (75.8 %) | 195 (88.6 %) | +0.123 ns | +0.050 ns |

All timing constraints are met. The tests below ran with earlier builds of the same cores, not with these files. In those
builds about 98 to 99 % of the slices were in use.

## Results on the air

Bench tests with antennas, all at 5665 MHz, 8 MHz deviation, sound at 6.5 MHz. The picture was colour bars with a running
number in most runs, the sound a 1 kHz tone. "Level" is the power setting of the board, not a measured power.

`snr_db` is what the board reports, white over noise in the picture. **Below about 25 dB the sound gets noisy; at 20 dB it is
mostly noise.** The levels at the receivers changed from day to day with the antennas, so the runs do not compare the boards.

### Transmit, checked with other receivers

| Sender | Receiver | Level | Result |
|---|---|---|---|
| LibreSDR | FPV receiver | -50 to -30 dB | no picture |
| LibreSDR | FPV receiver | -20 dB | colour picture, much noise |
| LibreSDR | FPV receiver | -10 dB | good, slight noise |
| LibreSDR | FPV receiver | 0 to +10 dB | clean |
| Fishball 7020 | FPV receiver | -40 to 0 dB | picture at every step |
| Fishball 7020 | B210 | -10 dB | 39 dB, clean colour picture and tone |
| LibreSDR | B210 | 0 dB | 34 dB, clean colour picture and tone |
| Fishball 7020 | HackRF | 0 dB | 33 dB, clean colour picture, tone with 12 clicks in 22 s |
| Fishball 7020 | HackRF | -10 dB | no lock |
| LibreSDR | HackRF | 0 dB | signal seen, too weak to decode |
| LibreSDR | HackRF | +10 dB | noisy colour picture with a 10 MHz filter, tone only found by analysis |

- The HackRF and the B210 used decoders on a computer. The one used with the HackRF is not part of this repository and was
  written separately, so it also checks the format: from a signal made by our model it read 7.996 MHz deviation, a 6.5 MHz
  sound carrier with 49.1 kHz deviation, and a tone of 999.9 Hz.
- The clicks were traced to the sound carrier and fixed after these runs, see [Faults](#faults-found-and-fixed).
- The sound of the FPV receiver was not checked: its audio output did not reach the computer.
- An Icom IC-905 on the same frequency was not a proof either way. Its screen could not be checked from the bench, and its
  USB sound was noise with the transmitter on and off.

### Between two boards

| Direction | Standard | Length | Pictures left out | Words lost | `snr_db` | Tone over the rest |
|---|---|---|---|---|---|---|
| LibreSDR to Fishball 7020 | NTSC | 60 s | not noted | 0 | 31 | 31 dB |
| LibreSDR to Fishball 7020 | PAL | 40 s | not noted | 0 | 31 | 28 dB |
| Fishball 7020 to LibreSDR | NTSC | 60 s | 0 | 0 | 30 | 34 dB |
| Fishball 7020 to LibreSDR | PAL | 60 s | 0 | 0 | 30 | 31 dB |
| Fishball 7020 to LibreSDR | NTSC | 167 s | 0 of 4863 | 0 | 38 to 39 | not measured |
| Fishball 7020 to LibreSDR | NTSC | 38 s | 0 of 1004 | 0 | 38 | not measured |
| LibreSDR to Fishball 7020 | NTSC | 38 s | 0 of 1003 | 0 | 13 to 14 | not measured |
| LibreSDR to Fishball 7020, dashboard page open | NTSC | 26 s | 236 of 639 | 0 | 13 to 15 | not measured |
| LibreSDR to Fishball 7020, dashboard page open | NTSC | 19 s | 267 of 401 | 0 | 11.8 | not measured |
| PlutoSky R2 to LibreSDR | NTSC | short | not noted | not noted | 17 | present throughout |
| Fishball 7020 to PlutoSky R2 | NTSC | short | not noted | not noted | 19 | present throughout |

- The 167 s run and the three after it had a viewer on `/stream.ts`. A silence detector found no gap of 20 ms or more in
  the sound. Shorter clicks were not measured in them.
- **Keep the dashboard closed on a board that receives FM ATV.** An open page takes about half a processor core, and pictures
  are left out.
- The two 60 s runs left one noise burst of 0.2 ms, one skip of pictures, and skips in the first seconds of each
  transmission. None of them is explained. Later runs still skipped 3 to 13 pictures after key-up.

### DVB-T and DVB-T2 with the same FPGA file

| Test | Passed |
|---|---|
| LibreSDR and Fishball 7020: DVB-T 0.125 to 8 MHz and DVB-T2 0.333 to 6 MHz, 435.25 and 1265 MHz, both directions | 43 of 44 |
| The same two boards again after FM ATV, 1265 MHz | 8 of 8 |
| PlutoSky R2 with the other two boards | 44 of 44 |
| PlutoSky R2: automatic detection / receiving while transmitting DVB | 5 of 5 / 6 of 6 |

- The miss was DVB-T 6 MHz 16-QAM 2/3 at 435.25 MHz: 82 bad packets at an MER of 14 dB. Repeats passed 3 of 4.
- At 1265 MHz near the limit, the files of v0.3.24-dvbt.14 passed 4 of 5 and those with FM ATV 5 of 5, both at an MER of
  17 to 22 dB. This is a small sample.
- At 435.25 MHz the MER was about 3 dB lower than with dvbt.14. The runs were not made directly after each other, and
  a direct comparison there did not succeed. **It is not known whether the FPGA file has a part in it.**

## Tests on a computer

| Test | Checks passed |
|---|---|
| `app/dvbt/test/fm_src.sh`: input and decoding for transmit | 11 |
| `app/dvbt/test/fm_tx.sh`: transmit, keying, settings | 72 |
| `app/dvbt/test/fm_rx.sh`: reception with a simulated board | 110 |
| `api_standard.sh`, `tx_keying.sh`: DVB-T and DVB-T2 as before | 179, 69 |
| `fpga/dvbt/sim/run_checks.sh`: all FPGA simulations, with FM and AM | 246 |

None failed. The figures are those of pull requests 117 and 118. The simulations ran before a last change of one timing
constraint. The transmit core matches its model bit for bit.

## Faults found and fixed

| Fault | Cause | Fix |
|---|---|---|
| Short clicks in the sound, about one every 2 s | A sound carrier at 8 % of the video deviation. Strong colours next to it pushed its phase round by one turn | Sound carrier at 12 %. The receiver also finds such slips and takes them out |
| About 27 pictures left out in every transmission | The decoder starts with a burst, and the transmitter was keyed during it | Keying waits until the burst is over. 2 or 3 pictures were left out in the next runs on the air |
| 1.5 % of the samples lost in reception | The decoder needed 2.2 cores, the coder 1.2 | Integer decoder on two cores, own MPEG-2 coder, decoder before coder |
| A board damaged its own transmitted picture | Reception took the processor from the transmitter | Reception pauses while the board transmits FM ATV |
| The receiver would not start on images without the cores | It read registers that are not there | It first asks a core that is always there (pull request 118) |
| A higher power for one test was remembered | Every start saved `iq_gain_db` | A higher value holds until the stop (tested on a computer only) |

Slips in 4 s in the model, before and after the change of the sound carrier:

| Carrier to noise | 8 % | 12 % | 12 % and repair |
|---|---|---|---|
| 17 dB | 685 | 9 | 0 |
| 14 dB | 6245 | 336 | 96 |

## Limits and open work

| Limit | Issue |
|---|---|
| Below about 8 dB carrier to noise the picture is noisy and the sound mostly lost. The 10 MHz receive filter was not tested on the air, and it cuts off sound at 6.5 MHz | #112 |
| Browsers do not play the received MPEG-2 picture. Use a player such as VLC | #113 |
| Received pictures are 480 points wide. With 720 the processor leaves pictures out | #114 |
| A board does not receive while it transmits FM ATV. A repeater needs two boards | #115 |
| Narrower signals can be set but were not tested on the air | #116 |

Also not done:

- One hour of transmission or reception. The longest runs were 167 s. Issue #110 was closed without it
- A check over a long run that sound and picture stay together
- FM ATV on any band but 5.6 GHz
- The FPGA files of the next release with a real FM ATV signal

## AM ATV

The same FPGA file has AM ATV. **No AM ATV signal has been transmitted or received yet.** In the model it passes the same
colour bar and tone test as FM, in NTSC and PAL, with the carrier up to 60 kHz off. On a LibreSDR the receiver tunes, the
radio takes its filter, and samples flow without loss at about 26 % processor load, with no signal present. It needs a
linear amplifier.

## Where things are

| Part | Place |
|---|---|
| FPGA cores | `fpga/dvbt/rtl/fmatv_*.v`, joined to the design by `fpga/dvbt/vivado/integrate_fmatv_*.tcl` |
| Transmit program | `app/dvbt/src/dvbt_fm.h`, `dvbt_fmtx.h`, `dvbt_tx_daemon.c` |
| Receive program | `app/dvbt/src/dvbt_rxfm.h`, `dvbt_fmrx.h`, `dvbt_m2v.h`, `dvbt_fmts.h` |
| Simulations and tests | `fpga/dvbt/sim/tb_fmatv_*.cpp`, `app/dvbt/test/fm_*.sh` |
| Code history | pull requests 117, 118 and 129; results in issues #110 and #111 |

`app/fmatv` is an older, separate program that does everything in software. The results here are not about it.

**Before transmitting:** check the width against the band plan. On some Fishball 7020 versions the power amplifier is always
on, so start with a low level.
