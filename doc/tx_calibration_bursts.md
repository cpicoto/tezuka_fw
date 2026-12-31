# Bursts on the transmit frequency while the transmitter is off

**Rule: while the transmitter is off, `calib_mode` of the AD9361 must be `manual_tx_quad`.** Never write `auto` or
`manual` to it, and set `manual_tx_quad` again after anything that starts the chip driver anew.

Issue #130 stays open as a reminder of this.

## What happened (December 2026)

A Fishball 7020 that was off the air sent a burst of about 0.1 s on its transmit frequency every few seconds, 45 to 55 dB
above the background at a receiver on the same bench. Its status said "off" the whole time: the TX LO powered down and
both outputs at -89 dB. **The settings the board reports do not show these bursts; only a second receiver does.**

## Why

- In the modes `auto` and `manual` the Linux driver (`ad9361.c`) runs its TX quadrature calibration at every change of the
  sample clock or of the filter width, of the receiver too: `ad9361_update_rf_bandwidth()` calls `ad9361_tx_quad_calib()`.
  That switches the TX LO on for the time it takes, even when it is powered down, and off again after it.
- `manual`, in spite of its name, only stops the calibration at a change of the TX frequency. `manual_tx_quad` stops both.
- A receiver in Automatic looks at 8 MHz every fourth time and changes the clock for it (`rx_auto_scan()`): two bursts
  each time.
- `watchconsoletx.sh` sets `manual_tx_quad` once in the boot, so a board normally has it. Two things lost it:
  - **a restart of the chip driver** (unbind and bind, or `initialize` in debugfs): the driver starts in `auto`. The start
    script does it when the receiver device is missing after the boot ("Tuning TX FAILED");
  - **the arm request of the SDR mode** (`POST /api/admin/sdr_mode`), which wrote `auto`.

## The fix

Both places that mute the transmitter set the mode too: `rf_tx_mute()` in `app/dvbt/src/dvbt_tx_daemon.c` and `tx_mute()`
in `package/dvbt/S99dvbt`. Every way to "off" goes through one of them. Keep the mode in there, and do not add a way to
switch the transmitter off that goes around them.

A restart of the chip driver loses the other settings of the boot as well, such as the manual control of the output pins
(register 0x26, for PTT and the LNB supply). Code that restarts the driver has to set these again.

## The calibration at key-up

The driver calibrates once at its start, with the TX LO on 2450 MHz. Those values do not fit other frequencies. Measured on
a PlutoSky R2 at 437.75 MHz (TX2, 2 MHz channel, -18 dB with +10 dB drive, two rounds each):

| | Values of the start | Calibrated at 437.75 MHz |
|---|---|---|
| Mirror image, against the signal | -33 dB | -53 dB |
| DVB-T2 16-QAM 5/6, SNR at a B210 | 28.3 and 28.4 dB | 29.8 and 29.9 dB |
| DVB-T2 256-QAM 5/6, SNR at a HackRF Pro | 23.9 dB | 25.2 and 25.3 dB |
| DVB-T 64-QAM 7/8, SNR at a HackRF Pro | 25.1 and 25.1 dB | 25.7 and 25.8 dB |

At 1262.5 MHz the image was at -37 dB with the values of the start and at -52 dB after a calibration there.

So `rf_tx_calibrate()` in `app/dvbt/src/dvbt_tx_daemon.c` writes `tx_quad` to `calib_mode` at a key-up and at a hop on the
air, after the LO is on and before the output is opened. It takes about 25 ms, in which the receiver of the board stands
still too, so it runs only

- at the first key-up, and at the first one after an SDR program had the radio;
- when the frequency is more than 0.5 % away from the last calibration, or the filter width is another one;
- when the chip is 15 degrees warmer or colder than at the last one.

A calibration can fail: once in about 40 on the bench, at 435.25 MHz and 6 MHz, for a reason not found. The values it leaves
are far off (carrier leak above all). The chip reports it in bits 0 and 1 of registers 0x0A7 and 0x0A8; the program then
tries once more and, if that fails too, goes back to the values from before with the force bits of register 0x09F.

This is no burst "while the transmitter is off": both outputs are at -89 dB, and the signal follows at once.

## Tests

| Test | When |
|---|---|
| `app/dvbt/test/tx_cal_mode.sh` (part of `make test`) | Any change. The mode after the start script, a start of the daemon and an arm request, and no other value for it in the sources |
| `app/dvbt/test/tx_off_bursts.py` (two boards, does not transmit) | Changes to the clock, the receiver's search, muting, the start script or the kernel's AD9361 driver |

For the second one, tune the listening board to the transmit frequency of the other one, which must be off the air, armed
and in Automatic without a signal. The TX LO must be on that frequency (after a boot it is on 2450 MHz until the first
transmission). Then: `tx_off_bursts.py <board under test> <listening board>`. It passes with no burst and at least 4 clock
changes; without clock changes it says nothing about the fault.

## Results at 1262.5 MHz

| | Time | Clock changes | Bursts |
|---|---|---|---|
| Before the fix | 35 s | 13 | 13 |
| With the fix, armed by an arm request | 45 s | 16 | 0 |

The signal is not worse without the calibration. DVB-T2 QPSK 1/2 after a search, received by the second board:

| | Lost packets | MER, median (range) |
|---|---|---|
| 6 MHz, no calibration | 0 of 51,377 | 23.5 dB (21.8 to 25.6) |
| 3 MHz, no calibration | 0 of 23,047 | 22.9 dB (20.0 to 27.5) |
| 6 MHz, calibrated once on the air | 0 of 63,095 | 23.1 dB (21.3 to 25.4) |

Another run, after a restart of the board and without any calibration, 10 to 20 s each:

| | Level | Lost packets | MER |
|---|---|---|---|
| 1 MHz QPSK 5/6 | -15 dB | 0 of 6,605 | 17.4 to 27.1 dB |
| 1 MHz QPSK 5/6 | -5 dB | 0 of 6,562 | 17.1 to 27.5 dB |
| 1 MHz QPSK 5/6 | 0 dB | 0 of 6,997 | 16.6 to 23.2 dB |
| 62.5 kHz 256-QAM 1/2 | -15 dB | 0 of 1,941 | 16.0 to 18.6 dB |
| 62.5 kHz 256-QAM 1/2 | -10 dB | 0 of 2,038 | 16.3 to 18.3 dB |

Not tested: a restart of the chip driver at a real start with this fix; the fix on a LibreSDR or a PlutoSky R2; 16-QAM,
64-QAM and 256-QAM above rate 1/2 without the calibration; Automatic on a real 8 MHz signal.
