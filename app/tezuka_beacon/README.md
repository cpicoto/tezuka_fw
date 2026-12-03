# tezuka_beacon — periodic ID beacon

Transmits the station callsign, locator and time at a regular interval in one
or more modes: **CW, RTTY, FT8, Q65, SSTV, FM-TV, AM-TV**, on any amateur band
the hardware can reach, up to 10 GHz (and 24 GHz with a transverter).

| Piece | Path | Role |
|-------|------|------|
| Generator | `app/tezuka_beacon/` → `/usr/bin/tezuka_beacon` | Builds one transmission and plays it through libiio |
| Scheduler | `board/tezuka/common/overlay_tezuka/root/beacon.sh` | MQTT-driven daemon: config, schedule, templates, GPS |
| Service | `overlay_tezuka/etc/init.d/S98beacon` | Starts the scheduler at boot |
| UI | `Dashboard/beacon.jsx` | Dashboard → Application → **Beacon** |

The package is selected by `tezuka_tools` (full firmware builds); the
flash-only mini builds do not include it.

## Using it

Open the Dashboard's **Beacon** page:

1. **Station**: callsign and locator (empty = the operator profile's
   `call`/`locator`), *Use GPS fix* (a GPS fix overrides the locator with a
   6-character one), IARU region (selects the band table), interval.
2. **RF path**: frequency plan (below), attenuation and digital level.
3. **Modes**: per mode, the frequency, mode parameters and message template.
   *In cycle* includes the mode in the periodic cycle; *Test now* transmits
   it once immediately (save first — tests use the saved configuration).
4. **Save configuration**, then enable the beacon with the top-right switch.

Cycles start on multiples of the interval (e.g. every 10 minutes at :00, :10,
… UTC) and run the enabled modes in order CW → RTTY → FT8 → Q65 → SSTV →
FM-TV → AM-TV. FT8/Q65 wait for their next WSJT-X slot. Frequencies outside
the amateur bands for the selected region are refused.

Message templates accept `{CALL} {LOC} {GRID4} {LAT} {LON} {TIME} {HHMM}
{DATE} {FREQ} {MODE}`. SSTV/TV image lines are separated with `|`; the first
line is drawn large. FT8/Q65 messages must be standard messages
(`CQ {CALL} {GRID4}`, `{CALL} BCN`, …); anything else is sent as ≤13
character free text, and a message that would only pack as a hashed call is
refused rather than sent as `<...>`.

The beacon will not key up while another application is transmitting (TX DMA
activity), and holds the console PTT (`watchconsoletx.sh`) through
`/tmp/ptt_hold` while on air.

## Frequency plans

| Plan | AD9363 LO | Use |
|------|-----------|-----|
| `direct` | f − a | 70 MHz – 6 GHz: 4 m … 6 cm |
| `doubler` | (f − a − b) / 2 | Up to 12 GHz with a passive mixer, e.g. 3 cm |
| `xvtr` | IF − a, IF = f − LOx (low side) or LOx − f (high side, spectrum inverted) | Any transverter |

*a* (TX1 baseband offset, default 50 kHz) keeps the carrier leakage and image
away from the signal; it is 0 for the TV modes.

### Doubler (2·LO + a + b)

TX1 carries the modulated signal at LO + a; TX2 carries a clean tone at LO + b
from the FPGA DDS. Feed TX1 and TX2 into the two ports of a mixer and keep the
**sum** product with a band-pass filter:

    RF = (LO + a) + (LO + b) = 2·LO + a + b

e.g. 10 368.2 MHz with a = 50 kHz, b = 40 kHz → LO = 5 184.055 MHz. Unwanted
products to filter: 2·LO (carrier leakage × leakage), 2·LO + a, 2·LO + b (one
side's leakage × the other), and the difference products near a − b. Keep the
TX2 level/attenuation such that the mixer's LO port is driven correctly and the
TX1 port stays linear (the TV modes and SSTV are not constant-envelope in AM).

Requires the AD9363 in 2T2R mode: `fw_setenv mode 2r2t` then reboot. Both
channels share one synthesizer, so any reference error is doubled along with
the LO, and the Libre TX NCO frequency correction is not valid for this plan.

## FPGA features used

No new HDL is needed. The generator uses what the existing bitstreams provide:

* **TX FIR interpolator ×8** (`tx_fir_interpolator`, Libre/Maia bitstreams):
  narrowband modes are generated at 1/8 of the DAC rate and interpolated in
  the FPGA, so DMA bandwidth and CPU are 8× lower and the image rejection of
  the interpolation is done by the FPGA filter (selected through the DDS
  `sampling_frequency` attribute; `--no-interp` disables it).
* **AXI-DDS on TX2** (doubler): the mixer LO tone comes from the DAC core's
  DDS, not from DMA — after the buffer is enabled the TX2 channels' data
  select is set back to DDS (pcore register 0x418), so TX2 is a spectrally
  clean tone with no CPU or DMA load.
* **DMA cyclic replay** (FM-TV / AM-TV): one or more full video frames are
  generated once and replayed by the DMA engine with no CPU involvement; all
  periodic components (sound subcarrier, its modulation tone) are rounded to
  whole cycles per buffer so the wrap is seamless.
* **AD9363 TX analog filter** (`rf_bandwidth`) set to the signal bandwidth.

Possible future HDL work: native FPGA CW/FSK/GFSK modulators driven by a
symbol FIFO, which would make the narrowband modes independent of the CPU
entirely.

## Signal quality

* CW: raised-cosine keying (≈5 ms), keying sidebands −64 dBc at 200 Hz.
* RTTY / FT8 / Q65 / SSTV: continuous-phase FSK from a 14-bit NCO; FT8 uses the
  WSJT-X GFSK (BT = 2) pulse; ramps at start/end.
* FM-TV: PAL/NTSC composite, pre-filtered, default 2 MHz deviation, FM sound
  subcarrier (default 6.5 MHz).
* AM-TV: negative modulation, vestigial sideband filter (−1.25/+5.5 MHz),
  AM sound carrier (default 5.5 MHz).

Verified on the host: FT8 and all Q65 periods/submodes decode in WSJT-X
`jt9`, RTTY in `minimodem`, SSTV M1/S1/R36 in an SSTV decoder, ATV frames
demodulate to the expected raster.

## Command line

```
tezuka_beacon --mode cw|rtty|ft8|q65|sstv|fmtv|amtv --freq HZ [options]
  --text S        message (CW/RTTY text, FT8/Q65 message)
  --line S        ID card line for SSTV/TV (repeatable, first = callsign)
  --wpm N --cw-tail S --rtty-baud B --rtty-shift HZ
  --audio HZ      FT8/Q65 audio offset above --freq (default 1500)
  --q65-period S  15|30|60|120|300 --q65-sub A..E
  --sstv m1|s1|r36   --fm (narrowband FM sub-modulation, --fm-dev HZ)
  --tv pal|ntsc --tv-rate HZ --tv-dev HZ --tv-sound HZ --duration S
  --plan direct|doubler|xvtr --xvtr-lo HZ --xvtr-side low|high
  --offset HZ     baseband offset (direct/xvtr) --off-a HZ --off-b HZ (doubler)
  --gain DB --gain2 DB --tx2-level 0..1 --level 0..1 --rate SPS --no-interp
  --at EPOCH      start time (UNIX seconds, fractional)
  --uri URI       IIO context (default local)
  --out F.cs16    write IQ instead of transmitting  --wav F.wav --wav-rate HZ
  --ptt-file F    hold PTT through watchconsoletx.sh while on air
  --info          print the plan and capabilities as JSON and exit
```

Examples:

```sh
tezuka_beacon --mode ft8 --freq 144174000 --text "CQ F4XYZ JN18"
tezuka_beacon --mode fmtv --freq 10450000000 --plan doubler --line F4XYZ --line JN18EU
tezuka_beacon --mode q65 --freq 10368200000 --plan xvtr --xvtr-lo 9936000000 --q65-period 60 --q65-sub C --text "CQ F4XYZ JN18"
tezuka_beacon --mode sstv --freq 144500000 --sstv r36 --line F4XYZ --wav /tmp/r36.wav   # audio file only, no RF
```

It builds on a PC against libiio (`make`), which is handy for generating
`--wav`/`--out` test files.

## MQTT interface

| Topic | Payload |
|-------|---------|
| `cmd/beacon/config` | JSON object, deep-merged into `/mnt/jffs2/beacon.json` |
| `cmd/beacon/enable` | `1`/`0` |
| `cmd/beacon/run` | run one cycle now |
| `cmd/beacon/test` | mode name: transmit it once now |
| `cmd/beacon/stop` | abort |
| `state/beacon/config` | full configuration (retained) |
| `state/beacon/status` | `{state, mode, freq, next, last:{result,mode,msg,time}}` |
| `state/beacon/bands` | `[{name, lo, hi}]` for the region |
| `state/beacon/caps` | `{tx2, interp, rate}` |

The last transmission's output is kept in `/tmp/beacon_tx.log`.

## Licenses

`third_party/` holds unmodified copies of ft8_lib (MIT), the WSJT-X Q65 QRA
code (GPL-3.0-or-later) and font8x8 (public domain); see
`third_party/README`. FT8 and Q65 are protocols by Joe Taylor K1JT and the
WSJT development group.
