# DVB-T2 and H.265: validation plan

Status: plan only (13 Dec 2026). Nothing in it has been run. No board, no
B210 and no receiver was touched to write it.

Companion of `implementation_plan.md` (phases H, T0 to T4) and
`dvbt2_port_plan.md` (design study; its section 7 has the simulation test
matrix, which this document does not repeat). This document covers what
is done on the bench:

- Part 1: the USRP B210 as capture device and as reference transmitter.
- Part 2: commercial DVB-T2 receivers and USB tuners as reference
  receivers, and the receivers the user already has.
- Part 3: what each phase must pass.

Marks: [repo] read in this tree; [std] ETSI EN 302 755; [web] from a web
source listed in section 13, with how well it is confirmed; [est] my
estimate; **Unknown** where nobody knows yet.

Rules that apply to every bench step:

- A step on a board needs the user's yes in the window of the session
  doing it. Keying any transmitter needs the user's OK each time.
- The PlutoSky R2 has an always-on power amplifier [repo,
  `doc/plutoskyr2_dvbt.md`]. Its output must never be connected to a B210
  or a receiver without the attenuation of section 2.
- Cabled does not mean invisible: leakage from connectors and cables is
  real. Tests at frequencies outside the amateur bands (section 3) are
  the licensee's decision, at the lowest level that works, on a closed
  path with every unused port terminated.

## Part 1: USRP B210

### 1. The flow the DVB-T work used [repo]

From `fpga/dvbt/docs/qam_rx_port_plan.md` section 3 and
`fpga/dvbt/sim/grdtv`:

- The B210 on the bench is a LibreSDR B210 clone with the 200T FPGA image,
  driven from the conda environment `uhd` (UHD 4.11) by a helper,
  `b210_dev.py`, that keeps the device open between captures. That helper
  is not in the repository.
- GNU Radio 3.10 with gr-dtv runs in a second conda environment,
  `gnuradio`, or in WSL. Its `gr-uhd` does not load on Windows, so
  GNU Radio never drives the B210 directly: captures are written to
  files and decoded offline.
- Captures are cs16 (interleaved 16-bit I and Q) at 48/7 MS/s, the
  receiver's own rate for a 6 MHz channel, so nothing is resampled.
- `grdtv_tx.py` makes reference signals from a deterministic test
  transport stream (`grdtv_common.py`), so a decoded packet can be checked
  without the original file. `grdtv_rx.py` decodes a capture.
  `addnoise.py` adds white noise at a stated SNR. `run_phase0.sh` runs
  the whole chain.
- Captures of a board served three purposes: an independent decode
  (gr-dtv), a MER reference (12.0 dB on a capture against 12.0 dB from
  the core), and separating transmitter faults from receiver faults by
  running the same capture through the RTL bench.

For DVB-T2 the same flow is kept, with two differences:

1. **gr-dtv has no DVB-T2 receiver.** A capture cannot be decoded by
   gr-dtv. Section 5 lists what decodes it instead.
2. The B210 must also transmit files (for the receive side and for the
   commercial receivers). With `gr-uhd` broken on Windows this is done
   from the `uhd` environment: UHD's `tx_samples_from_file` example, or a
   transmit function added to the bench helper. **Unknown**: whether the
   helper already has one.

### 2. Levels for a cabled bench

Limits. The B210 figures are for the Ettus original [web]; the unit on
the bench is a clone, so treat them as upper bounds and stay well inside.

| Device | Output | Safe input | Working input |
|---|---|---|---|
| B210 | above +10 dBm per the specification sheet, +20 dBm maximum per the manual | never above -15 dBm (manual; a vendor note that says 0 dBm conflicts with it, so design to -15 dBm peak) | -60 to -30 dBm |
| LibreSDR, Pluto+ (AD936x, no amplifier) | about 0 to +5 dBm at 0 dB attenuation [est] | below -10 dBm [est; the AD9363 data sheet gives +2.5 dBm peak as the absolute maximum] | -60 to -30 dBm |
| PlutoSky R2 | amplifier output, power **Unknown** to me | as above | -60 to -30 dBm |
| Commercial receiver or USB tuner | none, but many supply 5 V DC on the antenna input for active antennas | not found for any model; broadcast receivers are built for about -75 to -25 dBm [est] | -60 to -40 dBm |

Rules that follow:

- Aim for about -50 dBm at every receiving input. That is 30 dB or more
  above the T2 thresholds at these bandwidths and far below any damage
  level.
- Bare AD936x output or B210 output into anything: 30 dB fixed attenuator
  plus a step attenuator (0 to 60 dB) for threshold tests.
- PlutoSky R2 amplifier output: a power attenuator or a directional
  coupler with a dummy load first, rated for the amplifier's power, then
  the pads above. Total attenuation in dB = amplifier power in dBm + 50.
  For a 10 W (+40 dBm) amplifier that is 90 dB. Question 3 of section 11
  asks for the power.
- Commercial receivers: turn antenna power off in the menu, and put a DC
  block in line anyway. 5 V into a B210 or a board output is a fault.
- 75 ohm receivers on a 50 ohm bench: a matching pad (5.7 dB) or simply
  accept about 0.2 dB of mismatch loss; it does not matter at these
  levels.
- Threshold tests are not done by attenuating down to the receiver's
  noise floor (the result then depends on the receiver's noise figure
  and on leakage). They are done at -50 dBm with noise added: in the file
  for B210 playback (`addnoise.py`), or with a noise source and a
  combiner for a board's live output.

### 3. Frequencies

| Use | Frequency | Notes |
|---|---|---|
| 70 cm | 435.25 MHz | in use today; the B210 and the boards cover it directly |
| 23 cm | 1255 and 1265 MHz | in use today; B210 and boards cover it directly; commercial receivers do not (part 2) |
| Commercial receiver, if its tuner or firmware cannot reach 435 MHz | a channel in its own plan, 474 MHz and up | outside the amateur bands: cabled only, see the rules at the top |

The B210 tunes 70 MHz to 6 GHz, so every test between a board and the
B210 runs on the frequencies the station really uses. Only the
commercial receivers restrict the choice.

Frequency accuracy matters more for T2 at 2 MHz than it did for DVB-T: 2K
carriers are 3 348 Hz apart at 6 MHz and 1 116 Hz at the scaled 2 MHz
[std, port plan 2.3]. An offset of 2 ppm at 1 265 MHz is 2.5 kHz, more
than two carriers. Every test records the frequency offset the receiver
reports, and test R5 varies it on purpose.

### 4. Sample rates on the B210

| Signal | Rate | Remarks |
|---|---|---|
| 6 MHz T2 | 48/7 = 6.857143 MS/s | the rate the DVB-T captures already use [repo] |
| scaled 2 MHz T2 | 16/7 = 2.285714 MS/s | one third of the above; or capture at 48/7 MS/s (three times oversampled) and decimate offline |
| 5 / 7 / 8 MHz T2 | 40/7, 8, 64/7 MS/s | only for commercial-receiver tests at those widths |
| 1.7 MHz T2 | 131/71 = 1.845070 MS/s | phase T4 only |

The B210's master clock can be any value from 5 to 61.44 MHz and must be
an integer multiple of the sample rate [web, Ettus manual]. All four rates
fit: 48/7 MS/s with a master clock of 4 x or 8 x that (27.43 or
54.86 MHz), 16/7 MS/s with 4 x to 24 x, 131/71 MS/s with 4 x, 16 x or
32 x. gr-dtv's own example flowgraph sets the master clock to four times
the sample rate. **Unknown**: how exactly the B210's clock synthesizer
hits these non-round values. T2 receivers tolerate only a small
sample-clock error, so the first capture of each rate measures it
(the reference model reports the sample-clock offset).

**The x3 replay.** The scaled 2 MHz signal is a 6 MHz T2 signal clocked at
one third of the rate. A capture of it made at 16/7 MS/s and played back
at 48/7 MS/s is, sample for sample, a standard 6 MHz T2 signal. That lets
a commercial receiver decode what the board transmitted in its 2 MHz
mode, which no receiver can do on the air. It checks the framing, the
coding, the signalling and the x3 interpolation filter's passband. It
does not check anything that scales with time (frequency error and phase
noise are multiplied by three, lock timing is three times faster), so it
complements the board-to-board test and does not replace it.

The same idea moves a signal in frequency: a capture made at 1 255 MHz
can be played back at 435 MHz or at a broadcast channel for a receiver
that cannot tune 23 cm. A capture carries the transmitter's impairments
at the original frequency with it.

### 5. What decodes a T2 capture

gr-dtv is transmit-only for DVB-T2 [web, confirmed in its source tree]:
it has no block that receives T2. What can decode a capture of our
transmitter, in the order I recommend:

| Decoder | What it is | State |
|---|---|---|
| Our reference model (`dvbt2_ref.py`, phase T0) | Python receiver written for this project and proven against gr-dtv's transmitter | to be written; the baseline for every B test. Not independent of our own reading of the standard |
| OnAir, command-line decoder | A public project with the name of the one `app/zynqrx` was cut from (whether it is the same code at the same commit is unchecked). Its README (read on a public fork) says it detects DVB-T2 automatically, including T2-Lite, the rates 1/3 and 2/5, short FEC frames and 1.7 MHz channels, and reads IQ files (cs8, cu8, cf32, 16-bit, SigMF, WAV). GPL-3.0-or-later | **the best independent candidate, needs a trial**: 2K and 6 MHz are not stated in its README. First task: feed it a gr-dtv file of test B1's mode |
| `linrad_dvb` (sdr-dvb-pipelines) | Uses the same T2 core; tested live from a B210-compatible receiver at 64/7 MS/s; documents 8 MHz broadcast modes only | possible, undocumented for 2K and 6 MHz |
| A commercial receiver through B210 replay | Capture, then play the file into a receiver (section 4) | works for 6 MHz captures and for 2 MHz captures replayed three times faster |
| DVB-T2 Common Simulation Platform | MATLAB model from the DVB T2 group, MIT licence, last updated 2017. "End-to-end chain" with BER simulation | **Unknown** whether it accepts an external capture or runs under Octave |
| `sdr_receiver_dvb_t2` | Open receiver with a GUI | not usable: 8 MHz only, 16K/32K, live devices only, no file input [web, README and source] |
| DekTec DTA-2131 with T2Xpert, or DTA-2138 | Commercial analyzers with MER, bit error rate and L1 read-out | costly; whether T2Xpert takes an IQ file or supports 2K at 6 MHz was not confirmed |

Nothing found: a GNU Radio out-of-tree T2 receiver, a numpy T2 receiver,
T2 in leandvb or SDRangel (both are DVB-S/S2 only).

So the capture path has one decoder that is certain (ours, once written),
one promising independent one that costs an afternoon to try (OnAir), and
the commercial receivers through replay. If OnAir decodes the 2K modes,
it also gives an independent L1 read-out, which the Linux tuners cannot.

### 6. Transmit-side tests (board transmits, B210 captures)

Set-up: board TX output, attenuators per section 2, B210 RX. Capture 10 s
per case as cs16; keep the capture, the board's `/api/tx/status` and the
B210 settings together.

| Test | What | Pass |
|---|---|---|
| B1 | 6 MHz, QPSK 1/2, GI 1/32, PP4, at 435.25 MHz. Decode the capture with the reference model | P1 found, S1/S2 as sent; L1-pre and L1-post CRC good in every frame and equal to what the daemon reports; every BBFRAME decodes; test-pattern packets 0 bad over the capture; MER at or above 30 dB |
| B2 | Mode matrix at 6 MHz: each constellation at 1/2 and 5/6, the other rates at one constellation, every guard interval and pilot pattern pair of port plan 2.2 | as B1 for every case |
| B3 | Scaled 2 MHz: B1 and a reduced B2, captured at 16/7 MS/s | as B1; then the x3 replay of the same captures into a commercial receiver (test S6) |
| B4 | Signal quality at 70 cm and 23 cm, at the output levels used on the air: spectrum, shoulders, MER, peak clipping count from the core | MER at or above 30 dB at the drive level chosen for on-air use; shoulders recorded against the DVB-T ones (no worse); no underrun in 10 minutes |

MER floor: no measured B210 figure at 435 MHz or 1.26 GHz was found. The
AD9361 data sheet gives about -40 dB EVM for its transmitter and -42 dB
for its receiver under LTE conditions at 800 MHz; the AD9363 on the
boards is specified at -34 dB. A B210 capture therefore cannot show a
board MER much above 35 dB, and 30 dB is set as the pass level for that
reason. **Unknown** until measured: the clone's own floor, found by
looping the B210's transmitter to its receiver with a gr-dtv file.

### 7. Receive-side tests (B210 transmits, board receives)

Set-up: B210 TX, attenuators, board RX. The signal is a file made by the
gr-dtv T2 transmitter (`grdtv_t2_tx.py`, to be written in phase T0) from
the deterministic test stream, so the board's output is checked packet by
packet. The same file at 16/7 MS/s is the scaled 2 MHz signal.

Before any board is involved, test S0 (part 2) plays the same files into
a commercial receiver. A file that a commercial receiver decodes is a
known-good signal; a board that then fails on it has a receiver fault.

| Test | What | Pass |
|---|---|---|
| R1 | 6 MHz front end: QPSK 1/2, GI 1/32, PP4, -50 dBm, no added noise | P1 lock and L1 decoded within two T2 frames; L1 fields in `/api/status` equal the file's; frequency offset reported |
| R2 | Scaled 2 MHz, QPSK at all six rates, 16-QAM at 1/2 and 3/4, no added noise | TS out equals the test stream, 0 bad packets in 10 minutes per case; LDPC iteration count and CPU load recorded |
| R3 | Threshold: R2's cases with noise added in the file, 1 dB steps | 0 bad packets at the standard's C/N figure plus 1.5 dB (software back end, 30 iterations); the threshold found is written down per mode |
| R4 | Every guard interval and pilot pattern pair, one mode | as R2; MER flat across guard intervals within 1 dB |
| R5 | Frequency offset of -50 to +50 kHz in 10 kHz steps and sample-clock offset of +/- 20 ppm (resampled file) | lock and 0 bad packets across the range |
| R6 | Key-up behaviour: the file started and stopped 20 times; frame lengths 15, 60 and 200 symbols | re-lock time recorded per frame length; no stuck state; DVB-T reception unaffected afterwards |

In phase T3 the same tests are repeated at 6 MHz up to 64-QAM with the
hardware back end, with the pass level "within 0.5 dB of the software
back end".

### 8. Test vectors

| Vector | Source | Use |
|---|---|---|
| Deterministic test stream | `grdtv_common.py` [repo] | every lock and packet-error test |
| gr-dtv T2 files, one per case of B2/R2, 10 s, cf32 and cs16 at 48/7 MS/s | `grdtv_t2_tx.py` (phase T0) | R1 to R6, S0 |
| The same with noise | `addnoise.py` [repo] | R3 |
| Stage dumps of the gr-dtv chain (BBFRAME, after BCH, after LDPC, after each interleaver, cells, carriers) | phase T0 | bit-exact checks of the daemon's chain and of the FEC library |
| DVB verification streams (text files of every test point of the chain, including the final IQ, made by the Common Simulation Platform from a PRBS stream) | dvb.org, per-case zip files; a name and e-mail address are asked for on first download. Relevant cases: VV010-2KFFT (2K, 16-QAM, 64k frames, 8 MHz), VV034-DTG016 (4K, QPSK, 16k frames, no time interleaving), and for T2-Lite VV800 and VV803 (2K, QPSK, 16k frames). All are 7 or 8 MHz; the sample rate is ours to choose on playback. gr-dtv ships a flowgraph for VV010 and VV034 | a reference that is independent of gr-dtv |
| HEVC and H.264 programs with real video, at the rates of the modes under test | made on a PC with ffmpeg | picture tests on commercial receivers; phase H |
| Captures of our own transmitter | tests B1 to B4 | regression: decoded again after every transmit-chain change |

Generated files are not committed (as with the QAM vectors); the scripts
and a `meta.json` with a checksum per file are.

## Part 2: commercial DVB-T2 receivers

### 9. What a commercial receiver can and cannot check

A commercial receiver is the only fully independent check of the
transmitter: different silicon, different firmware, written against the
standard and not against gr-dtv. Its limits decide the test set-up.

| Property | Finding | Confirmed? |
|---|---|---|
| Bandwidth | The demodulator chips support 1.7, 5, 6, 7 and 8 MHz. Set-top box menus offer 6, 7 and 8 MHz at most; no box was found that offers 1.7 or 5 MHz. Under Linux a USB tuner takes whatever its driver allows (table 9.1) | chips and drivers: read in data shorts and kernel source; box menus: two manuals |
| 2 MHz | Not a T2 bandwidth. No chip or driver has a setting for it: the Si2168 driver maps any request to a fixed code (1.7, 5, 6, 7, 8 MHz). No report was found of a consumer T2 receiver locking to 2, 3 or 4 MHz | driver read; absence of reports is not proof |
| 6 MHz | A normal T2 mode (it is the national standard in Colombia); every driver read accepts it, and at least one box menu offers it | confirmed |
| Tuning range | Consumer silicon tuners cover about 42 to 870 or 1002 MHz. 435 MHz is inside that range. None reaches 1240 to 1300 MHz | data shorts and kernel drivers |
| Manual frequency entry | Needed, because 435 MHz is not a broadcast channel. Linux USB tuners: any frequency in Hz. Boxes: some have a manual search with the frequency in kHz and a bandwidth choice; an Australian amateur repeater that transmits DVB-T2 on 445.5 MHz (7 MHz wide) lists boxes that work "with manual tuning" | one manual read; repeater page |
| 23 cm | Needs a downconverter in front of the receiver, or the B210 as a translator (part 1, section 4). No report was found of a specific consumer receiver used behind a 23 cm converter | not confirmed |
| HEVC | Boxes sold for HEVC markets decode it (Main and Main 10). A USB tuner decodes nothing itself: the PC does, with any player | per model, mostly reseller text |
| T2-Lite | Claimed by the Si2168-D60 and Si2183 chips and by TBS for its cards. The mainline Linux drivers for the Sony chips (CXD2841 family, CXD2880) force the T2-Base profile, so a T2-Lite-only signal may not lock with them (inferred from the code, not tested) | chips: data shorts; boxes: unknown |
| 2K FFT, 16k frames, short frames, no time interleaving | Chip makers state "all modes" of the standard. No interoperability report was found for any of these on a consumer receiver | **Unknown**: test S0 finds out |
| L1 read-out | The Linux DVB interface gives lock, C/N, bit error rate, uncorrected blocks and PLP selection. It has no L1 fields. L1 detail needs a vendor tool, driver debug output, or our own reference model on a capture | kernel documentation |

So for the 2 MHz mode: commercial receivers cannot receive it on the air
and no setting makes them. They check it only through the x3 replay of a
capture (test S6). On the air, the commercial-receiver-compatible modes
are 6 MHz and, on receivers that offer it, standard 1.7 MHz. A note for
1.7 MHz: an amateur report derives the real signal width as about
1.61 MHz and found that a receiver's "1.7 MHz" setting decodes it; the
sample rate is 131/71 MS/s [std], not 1.7 x 8/7.

#### 9.1 Demodulators and tuners, by Linux driver

Read in the kernel sources (section 13):

| Driver (chips) | Bandwidths accepted for T2 | PLP selection | T2 profile |
|---|---|---|---|
| `si2168` (Si2168 family) | 1.7, 5, 6, 7, 8 MHz (and wider codes) | yes | not set by the driver |
| `si2183` (TBS tree; Si2183) | as si2168 | yes | "any" (Base or Lite) |
| `cxd2841er` (Sony CXD2837, 2841, 2843, 2854) | 1.712, 5, 6, 7, 8 MHz | yes | forced to Base |
| `cxd2880` (Sony tuner + demodulator) | 1.712, 5, 6, 7, 8 MHz | yes | forced to Base |
| `mn88472` (Panasonic) | 5, 6, 7, 8 MHz | yes | - |
| `mn88473` (Panasonic) | 6, 7, 8 MHz | yes | - |

| Tuner | Range | 1.7 MHz filter in the Linux driver |
|---|---|---|
| Si2141 | 42 to 1002 MHz (data short) | yes |
| Si2157 | 42 to 870 MHz (driver limit) | yes |
| Si2148, Si2158 | 42 to 870 MHz (driver limit) | no |
| R820T, R828D | 42 to 1002 MHz (driver limit) | no: 6, 7, 8 MHz filters only |
| TDA18212, TDA18250, MxL608 | about 42 to 870 or 1002 MHz (secondary sources) | not checked |
| CXD2880 | 174 to 862 MHz (driver limit); stated bands are VHF III and UHF IV/V, so 435 MHz is uncertain | yes |

Not found, and therefore unknown: public data for the chips in the cheap
set-top boxes (AltoBeam ATBM78xx, MStar MSB12xx, Availink AVL6762/6862,
NationalChip GX, Ali, Montage) and for the Rafael R836/R850 tuners.

#### 9.2 Candidate receivers

Prices and availability change; "not confirmed" means I found no source,
not that the answer is no. Check the listing and, for boxes, the manual
search menu before buying.

| Rank | Candidate | Chips | Why | Not confirmed |
|---|---|---|---|---|
| 1 | USB stick with Si2168-D60 + Si2141: MyGica / Geniatech T230C2, also sold as August DVB-T210 v2.0 | as named | In the Linux kernel since 5.4; any frequency from 42 to 1002 MHz, so 435 MHz directly; 1.7, 5, 6, 7, 8 MHz in both the demodulator and the tuner driver; PLP selection; T2-Lite on the chip | current price and stock; whether a unit sold today still has these chips; T2-Lite lock without setting the profile |
| 2 | Hauppauge WinTV-dualHD | 2 x Si2168 + 2 x Si2157 | Ordinary retail product; in the kernel since 4.17; the Si2157 has the 1.7 MHz filter | price; the single-tuner WinTV-soloHD (about EUR 50 to 87) is listed as working but its chips are not confirmed |
| 3 | TBS5520SE USB box, or TBS6281SE PCIe card (USD 109.99) | Si2183 + Si2157 on the 5520SE per a kernel log | The vendor states T2 and T2-Lite, 1.7 to 8 MHz and FFT 1K to 32K; the open TBS driver sets the profile to "any" and reports C/N, bit error rate and uncorrected blocks; sold direct in USD | the 5520SE price; the chips on the PCIe cards |
| 4 | Set-top box with documented manual tuning: Matchmaster 22MM-STB-T2 (Jaycar XC4936) class | not known | Its manual documents frequency entry in kHz and a 6 / 7 / 8 MHz choice | HEVC decoding; chipset |
| 5 | HEVC set-top box: Edision Picco T265 (HEVC, 10-bit per a reseller), Mecool KT1 (Android, HEVC Main 10, AVL6762 + MxL608 per a forum post), or one of the boxes the Australian repeater page lists for 445.5 MHz (Strong SR5434, MagicSee C300, GT Media V7 Plus, "VMADE DVB-T2") | mostly not known | The HEVC picture test on a stand-alone decoder | manual frequency and bandwidth entry for the Edision and Mecool; 6 MHz in their menus |
| 6 | Raspberry Pi TV HAT | Sony CXD2880 | A second silicon vendor for about EUR 22; 1.7 MHz T2 in the driver | being discontinued; driver forces T2-Base; 435 MHz lies between its stated bands |

Also reported: the author of the GNU Radio T2 transmitter used a PCTV
292e stick (Si2168) as reference receiver with a bladeRF and states that
T2-Lite and 1.7 MHz work in the transmitter. The 292e is discontinued.

**Recommended** purchase if the user owns none of these: one stick from
rank 1 or 2 (free tuning, statistics, 1.7 MHz, about the cost of a meal)
and one HEVC set-top box with manual tuning from rank 4 or 5. Two
different chips matter more than two receivers: a signal that both a
Silicon Labs and a Sony or Chinese demodulator accept is far more likely
to be standard-conformant.

#### 9.2a A receiver the user owns: TBS5530 USB box

Reported by the user on 13 Dec 2026. What the vendor page and the TBS
Linux driver say (both read):

| Item | Finding |
|---|---|
| Chips | Sony CXD2878 demodulator with a Sony ASCOT3-family tuner for the terrestrial input (driver file `tbs5530.c` attaches `cxd2878` and configures an ASCOT3 crystal); a Montage M88RS6060 for satellite. Not the Silicon Labs chips of the TBS5520SE |
| DVB-T2 | "DVB-T2 and T2-Lite"; bandwidths 1.7, 5, 6, 7, 8 MHz; FFT 1K to 32K, so 2K is listed; all seven guard intervals; code rates 1/2 to 5/6 |
| DVB-T | 6, 7, 8 MHz only: it is not a receiver for the 2 MHz DVB-T mode either |
| Frequency range | "VHF band, UHF band"; no figures. 435 MHz should be inside; 23 cm is not, so the downconverter or B210 replay is needed |
| Input level, antenna power | not stated. Use the DC block anyway |
| Software | Windows BDA driver and Linux driver (TBS's own tree, firmware `dvb-usb-id5530.fw`); no application named. Video is decoded on the PC, so HEVC depends on the player, not on the box |
| Not stated or not checked | QPSK is missing from the page's T2 constellation list (probably an omission, to be tested first); multiple PLPs; which T2 profile the `cxd2878` driver selects; which statistics it reports |

What this changes:

- The TBS5530 is the reference receiver for test S0 and for S1 to S9,
  including standard 1.7 MHz and T2-Lite, without waiting for a purchase.
- It is a Sony design. The USB tuner to buy should therefore be a
  Silicon Labs one (rank 1 or 2), so that two different demodulator
  families check the transmitter. Rank 3 (TBS5520SE) adds little now.
- An HEVC set-top box with manual tuning is still wanted for the
  stand-alone picture test.

**Decided** (user, 11 Dec): the user already has commercial T2 receivers.
**Unknown**: their make and model (question 1 of section 11). They come
first; the list above fills gaps.

#### 9.3 Receivers the user already has: HiDes

| Question | Finding | Source quality |
|---|---|---|
| Does the HV-120 receive DVB-T2 | No. Its manual calls it a DVB-T receiver; HiDes's current product page lists no DVB-T2 product at all | manual on an aggregator site; vendor page read |
| Bandwidths | 2 to 8 MHz DVB-T (2, 2.5, 3, 4, 5, 6, 7, 8 MHz), manual frequency, bandwidth and PID entry | secondary |
| Frequency | 100 to 950 MHz; the HV-120-1.2G variant adds 1200 to 1300 MHz directly, other variants add 2.4 GHz | secondary |
| Video codecs | MPEG-2 and H.264 (High profile, level 4.1). No H.265 is mentioned anywhere | secondary |
| HV-110, HV-122 | DVB-T only as well | secondary |

Consequences:

- The HV-120 stays the reference receiver for DVB-T and plays no part in
  T2 tests.
- **An H.265 program sent over DVB-T will show no picture on an HV-120**
  as far as the sources go (lock and audio should be unaffected). This
  must be confirmed on the user's own unit in phase H (test H3), and it
  means H.265 is an option per transmission, not a new default, as long
  as HiDes receivers are in use among the stations served.

### 10. Tests with commercial receivers

Set-up for all: source, attenuators and DC block per section 2, about
-50 dBm at the receiver; the receiver's manual search with frequency and
bandwidth entered by hand. Record for each case: lock yes/no, time to
lock, the receiver's quality and strength read-outs, picture and sound,
and for a Linux tuner the C/N, bit error rate and uncorrected-block
counters over 10 minutes.

Pass, unless stated otherwise: lock within 5 s of starting the search;
picture and sound for 10 minutes without a visible or audible fault; on a
Linux tuner 0 uncorrected blocks in 10 minutes.

| Test | Source | What | Phase |
|---|---|---|---|
| H1 | board, DVB-T | H.264 program over DVB-T on each receiver in use, as the baseline | H |
| H2 | board, DVB-T | H.265 program (Main profile, 8-bit, 720p) over DVB-T on each HEVC-capable receiver; then Main 10 | H |
| H3 | board, DVB-T | H.265 program on the HiDes HV-120: record exactly what it does (no picture, error message, audio) | H |
| S0 | B210 playing gr-dtv files | No firmware involved. 6 MHz, 2K, 16k frames, QPSK 1/2, GI 1/32, PP4, long frames with time interleaving on, at 435.25 MHz or the receiver's nearest tunable frequency. Then one change at a time: short frames (60 symbols); time interleaving off; one FEC block per interleaver block; 16-QAM, 64-QAM, 256-QAM; rotation on; each guard interval and pilot pattern pair. As a control, an 8K mode like a broadcast | T0 |
| S1 | board, T2 | 6 MHz QPSK 1/2 default mode: lock, picture (H.264 test card) | T1 |
| S2 | board, T2 | Each constellation at 1/2 and 5/6; the other code rates at one constellation | T1 |
| S3 | board, T2 | Each guard interval and pilot pattern pair | T1 |
| S4 | board, T2 | Frame length and time-interleaver settings that S0 found acceptable, plus the default the firmware will ship with | T1 |
| S5 | board, T2 | H.265 program over T2 at 6 MHz, and the low-rate case T2 is for: QPSK 1/2 with a 1 Mbit/s class H.265 program | T1 |
| S6 | B210 replaying a capture of the board's 2 MHz mode at three times the rate | The x3 replay of test B3: the board's scaled 2 MHz signal as a standard 6 MHz one | T1 |
| S7 | board, T2 with noise added | Threshold on one Linux tuner: C/N at which uncorrected blocks appear, against the standard's figure, for QPSK 1/2, 16-QAM 3/4, 64-QAM 2/3 | T1 |
| S8 | board, T2 | 23 cm: through the user's downconverter if there is one, otherwise a B210 capture at 1 255 MHz replayed at 435 MHz | T1 |
| S9 | board, T2 | T2-Lite signalling and rates 1/3 and 2/5; standard 1.7 MHz on receivers that offer it | T4 |

The matrix to fill in for S0 and again for S1 to S5, one row per receiver:

| Receiver (chip) | 6 MHz | 2K | 16k frames | Short frames | TI off | 256-QAM | Rotation | HEVC | Tunes 435 MHz | 1.7 MHz | T2-Lite |
|---|---|---|---|---|---|---|---|---|---|---|---|
| TBS 5530 (Sony CXD2878), 14 Dec 2026 | yes | yes | yes | | yes | | | | yes | yes | |
| (user's receiver 1) | | | | | | | | | | | |
| (user's receiver 2) | | | | | | | | | | | |
| (Linux USB tuner) | | | | | | | | | | | |

What is verified and what is not: [verified_results.md](verified_results.md). Procedure and scripts of the
bench: [bench_regression.md](bench_regression.md).
Empty fields are not tested.

What S0 decides before any firmware is written: whether 2K is acceptable
to real receivers at all (if not, the commercial receivers cannot check
our transmitter in any mode, and the plan's fallback is the reference
model plus captures only); whether "time interleaving off" may be the
default; how short a frame may be.

## Part 3: per phase

| Phase | Must pass | Board steps |
|---|---|---|
| H | host ingest and multiplexer tests; H1 to H3 | yes |
| T0 | S0; the reference chain's own simulation matrix (port plan 7.3); FEC library bit-exact against gr-dtv | benchmarks only, RF muted |
| T1 | simulation matrix for transmit; B1 to B4; S1 to S8 | yes |
| T2 | simulation matrix for receive; R1 to R6 at 2 MHz; board-to-board 2 MHz QPSK 1/2 and 3/4, 10 minutes, 0 bad packets; DVB-T regression | yes |
| T3 | R1 to R6 at 6 MHz to 64-QAM, hardware back end within 0.5 dB of software | yes |
| T4 | S9 | yes |

Criteria used throughout, in one place:

| Quantity | How measured | Pass |
|---|---|---|
| Lock | P1, L1 and TS lock flags of the daemon; the receiver's own indicator | within two T2 frames on our boards; within 5 s on a commercial receiver |
| L1 | L1-pre and L1-post CRC; fields compared with the transmitter's settings | every frame good at -50 dBm without added noise; no field differs |
| Packet errors | the deterministic test stream, checked packet by packet; `bad_pkts` | 0 in 10 minutes |
| Bit error rate | LDPC-corrected bits and BCH-corrected frames in the daemon; Linux tuner counters | no BCH failure and no uncorrected block in 10 minutes |
| MER | reference model on a capture; the core's own reading | transmitter at or above 30 dB; the core's reading within 1 dB of the model between 8 and 28 dB |
| Threshold | noise added at a known level | software back end within 1.5 dB of the standard's C/N figure; hardware back end within 0.5 dB of software |

## 11. Open questions for the user

1. Which commercial DVB-T2 receivers do you have (make and model, and if
   known the chip)? Do any of them have manual frequency entry, and a
   6 MHz bandwidth setting?
2. Will you buy a Linux-supported USB tuner (rank 1 or 2) and, if your
   receivers lack it, an HEVC set-top box with manual tuning?
3. What is the output power of the PlutoSky R2's amplifier, and which
   attenuators, couplers and dummy loads are on the bench?
4. Is there a 23 cm downconverter for consumer receivers on the bench?
5. Does the bench B210 helper (`b210_dev.py`) already transmit files, and
   may it be added to the repository under `fpga/dvbt/sim`?
6. For receivers that cannot tune 435 MHz: do you accept cabled tests on
   a broadcast-band frequency, or should those receivers be left out?
7. Which HiDes receivers are in use among the stations you serve, so that
   the H.265 compatibility note names them?

## 12. Answers from the user (13 Dec 2026)

- Receivers owned: a TBS5530 USB box (section 9.2a), and set-top boxes
  whose make and model are still to be given (question 1 stays open for
  those).
- Purchase: yes, a Linux USB tuner and an HEVC set-top box with manual
  tuning (question 2).
- PlutoSky R2 amplifier: under 1 W, so at most +30 dBm and about 80 dB of
  total attenuation to reach -50 dBm (question 3; the attenuators on the
  bench are still to be listed).
- 23 cm downconverter: there is one; its model and local-oscillator
  frequency are still needed to plan test S8 (question 4).
- Standard 1.7 MHz is in scope, so the 1.7 MHz part of test S9 runs in
  phase T1 on receivers that offer 1.7 MHz (among those surveyed, only
  Linux tuners with Si2168, Si2183 or Sony chips do).
- T2 runs on the PlutoSky R2 and the LibreSDR only.

## 13. Sources

Repository (branch `feat/plutoskyr2-dvbt` at feaccde):
`fpga/dvbt/docs/qam_rx_port_plan.md`, `fpga/dvbt/docs/qam_rx_dev_notes.md`,
`fpga/dvbt/sim/grdtv/*`, `fpga/dvbt/sim/addnoise.py`, `fpga/dvbt/README.md`,
`doc/plutoskyr2_dvbt.md`.

Standards: ETSI EN 302 755 V1.4.1 (Table 65 sample periods, Table 58
pilot and guard interval pairs, clause 8.3.1 frame length, clauses 6.5
and 7.2.3 time interleaving, Annex I T2-Lite); ETSI TS 102 831 V1.2.1
(Table 45, C/N figures).
<https://www.etsi.org/deliver/etsi_en/302700_302799/302755/01.04.01_60/en_302755v010401p.pdf>,
<https://www.etsi.org/deliver/etsi_ts/102800_102899/102831/01.02.01_60/ts_102831v010201p.pdf>

Web sources. "Read" means the page or file itself was read during this
research; "secondary" means a forum, reseller, wiki or search summary.
The research was done by two search agents on 13 Dec 2026; I did not
re-open every page myself.

GNU Radio and reference material:

- gr-dtv block list and examples (read):
  <https://github.com/gnuradio/gnuradio/tree/main/gr-dtv/grc>,
  <https://github.com/gnuradio/gnuradio/tree/main/gr-dtv/examples>,
  <https://raw.githubusercontent.com/gnuradio/gnuradio/main/gr-dtv/examples/vv010-2kfft.grc>
- gr-dvbt2, the origin of the gr-dtv T2 transmitter (read):
  <https://github.com/drmpeg/gr-dvbt2>
- Its author on the PCTV 292e, T2-Lite and 1.7 MHz (secondary):
  <https://nuand.com/forums/viewtopic.php?p=6182>
- DVB verification streams and their documentation (read):
  <https://dvb.org/?p=18142>,
  <https://dvb.org/wp-content/uploads/2021/01/T2_0587_DVB-T2-ReferenceStreamsDocumentation1_2-.pdf>,
  <https://dvb.org/wp-content/uploads/2021/02/T2StreamsParameterSets84.xlsx>
- OnAir README on a public fork (read): <https://github.com/bellx2/OnAir>
- sdr-dvb-pipelines (read): <https://github.com/pe1itr/sdr-dvb-pipelines>
- sdr_receiver_dvb_t2 (read): <https://github.com/Oleg-Malyutin/sdr_receiver_dvb_t2>
- Common Simulation Platform (read): <https://sourceforge.net/projects/dvb-t2-csp/>
- DekTec DTA-2131 and DTA-2138 (secondary):
  <https://www.sencore.com/wp-content/uploads/2020/04/DTA-2131.pdf>,
  <https://www.sencore.com/product/dta-2138-dektec-dvb-c2-t2-receiver-for-pci-express-bus/>

B210:

- Ettus B200/B210 manual: master clock, input limit, output power (read):
  <https://files.ettus.com/manual/page_usrp_b200.html>
- Specification sheet (secondary):
  <https://mm.digikey.com/Volume0/opasdata/d220001/medias/docus/7161/b200_b210_spec_sheet-3236990.pdf>
- The 0 dBm against -15 dBm discussion (secondary):
  <https://go.mail-archive.com/usrp-users@lists.ettus.com/msg03281.html>
- AD9361 data sheet (secondary): <https://www.analog.com/AD9361/datasheet>

Demodulators, tuners and Linux drivers:

- Si2168 family data short (read):
  <https://www.skyworksinc.com/-/media/Skyworks/SL/documents/public/data-shorts/Si21682-D60_short.pdf>
- Si2141 data short (read):
  <https://www.skyworksinc.com/-/media/SkyWorks/SL/documents/public/data-shorts/Si2141-short.pdf>
- Kernel drivers (read):
  <https://raw.githubusercontent.com/torvalds/linux/master/drivers/media/dvb-frontends/si2168.c>,
  <https://raw.githubusercontent.com/torvalds/linux/master/drivers/media/dvb-frontends/cxd2841er.c>,
  <https://raw.githubusercontent.com/torvalds/linux/master/drivers/media/dvb-frontends/mn88472.c>,
  <https://raw.githubusercontent.com/torvalds/linux/master/drivers/media/dvb-frontends/mn88473.c>,
  <https://raw.githubusercontent.com/torvalds/linux/master/drivers/media/dvb-frontends/cxd2880/cxd2880_top.c>,
  <https://raw.githubusercontent.com/torvalds/linux/master/drivers/media/tuners/si2157.c>,
  <https://raw.githubusercontent.com/torvalds/linux/master/drivers/media/tuners/r820t.c>,
  <https://raw.githubusercontent.com/tbsdtv/linux_media/latest/drivers/media/dvb-frontends/si2183.c>
- Linux DVB properties (read):
  <https://docs.kernel.org/userspace-api/media/dvb/fe_property_parameters.html>

Products:

- Geniatech T230C2, Hauppauge WinTV-dualHD, PCTV 292e, DVB-T2 USB device
  list (secondary, linuxtv.org wiki):
  <https://linuxtv.org/wiki/index.php/Geniatech_T230C2>,
  <https://www.linuxtv.org/wiki/index.php/Hauppauge_WinTV-dualHD>,
  <https://linuxtv.org/wiki/index.php/DVB-T2_USB_Devices>
- TBS5530 product page and Linux driver (read):
  <https://www.tbsdtv.com/products/tbs5530-multi-standard-universal-tv-tuner-usb-card.html>,
  <https://raw.githubusercontent.com/tbsdtv/linux_media/latest/drivers/media/usb/dvb-usb/tbs5530.c>
- TBS5520SE and TBS PCIe cards (read, vendor pages):
  <https://www.tbsdtv.com/products/tbs5520se_multi-standard_tv_tuner_usb_box.html>,
  <https://shop.tbsdtv.com/dvbt2-tv-tuner-pcie_c12>
- Set-top box manual with frequency entry in kHz (read):
  <https://media.jaycar.com.au/product/resources/XC4936_manualMain_159033.pdf>
- Edision Picco T265 (read, quick guide; 10-bit from a reseller):
  <https://www.kosmosat.gr/pdf/Edision_PICCO-T265_Mini_Manual_ENG.pdf>
- Mecool KT1 (secondary):
  <https://www.cnx-software.com/2021/04/18/mecool-kt1-4k-av1-android-tv-stb-ships-with-dvb-t2-tuner/>
- Raspberry Pi TV HAT (secondary):
  <https://www.raspberrypi.com/documentation/accessories/tv-hat.html>
- 6 MHz DVB-T2 as a national standard (secondary): <https://dvb.org/?p=13740>

Amateur television:

- Repeater transmitting DVB-T2 on 445.5 MHz and the boxes it lists
  (secondary): <https://amateurradio.com.au/repeaters/vk3rtv>
- BATC forum on 1.7 MHz T2 and its real width (secondary; the forum
  could not be opened, search summaries only):
  <https://forum.batc.org.uk/viewtopic.php?p=29160>,
  <https://forum.batc.org.uk/viewtopic.php?p=28658>
- BATC Knucker narrow-band DVB-T receiver (read):
  <https://wiki.batc.org.uk/Knucker>

HiDes:

- Current product page, no DVB-T2 product (read):
  <https://www.hides.com.tw/product_eng.html>
- HV-120 manual (secondary, aggregator):
  <https://www.manualslib.com/manual/2046565/Hides-Hv-120.html>
- HV-110 and HV-120 variants, bandwidths and codecs (secondary):
  <https://oe7dbh.blogspot.com/2023/11/hv110-and-hv120-dvb-t-receiver.html>

Not confirmed, in one place:

- Which receivers the user owns.
- Whether any consumer receiver accepts 2K with 16k frames, short
  frames, or time interleaving off: no report found.
- T2-Lite acceptance by consumer set-top boxes.
- Chipsets, HEVC support and manual tuning of most named set-top boxes;
  current prices and stock of all products.
- A consumer receiver behind a 23 cm downconverter.
- Whether OnAir decodes 2K at 6 MHz; whether the Common Simulation
  Platform reads a capture.
- The B210 clone's limits, MER floor and exact sample rates.
- Input damage levels of the consumer receivers.
- The HiDes facts are from secondary sources except the absence of a T2
  product on the vendor's page.
