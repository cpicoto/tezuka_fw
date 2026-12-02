#!/usr/bin/env python3
"""Paired A/B of RX settings at fixed TX levels, measured by the receiver itself.

Keys the TX board once (SD test card), then at each TX attenuation alternates RX settings every
few seconds and counts decoded / bad packets and RS corrections in each window. Slow drifts
(people moving, temperature, AGC) hit every setting equally, so the comparison is much tighter
than separate threshold sweeps. With several --atten levels it is a paired threshold sweep: the
summary gives, per setting, the weakest level that stayed clean (<= --clean-pct bad, lock held).

One setting at a time:
  --param pilot_smooth (default): FPGA pilot smoothing taps, e.g. --values 1,5
  --param soft_target           : daemon adaptive soft-bit gain target, e.g. --values 0,140
  --param vit_bits              : daemon Viterbi soft-decision bits, --values 3,4
  --param rx_offset_hz          : RX tuned this far from the channel centre, e.g. --values 0,-6550
Whole configurations:
  --configs "old:pilot_smooth=1,soft_target=0,vit_bits=3;new:pilot_smooth=5,soft_target=140,vit_bits=4"

  python tools/pilot_ab.py <tx-host> --rx-host <rx-host> --dummy-loads --rf-port 2 \\
      --freq 906 --atten -41 --values 1,5 --cycles 8 --callsign <CALL>
"""
import argparse
import json
import sys
import time

import board_test as bt

KNOWN = ("pilot_smooth", "soft_target", "vit_bits", "rx_offset_hz")


def parse_configs(text):
    out = []
    for part in text.split(";"):
        part = part.strip()
        if not part:
            continue
        name, _, kvs = part.partition(":")
        cfg = {}
        for kv in kvs.split(","):
            k, _, v = kv.partition("=")
            k = k.strip()
            if k not in KNOWN:
                sys.exit(f"unknown setting '{k}' in --configs (known: {', '.join(KNOWN)})")
            cfg[k] = int(float(v))
        out.append((name.strip(), cfg))
    if len(out) < 2:
        sys.exit("--configs needs at least two configurations")
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host", help="TX board")
    ap.add_argument("--rx-host", required=True)
    ap.add_argument("--dummy-loads", action="store_true")
    ap.add_argument("--rf-port", type=int, choices=[1, 2], default=1)
    ap.add_argument("--freq", type=float, default=435.25, help="MHz; must be a frequency you are licensed for")
    ap.add_argument("--atten", type=float, nargs="+", default=[-40.0], help="TX attenuation(s), dB")
    ap.add_argument("--param", default="pilot_smooth", choices=list(KNOWN))
    ap.add_argument("--values", "--taps", dest="values", default="1,5",
                    help="settings to alternate, e.g. 1,5 (pilot_smooth) or 0,140 (soft_target)")
    ap.add_argument("--configs", help='whole RX configurations, e.g. "old:pilot_smooth=1,vit_bits=3;new:..."')
    ap.add_argument("--cycles", type=int, default=8)
    ap.add_argument("--settle", type=float, default=2.5)
    ap.add_argument("--window", type=float, default=8.0)
    ap.add_argument("--clean-pct", type=float, default=1.0, help="summary: max bad %% still counted as clean")
    ap.add_argument("--callsign")
    ap.add_argument("--operator")
    ap.add_argument("--json")
    a = ap.parse_args()
    if not a.dummy_loads:
        sys.exit("refusing to key the TX without --dummy-loads")
    if a.configs:
        configs = parse_configs(a.configs)
    else:
        configs = [(f"{a.param}={int(v)}", {a.param: int(v)}) for v in a.values.split(",")]
    names = [n for n, _ in configs]
    used = {k for _, c in configs for k in c}
    bt.RF_PORT, bt.TX_FREQ, bt.TX_BW, bt.TX_FEC, bt.TX_ATTEN = a.rf_port, a.freq, 2.0, "2/3", a.atten[0]
    tx, rx = bt.Board(a.host), bt.Board(a.rx_host)
    tx0, rx_restore, tx_owned = {}, None, False
    res = {"freq_mhz": a.freq, "configs": {n: c for n, c in configs}, "runs": [], "totals": {}}
    try:
        tx.ensure_http_auth(need_admin=True)
        rx.ensure_http_auth(need_admin=False)
        tx0 = tx.tx_status()
        if tx0.get("on_air"):
            print("  !!    the transmitter is ON AIR (someone is using it): not keying; try again when it is idle")
            sys.exit(2)
        rx0 = rx.rx_status()
        if "pilot_smooth" in used and not rx0.get("pilot_smooth_select"):
            sys.exit("the RX bitstream has no pilot smoothing")
        for k in ("soft_target", "vit_bits"):
            if k in used and k not in rx0:
                sys.exit(f"the RX daemon has no {k} setting")
        rx_restore = bt.rx_config_from_status(rx0)
        if rx0.get("pilot_smooth_select"):
            rx_restore["pilot_smooth"] = rx0.get("pilot_smooth", 5)
        for k in ("soft_target", "vit_bits"):
            if k in rx0:
                rx_restore[k] = rx0[k]
        bt.station_identity(tx, a.callsign, a.operator)
        base = {"rf_port": a.rf_port, "freq_mhz": a.freq, "bw_mhz": 2, "fec_rate": "2/3", "gi_sel": 0,
                "gain_mode": "slow_attack", "gain_db": 50}
        # Seed every setting tested by any config from the saved RX state so omitting a key never inherits another config
        for k in used:
            if k != "rx_offset_hz" and k in rx_restore:
                base[k] = rx_restore[k]

        def rx_cfg(cfg):
            d = dict(base)
            for k, v in cfg.items():
                if k == "rx_offset_hz":
                    d["freq_mhz"] = a.freq + v / 1e6
                else:
                    d[k] = v
            return d

        def apply_rx_cfg(cfg):
            code, r = rx.http(8088, "/api/config", rx_cfg(cfg))
            if code != 200 or r.get("ok") is False:
                raise RuntimeError(f"RX /api/config failed: HTTP {code} {r.get('error', '')}")

        apply_rx_cfg(configs[0][1])
        tx_owned = True
        bt.key_up(tx)
        for att in a.atten:
            code, r = tx.http(8089, "/api/tx/atten", {"atten_db": att})
            if code != 200 or r.get("ok") is False:
                raise RuntimeError(f"TX /api/tx/atten {att} failed: HTTP {code} {r.get('error', '')}")
            tot = {n: {"ok": 0, "bad": 0, "rs": 0, "secs": 0.0, "unlocked": 0, "polls": 0} for n in names}
            print(f"== {a.freq} MHz, TX{a.rf_port} at {att} dB: alternating {', '.join(names)}")
            for c in range(a.cycles):
                for name, cfg in (configs if c % 2 == 0 else list(reversed(configs))):
                    apply_rx_cfg(cfg)
                    time.sleep(a.settle)
                    s0 = rx.rx_status()
                    t0 = time.time()
                    unl = polls = stall_polls = 0
                    prev_tot = (s0.get("ok_pkts") or 0) + (s0.get("bad_pkts") or 0)
                    s1 = s0
                    while time.time() - t0 < a.window:
                        time.sleep(0.5)
                        s1 = rx.rx_status()
                        polls += 1
                        cur_tot = (s1.get("ok_pkts") or 0) + (s1.get("bad_pkts") or 0)
                        if cur_tot > prev_tot:
                            prev_tot = cur_tot
                            stall_polls = 0
                        else:
                            stall_polls += 1
                        fp = s1.get("fpga") or {}
                        fpga_ok = (not fp.get("present")) or (bool(fp.get("gi_locked")) and bool(fp.get("eq_locked")))
                        live_lock = bool(s1.get("ts_locked")) and fpga_ok and stall_polls < 3
                        unl += 0 if live_lock else 1
                    dt = time.time() - t0
                    d = {k: (s1.get(k) or 0) - (s0.get(k) or 0) for k in ("ok_pkts", "bad_pkts", "rs_fixes")}
                    T = tot[name]
                    T["ok"] += d["ok_pkts"]; T["bad"] += d["bad_pkts"]; T["rs"] += d["rs_fixes"]
                    T["secs"] += dt; T["unlocked"] += unl; T["polls"] += polls
                    res["runs"].append({"atten_db": att, "cycle": c, "config": name, **d, "secs": round(dt, 1),
                                        "unlocked_polls": unl, "rssi_db": s1.get("rssi_db"),
                                        "soft_gain": s1.get("soft_gain"), "snr_est_db": s1.get("snr_est_db")})
                    print(f"   cycle {c} {name}: ok {d['ok_pkts']:5d} bad {d['bad_pkts']:5d} rs {d['rs_fixes']:6d}"
                          f"  unlocked {unl:2d}  rssi {s1.get('rssi_db')}  snr {s1.get('snr_est_db')}")
            print(f"   totals at {att} dB:")
            for n in names:
                T = tot[n]
                tn = T["ok"] + T["bad"]
                T["bad_pct"] = round(100.0 * T["bad"] / tn, 3) if tn else 100.0
                print(f"     {n}: {T['ok']} ok, {T['bad']} bad ({T['bad_pct']:.2f} %), "
                      f"{T['rs'] / max(1e-9, T['secs']):.0f} RS fixes/s, {T['unlocked']}/{T['polls']} unlocked polls")
            res["totals"][str(att)] = tot

        if len(a.atten) > 1:
            levels = sorted(a.atten, reverse=True)
            print(f"== summary: bad packets (%) per TX level; * = lock lost at some point")
            print("   " + f"{'atten':>7} " + " ".join(f"{n:>12}" for n in names))
            for att in levels:
                tot = res["totals"][str(att)]
                cells = []
                for n in names:
                    T = tot[n]
                    cells.append(f"{T['bad_pct']:11.2f}{'*' if T['unlocked'] else ' '}")
                print("   " + f"{att:7.1f} " + " ".join(cells))
            edge = {}
            for n in names:
                ok_levels = [att for att in levels
                             if res["totals"][str(att)][n]["bad_pct"] <= a.clean_pct
                             and res["totals"][str(att)][n]["unlocked"] == 0]
                edge[n] = min(ok_levels) if ok_levels else None
            res["clean_down_to"] = edge
            print(f"   weakest clean level (<= {a.clean_pct} % bad, lock held): "
                  + ", ".join(f"{n} {edge[n]} dB" for n in names))
    finally:
        if tx_owned:
            bt.make_safe(tx)
            try:
                tx.http(8089, "/api/tx/start", bt.tx_restore_body(tx0))
                bt.make_safe(tx)
            except Exception as e:  # noqa: BLE001
                print(f"  !!    could not restore the saved TX settings: {e}")
        if rx_restore is not None:
            code, _ = rx.http(8088, "/api/config", rx_restore)
            bt.check(code == 200, f"RX on {rx.host} restored")
        tx.close()
        rx.close()
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(res, f, indent=2)


if __name__ == "__main__":
    main()
