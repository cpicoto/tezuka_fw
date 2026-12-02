# Performance baseline: latency and link quality

Measured on the bench with a LibreSDR (xc7z020, RX + TX) and a Pluto+ (xc7z010, TX only),
2 MHz DVB-T, QPSK 2/3, GI 1/32 (2,010,695 bit/s), TX2 → RX2 over small in-room antennas.
Callsign AD7NP. Use these numbers as the reference that later changes are compared against.

## Tools

| Tool | What it measures |
|---|---|
| `tools/latency_probe.py` | End-to-end TS latency with one clock (the PC sends timestamped packets and reads them back from the RX), key-up and unkey times. `--transport tcp|udp|rtmp`, `--burst-s` for an OBS-like start-up burst. |
| `tools/link_bench.py` | The threshold: steps the TX level down live and reads the receiver's own counters (decoded / bad packets, RS corrections, lock, RSSI). |
| `tools/iq_analyze.py` | Raw IQ capture on a board and offline analysis: MER, CFO, clock offset, phase wander, spectrum, channel. |

## Latency (LibreSDR TX2 → RX2, 2 MHz)

| Path | Median | p95 | Notes |
|---|---|---|---|
| TCP `:9002` → decoded TS | 104 ms | 115 ms | 0 % loss. UDP is the same. |
| Same, RX daemon on the old `iio_readdev` pipe | 292 ms | 410 ms | 320 ms batches; fixed by direct DMA (`-D`). |
| RTMP after a 1.5 s OBS-like start-up burst | backlog 40 ms | | was ≈1.27 s of permanent extra delay before the live catch-up |
| Key-up (first input → RF unmuted) | 125–147 ms | | daemon `keyup_ms` |
| Unkey after an RTMP/TCP source closes | 0.10–0.21 s | | was 2.0–2.9 s |
| Unkey after UDP input stops | 0.55 s | | idle timer, `-U` |

Pluto+ TX2 → LibreSDR RX2 at 906 MHz: 102 ms median, 114 ms p95, 0 % loss.

## Link threshold (906 MHz)

`link_bench.py` headline: the threshold is the last TX attenuation above the hard edge below which
every step has errors. That edge is repeatable to about 1 dB. Isolated error bursts can appear a few dB
earlier ("first error"), so that number moves from run to run.

| Link | Threshold | First error | RX at the edge |
|---|---|---|---|
| LibreSDR TX2 → its own RX2 | −73 dB | −70 dB | RSSI 97.8, gain 73 dB (max) |
| Pluto+ TX2 → LibreSDR RX2, carrier 6.6 kHz off | −42 dB | −38 dB | RSSI 97.4, gain 73 dB (max) |
| Pluto+ TX2 → LibreSDR RX2, RX centred on the carrier | −42 dB | −36 dB | RSSI 95.9, gain 73 dB (max) |

All three links fail at the same receiver input level, with the RX gain at its maximum, so this is
the LibreSDR receiver's sensitivity limit: receiver improvements move it, TX changes mostly do not.

These were measured before pilot smoothing (now on by default). Separate sweeps drift by about ±2 dB
between runs, so compare receiver settings with `tools/pilot_ab.py` (paired, alternating) instead.

## Things learned on the way

- **Pick a frequency the antennas work on.** The in-room antennas are poor at 70 cm. At 435 MHz the
  direct signal was weak enough that reflections in the room modulated it by ±7 dB / ±70° at 17–60 Hz,
  capping MER near 8 dB on every path between boards. At 906 MHz the signal is ~20 dB stronger and the
  modulation is gone. The B210 sweep: 427/435 MHz 7–9 dB MER, 906–923 MHz 15–16 dB, 1243–1280 MHz 15 dB.
- **Self-loops hide clock problems.** TX and RX on one board share the reference and the BBPLL, so
  jitter or offsets cancel. Compare boards against an independent receiver (a B210 locked to 10 MHz).
- **The Pluto+ crystal is 7.3 ppm low** (−6.6 kHz at 906 MHz). The receiver decodes it error-free
  anyway, and the threshold is the same with the receiver centred on the carrier.
- **Analyzer MER and decoding can disagree.** Centring the RX on the carrier raised MER from 6.8 to
  12.5 dB in the raw-IQ analysis, while the FPGA receiver decoded slightly worse (earlier first error,
  occasional bursts). Use the receiver's own counters (`link_bench.py`) as the yardstick.
- **Receiver AFC is not worth adding** for now: it steers the receiver onto the carrier, which does not
  move the threshold and adds sporadic error bursts.
