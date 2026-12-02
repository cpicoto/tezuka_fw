#!/usr/bin/env python3
"""Error-free threshold of a DVB-T link, measured by the receiver itself.

Keys the TX board once on the SD test card, then lowers its output step by step
(live /api/tx/atten, no re-keying) while reading the RX board's own counters:
TS packets decoded, bad packets (RS failures) and RS corrections, plus lock and
RSSI. The headline number is the threshold: the lowest TX level at which the
link is still clean (no bad packets, TS lock held, packet rate within 5% of the
strong-signal rate). Every dB a change moves the threshold is a real dB of
sensitivity or of transmit quality.

Search: coarse steps (default 5 dB) until the link stops being clean, then
1 dB steps from the last clean level, stopping after two unclean steps.

TX radiates on the port you choose, so the same rules as board_test.py apply:
dummy loads on the TX ports, or a deliberately tiny antenna link, on a
frequency you are licensed for.

  python tools/link_bench.py <tx-host> --rx-host <rx-host> --dummy-loads \\
      --rf-port 2 --freq 906 --callsign <CALL> --csv bench.csv
"""
import argparse
import json
import statistics
import sys
import time

import board_test as bt


def rx_window(rx, settle, window):
    """Counters over `window` seconds after `settle`; lock sampled every 0.5 s."""
    time.sleep(settle)
    a = rx.rx_status()
    t0 = time.time()
    locks, rssi, gain, icfo, fcfo = [], [], [], [], []
    s = a
    while time.time() - t0 < window:
        time.sleep(0.5)
        s = rx.rx_status()
        f = s.get("fpga", {})
        locks.append(bool(s.get("ts_locked")) and bool(f.get("eq_locked", True)))
        rssi.append(s.get("rssi_db"))
        gain.append(s.get("gain_db"))
        icfo.append(f.get("icfo_bins"))
        fcfo.append(f.get("fcfo_hz"))
    dt = time.time() - t0

    def rate(k):
        return ((s.get(k) or 0) - (a.get(k) or 0)) / dt

    def med(v):
        v = [x for x in v if x is not None]
        return round(statistics.median(v), 1) if v else None
    return {"ok_per_s": round(rate("ok_pkts"), 1), "bad_per_s": round(rate("bad_pkts"), 2),
            "rs_per_s": round(rate("rs_fixes"), 1), "lock_pct": round(100.0 * sum(locks) / max(1, len(locks)), 1),
            "rssi_db": med(rssi), "rx_gain_db": med(gain), "icfo_bins": med(icfo), "fcfo_hz": med(fcfo),
            "bad": (s.get("bad_pkts") or 0) - (a.get("bad_pkts") or 0)}


def summarize(res, last_clean=None):
    """Headline numbers from res["steps"].

    cliff        the strongest level from which every weaker level tested had errors: the hard edge
                 of the link, repeatable to about 1 dB. The threshold is the level just above it.
    first_error  the strongest level with any error. Isolated bursts can show up a few dB above the
                 cliff, so this one moves around from run to run.
    """
    levels = sorted({s["atten_db"] for s in res["steps"]}, reverse=True)
    bad_at = {lv: not all(s["clean"] for s in res["steps"] if s["atten_db"] == lv) for lv in levels}
    cliff = None
    for lv in reversed(levels):                     # weakest first
        if bad_at[lv]:
            cliff = lv
        else:
            break
    above = [lv for lv in levels if cliff is None or lv > cliff]
    threshold = min(above) if above else None
    first_error = next((lv for lv in levels if bad_at[lv]), None)
    res.update({"threshold_atten_db": threshold, "cliff_atten_db": cliff, "first_error_atten_db": first_error,
                "last_clean_atten_db": last_clean})
    if cliff is not None:
        at = [s for s in res["steps"] if s["atten_db"] == cliff][-1]
        res["cliff_rssi_db"], res["cliff_rx_gain_db"] = at["rssi_db"], at["rx_gain_db"]
    print(f"== threshold {threshold} dB (errors at every level from {cliff} dB down"
          + (f", RX RSSI {res.get('cliff_rssi_db')}, gain {res.get('cliff_rx_gain_db')} dB" if cliff is not None else
             ": never reached")
          + f"); first error at {first_error} dB")
    return res


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--summarize":
        with open(sys.argv[2], encoding="utf-8") as f:
            r = summarize(json.load(f))
        print(json.dumps({k: v for k, v in r.items() if k != "steps"}, indent=1))
        return
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host", help="TX board")
    ap.add_argument("--rx-host", help="RX board (default: the TX board)")
    ap.add_argument("--dummy-loads", action="store_true", help="confirm the TX ports are safe to key")
    ap.add_argument("--rf-port", type=int, choices=[1, 2], default=1)
    ap.add_argument("--freq", type=float, default=435.25,
                    help="channel centre in MHz (default 435.25); must be a frequency you are licensed for")
    ap.add_argument("--rx-offset-hz", type=float, default=0.0,
                    help="tune the receiver this far from the channel centre (to test off-frequency reception)")
    ap.add_argument("--bw", type=float, default=2.0)
    ap.add_argument("--fec", default="2/3", choices=["1/2", "2/3"])
    ap.add_argument("--start", type=float, default=-10.0, help="first (strongest) TX attenuation, dB")
    ap.add_argument("--stop", type=float, default=-80.0, help="weakest TX attenuation to try, dB")
    ap.add_argument("--coarse", type=float, default=5.0, help="coarse step, dB")
    ap.add_argument("--fine", type=float, default=1.0, help="fine step, dB")
    ap.add_argument("--settle", type=float, default=2.0, help="seconds after each step before counting")
    ap.add_argument("--window", type=float, default=5.0, help="seconds counted per step")
    ap.add_argument("--rx-gain", help="RX gain: 'slow_attack' (default), 'fast_attack' or a manual dB value")
    ap.add_argument("--pilot-taps", type=int, choices=[1, 3, 5, 7],
                    help="RX pilot channel-estimate smoothing (1 = off); needs a bitstream with it")
    ap.add_argument("--callsign")
    ap.add_argument("--operator")
    ap.add_argument("--label", default="", help="free text stored with the results (what changed)")
    ap.add_argument("--json", help="write the results to this file")
    ap.add_argument("--csv", help="write one row per step to this file")
    a = ap.parse_args()
    if not a.dummy_loads:
        sys.exit("refusing to key the TX without --dummy-loads")
    if a.coarse <= 0 or a.fine <= 0:
        sys.exit("--coarse and --fine must be positive step sizes (dB)")
    bt.RF_PORT, bt.TX_FREQ, bt.TX_BW, bt.TX_FEC, bt.TX_ATTEN = a.rf_port, a.freq, a.bw, a.fec, a.start

    tx = bt.Board(a.host)
    rx = bt.Board(a.rx_host) if a.rx_host else tx
    res = {"label": a.label, "tx": a.host, "rx": rx.host, "freq_mhz": a.freq, "rx_offset_hz": a.rx_offset_hz,
           "bw_mhz": a.bw, "fec": a.fec, "rf_port": a.rf_port, "steps": []}
    tx0, rx_restore, tx_owned = {}, None, False
    try:
        tx.ensure_http_auth(need_admin=True)
        if rx is not tx:
            rx.ensure_http_auth(need_admin=False)
        tx0 = tx.tx_status()
        if tx0.get("on_air"):
            print("  !!    the transmitter is ON AIR (someone is using it): not keying; try again when it is idle")
            sys.exit(2)
        if a.rf_port == 2 and not (tx0.get("rf_port_select") and rx.rx_status().get("rf_port_select")):
            sys.exit("--rf-port 2 needs the channel-select bitstream on both boards")
        bt.station_identity(tx, a.callsign, a.operator)
        rx0 = rx.rx_status()
        rx_restore = bt.rx_config_from_status(rx0)
        if rx0.get("pilot_smooth_select"):
            rx_restore["pilot_smooth"] = rx0.get("pilot_smooth", 5)
        if a.pilot_taps and a.pilot_taps != 1 and not rx0.get("pilot_smooth_select"):
            sys.exit("--pilot-taps needs an RX bitstream with pilot smoothing (pilot_smooth_select)")
        res["pilot_taps"] = a.pilot_taps or rx0.get("pilot_smooth")
        gmode, gdb = "slow_attack", 50
        if a.rx_gain:
            if a.rx_gain in ("slow_attack", "fast_attack", "hybrid"):
                gmode = a.rx_gain
            else:
                gmode, gdb = "manual", int(float(a.rx_gain))
        cfg = {"rf_port": a.rf_port, "freq_mhz": a.freq + a.rx_offset_hz / 1e6,
               "bw_mhz": a.bw, "fec_rate": a.fec, "gi_sel": 0, "gain_mode": gmode, "gain_db": gdb}
        if a.pilot_taps:
            cfg["pilot_smooth"] = a.pilot_taps
        code, r = rx.http(8088, "/api/config", cfg)
        bt.check(code == 200 and r.get("ok") is not False, f"RX tuned to {a.freq + a.rx_offset_hz / 1e6:.6f} MHz", f"HTTP {code}")
        if code != 200 or r.get("ok") is False:
            sys.exit(f"RX tune failed: HTTP {code} {r.get('error', '')}")
        tx_owned = True
        st = bt.key_up(tx)
        # Nominal TS packet rate of the channel. The RX counters arrive in bursts, so a 5 s
        # window reads +-5 %; anything >10 % below nominal means packets are being lost.
        mux = int(st.get("muxrate_bps") or 0)
        ref_ok = mux / (188 * 8) if mux else None
        res["nominal_pkts_per_s"] = round(ref_ok, 1) if ref_ok else None
        print(f"== link bench: {a.host} TX{a.rf_port} -> {rx.host}, {a.freq} MHz"
              f"{f' (RX {a.rx_offset_hz:+.0f} Hz)' if a.rx_offset_hz else ''}, {a.bw:g} MHz QPSK {a.fec}, "
              f"pilot smoothing {res['pilot_taps']} taps")
        print(f"   {'atten':>6} {'ok/s':>7} {'bad/s':>6} {'rs/s':>7} {'lock':>5} {'rssi':>6} {'gain':>5} "
              f"{'icfo':>5} {'fcfo':>7}  verdict")

        def step(att):
            nonlocal ref_ok
            code, _r = tx.http(8089, "/api/tx/atten", {"atten_db": att})
            if code != 200:
                raise RuntimeError(f"/api/tx/atten HTTP {code}")
            m = rx_window(rx, a.settle, a.window)
            if ref_ok is None and m["lock_pct"] == 100.0 and m["bad"] == 0:
                ref_ok = m["ok_per_s"]          # status without muxrate: use the first clean step
            clean = (m["bad"] == 0 and m["lock_pct"] == 100.0
                     and ref_ok is not None and m["ok_per_s"] >= 0.90 * ref_ok)
            m.update({"atten_db": att, "clean": clean})
            res["steps"].append(m)
            print(f"   {att:6.1f} {m['ok_per_s']:7.1f} {m['bad_per_s']:6.2f} {m['rs_per_s']:7.1f} "
                  f"{m['lock_pct']:4.0f}% {m['rssi_db']!s:>6} {m['rx_gain_db']!s:>5} {m['icfo_bins']!s:>5} "
                  f"{m['fcfo_hz']!s:>7}  {'clean' if clean else 'ERRORS'}")
            return clean

        # coarse down
        att, last_clean = a.start, None
        while att >= a.stop - 1e-9:
            if step(att):
                last_clean = att
                att -= a.coarse
            else:
                break
        # fine down from the last clean level
        if last_clean is not None and a.fine < a.coarse:
            att, fails = last_clean - a.fine, 0
            while att > last_clean - a.coarse + 1e-9 and att >= a.stop - 1e-9 and fails < 2:
                if step(att):
                    last_clean, fails = att, 0
                else:
                    fails += 1
                att -= a.fine
        summarize(res, last_clean)
    finally:
        if tx_owned:
            bt.check(bt.make_safe(tx), "final state: TX muted")
            try:
                # Put the saved TX settings back without keying: arm with no input, then stop.
                tx.http(8089, "/api/tx/start", bt.tx_restore_body(tx0))
                bt.make_safe(tx)
            except Exception as e:  # noqa: BLE001
                print(f"  !!    could not restore the saved TX settings: {e}")
        if rx_restore is not None:
            code, _ = rx.http(8088, "/api/config", rx_restore)
            bt.check(code == 200, f"RX on {rx.host} restored")
        tx.close()
        if rx is not tx:
            rx.close()
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(res, f, indent=2)
    if a.csv:
        keys = ["atten_db", "ok_per_s", "bad_per_s", "rs_per_s", "lock_pct", "rssi_db", "rx_gain_db",
                "icfo_bins", "fcfo_hz", "clean"]
        with open(a.csv, "w", encoding="utf-8") as f:
            f.write(",".join(keys) + "\n")
            for s in res["steps"]:
                f.write(",".join(str(s.get(k)) for k in keys) + "\n")
    sys.exit(1 if bt.results.count(False) else 0)


if __name__ == "__main__":
    main()
