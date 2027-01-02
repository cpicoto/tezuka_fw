# Amplifier keying (PTT) on the PlutoSky R2

One output that keys an external RF amplifier only while the DVB-T daemon transmits. Written for the KH6HTV 70-9B,
which draws about 7.6 A whenever it is keyed, with or without a signal.

| | |
|---|---|
| Pin | header JP5 pin 3 (EXT_IO1_P, ball K19, 1.8 V), high = transmit |
| Register | `dvbt_tx_0` 0x28 (0x43C40028), announced by CAP_VER bit 10 (`HAS_PTT=1`, PlutoSky R2 only) |
| Write 3 | on |
| Write 1 | keep on; does nothing when it is off |
| Write 0 | off at once |
| Read | bit 0: the pin |

**The pin gives 1.8 V and a few mA. It drives a transistor, never the amplifier or a relay coil.** KH6HTV amplifiers
transmit when PTT is pulled to ground and are in standby when it is open.

## Watchdog

The FPGA lets go 0.5 s (`PTT_TIMEOUT`) after the last write, and then only a new 3 switches the pin on. The daemon
writes 1 from its transmit loop, so a program that has died or hangs, or a stopped Linux, puts the amplifier in standby.
The pin is low after configuration and in reset. While the FPGA is not configured the pin may be pulled up weakly:
the transistor needs a resistor of about 2.2 kohm from base to ground.

## Order

- Start: modulator runs with the RF muted, PTT on, `ptt_lead_ms` (100 ms), RF on.
- End, for every way off the air: RF off, 20 ms, PTT off (`rf_tx_mute`).
- PTT lost during a transmission (the loop was held up for 0.5 s): RF off, PTT on again, `ptt_lead_ms`, RF on. Access
  log: `PTT_LOST`.

## Settings

Off by default. Transmit page, admin settings; or `POST /api/admin/tx_rf` with `"ptt":true` and `"ptt_lead_ms":100`
(10 to 1000), only while off the air. `GET /api/tx/status` has `"ptt":{"supported","enabled","on","lead_ms"}`.

It follows everything the DVB-T daemon sends (DVB-T, DVB-T2, FM and AM ATV). It does not follow the FM radio of the
AllStar node or other SDR programs.

## Checks

- `fpga/dvbt/sim/run_ptt.sh`: the register and the watchdog (Verilator)
- `app/dvbt/test/tx_ptt.sh`: the order in the daemon, on a PC
