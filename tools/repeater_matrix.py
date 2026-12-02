#!/usr/bin/env python3
"""Bench simulation of the WW7ATS repeater across uplink and downlink modes, with two boards.

  station TX2  2 MHz QPSK <uplink FEC> @ --in-freq (test card)        ->  repeater RX2 (2 MHz, HW FEC)
  repeater /stream.ts  --(this PC relays)-->  repeater UDP :5000      ->  repeater TX2 6 MHz <downlink mode> @ --out-freq
  repeater TX2                                                        ->  station RX2 (6 MHz): HW FEC for QPSK 1/2, 2/3,
                                                                          and a raw IQ capture decoded with GNU Radio
                                                                          (tools/dvbt_gr_decode.py) for every mode

The station is the board that plays a user (the real one transmits on 435.25 MHz and watches 1255 MHz); the
repeater board receives and transmits at the same time, like tools/repeater_sim.py. One cell per uplink x
downlink pair; each fails on a lost uplink, bad packets over --max-bad-pct, the repeater not on air on TX2,
TX underruns or DAC clips, or a downlink that does not decode. Both boards are put back afterwards.
Only for the bench: TX2 ports into small in-room antennas or dummy loads, frequencies you are licensed for.

  python tools/repeater_matrix.py <station> <repeater> --gr-python <python with gnuradio> [--cells PATTERN]
"""
import argparse
import fnmatch
import json
import os
import socket
import subprocess
import sys
import threading
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import board_test as bt  # noqa: E402
import iq_analyze  # noqa: E402

UPLINKS = [("QPSK", "2/3"), ("QPSK", "1/2")]             # what the repeater's RX core decodes
DOWNLINKS = [("QPSK", "1/2"), ("QPSK", "2/3"), ("16QAM", "1/2"), ("16QAM", "2/3"), ("16QAM", "3/4"),
             ("64QAM", "1/2"), ("64QAM", "2/3")]
HERE = os.path.dirname(os.path.abspath(__file__))


def cell_id(up, down):
    return f"up-{up[0].lower()}-{up[1].replace('/', '')}_down-{down[0].lower()}-{down[1].replace('/', '')}"


class Relay:
    """The repeater's received TS (HTTP /stream.ts) back into its own TX input (UDP :5000)."""

    def __init__(self, board):
        self.b, self.stop, self.pkts = board, threading.Event(), 0
        self.t = threading.Thread(target=self.run, daemon=True)

    def run(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        while not self.stop.is_set():
            try:
                req = urllib.request.Request(f"http://{self.b.host}:8088/stream.ts")
                self.b.auth_headers(req)
                buf = b""
                with urllib.request.urlopen(req, timeout=5) as r:
                    while not self.stop.is_set():
                        buf += r.read(1316 * 4)
                        i = buf.find(b"\x47")
                        if i > 0:
                            buf = buf[i:]
                        while len(buf) >= 1316:
                            s.sendto(buf[:1316], (self.b.host, 5000)); buf = buf[1316:]; self.pkts += 7
            except Exception:  # noqa: BLE001 - no stream yet (no lock): try again
                time.sleep(0.5)

    def __enter__(self):
        self.t.start(); return self

    def __exit__(self, *exc):
        self.stop.set(); self.t.join(timeout=8)


def fpga(st):
    f = st.get("fpga") or {}
    return f.get("underruns") or 0, f.get("clip_count") or 0, f.get("sym_count") or 0


def run_cell(a, st, rp, up, down, out_dir):
    """One uplink x downlink pair. Returns (failures, metrics)."""
    cid, fails, m = cell_id(up, down), [], {}

    def need(ok, what):
        print(("  PASS  " if ok else "  FAIL  ") + what, flush=True)
        if not ok:
            fails.append(what)
        return ok

    hw_down = down[0] == "QPSK" and down[1] in ("1/2", "2/3")       # the station's RX core can decode it
    try:
        code, _ = rp.http(8088, "/api/config", {"rf_port": 2, "freq_mhz": a.in_freq, "bw_mhz": 2, "fec_rate": up[1],
                                                "gi_sel": 0, "gain_mode": "slow_attack", "gain_db": 50})
        need(code == 200, f"repeater RX2 on {a.in_freq} MHz / 2 MHz FEC {up[1]}")
        code, _ = st.http(8089, "/api/tx/start", {"freq_mhz": a.in_freq, "bw_mhz": 2, "fec_rate": up[1], "modulation": up[0],
                                                  "gi_sel": 0, "atten_db": a.atten, "iq_gain_db": a.iq_gain, "rf_port": 2,
                                                  "auto_key": False, "source": "file:/boot/dvbt/test_pattern.ts"})
        need(code == 200, f"station TX2 test card on {a.in_freq} MHz, {up[0]} {up[1]}")
        if fails:
            return fails, m
        t0 = time.time()
        while time.time() - t0 < 20 and not rp.rx_status().get("ts_locked"):
            time.sleep(0.5)
        m["uplink_lock_s"] = round(time.time() - t0, 1)
        if not need(bool(rp.rx_status().get("ts_locked")), f"repeater locked on the uplink ({m['uplink_lock_s']} s)"):
            return fails, m

        code, _ = rp.http(8089, "/api/tx/start", {"freq_mhz": a.out_freq, "bw_mhz": 6, "fec_rate": down[1], "modulation": down[0],
                                                  "gi_sel": 0, "atten_db": a.atten, "iq_gain_db": a.iq_gain, "rf_port": 2,
                                                  "source": "udp", "auto_key": True})
        need(code == 200, f"repeater TX2 armed on {a.out_freq} MHz / 6 MHz {down[0]} {down[1]}")
        code, _ = st.http(8088, "/api/config", {"rf_port": 2, "freq_mhz": a.out_freq, "bw_mhz": 6, "gi_sel": 0,
                                                "fec_rate": down[1] if hw_down else "1/2",
                                                "gain_mode": "slow_attack", "gain_db": 50})
        need(code == 200, f"station RX2 on {a.out_freq} MHz / 6 MHz")
        with Relay(rp) as relay:
            t0 = time.time()
            while time.time() - t0 < 20 and not rp.tx_status().get("on_air"):
                time.sleep(0.5)
            m["keyup_s"] = round(time.time() - t0, 1)
            time.sleep(6)
            s = rp.tx_status()
            if s.get("on_air") and (s.get("rf_port") != 2 or abs(float(s.get("freq_mhz") or 0) - a.out_freq) > 0.01):
                bt.make_safe(rp)
                need(False, f"repeater keyed on TX{s.get('rf_port')} {s.get('freq_mhz')} MHz instead of TX2 {a.out_freq}: unkeyed")
                return fails, m
            u0, c0, y0 = fpga(s)
            r0, d0 = rp.rx_status(), st.rx_status()
            t0 = time.time(); locks = dlocks = n = 0
            while time.time() - t0 < a.seconds:
                time.sleep(1.0); n += 1
                locks += 1 if rp.rx_status().get("ts_locked") else 0
                dlocks += 1 if st.rx_status().get("ts_locked") else 0
            dt = time.time() - t0
            s = rp.tx_status(); u1, c1, y1 = fpga(s)
            r1, d1 = rp.rx_status(), st.rx_status()

            def delta(x0, x1):
                ok = (x1.get("ok_pkts") or 0) - (x0.get("ok_pkts") or 0)
                bad = (x1.get("bad_pkts") or 0) - (x0.get("bad_pkts") or 0)
                return ok, bad, round(100.0 * bad / max(1, ok + bad), 4)

            ok, bad, pct = delta(r0, r1)
            m["uplink"] = {"ok_pkts_s": round(ok / dt), "bad_pkts": bad, "bad_pct": pct, "lock": f"{locks}/{n}"}
            need(ok > 0 and pct <= a.max_bad_pct and locks >= n - 1,
                 f"uplink at the repeater: {m['uplink']['ok_pkts_s']} pkt/s, {bad} bad ({pct} %), lock {locks}/{n}")
            m["repeater_tx"] = {"on_air": bool(s.get("on_air")), "summary": s.get("summary"), "muxrate_bps": s.get("muxrate_bps"),
                                "underruns": u1 - u0, "clips": c1 - c0, "symbols_s": round((y1 - y0) / dt),
                                "payload_pct": (s.get("latency") or {}).get("payload_pct"), "relayed_pkts": relay.pkts}
            on = need(bool(s.get("on_air")), f"repeater on air: {s.get('summary')}")
            need(u1 - u0 == 0, f"repeater TX underruns {u1 - u0}")
            need(c1 - c0 == 0, f"repeater TX DAC clips {c1 - c0}")
            if hw_down:
                ok, bad, pct = delta(d0, d1)
                m["downlink_hw"] = {"ok_pkts_s": round(ok / dt), "bad_pkts": bad, "bad_pct": pct, "lock": f"{dlocks}/{n}"}
                need(ok > 0 and pct <= a.max_bad_pct and dlocks >= n - 1,
                     f"downlink at the station (HW FEC): {m['downlink_hw']['ok_pkts_s']} pkt/s, {bad} bad ({pct} %), lock {dlocks}/{n}")
            if on and a.gr_python:
                cap = os.path.join(out_dir, cid + ".cs16")
                try:
                    c = iq_analyze.capture(st.host, cap, rf_port=2, seconds=a.capture_s, rx_board=st)
                    m["capture"] = {"samples": c["samples"], "rx_gain": c["rx_gain"], "fs": c["fs"]}
                    s2 = rp.tx_status()
                    need(bool(s2.get("on_air")), "repeater still on air during the capture")
                    r = subprocess.run([a.gr_python, os.path.join(HERE, "dvbt_gr_decode.py"), cap, "--mod", down[0], "--fec", down[1],
                                        "--out", os.path.join(out_dir, cid + ".ts")], capture_output=True, text=True, timeout=300,
                                       env=a.gr_env)
                    line = next((ln for ln in reversed(r.stdout.splitlines()) if ln.startswith("{")), None)
                    g = json.loads(line) if line else {"packets": 0, "error": (r.stderr or "")[-300:]}
                    exp = (s2.get("muxrate_bps") or 0) / 1504.0 * c["samples"] / float(c["fs"])
                    g["expected_pkts"] = round(exp)
                    m["downlink_gr"] = g
                    # A software receiver with a one-symbol equaliser: it leaves a few uncorrected packets on a
                    # signal the HW FEC receives clean, so the gate is "nearly all packets, nearly all clean".
                    n_pk, tei = g.get("packets", 0), g.get("tei") or 0
                    g["tei_pct"] = round(100.0 * tei / max(1, n_pk), 3)
                    need(n_pk >= 0.85 * exp and g["tei_pct"] <= 1.0,
                         f"downlink decoded by GNU Radio ({down[0]} {down[1]}): {n_pk} packets of ~{round(exp)}, "
                         f"{tei} uncorrected ({g['tei_pct']} %), clock drift {g.get('clock_drift_ppm')} ppm")
                    if not a.keep_captures:
                        os.remove(cap)
                except Exception as e:  # noqa: BLE001
                    need(False, f"downlink capture / GNU Radio decode: {e}")
    finally:
        bt.make_safe(rp); bt.make_safe(st)
    return fails, m


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("station"); ap.add_argument("repeater")
    ap.add_argument("--in-freq", type=float, default=906.0, help="repeater input channel, MHz (2 MHz wide)")
    ap.add_argument("--out-freq", type=float, default=921.0, help="repeater output channel, MHz (6 MHz wide)")
    ap.add_argument("--atten", type=float, default=-30.0)
    ap.add_argument("--iq-gain", type=float, default=10.0, help="TX FPGA IQ gain for both boards, dB")
    ap.add_argument("--seconds", type=int, default=15, help="measurement window per cell")
    ap.add_argument("--capture-s", type=float, default=1.5, help="raw IQ capture of the downlink, seconds")
    ap.add_argument("--max-bad-pct", type=float, default=0.1)
    ap.add_argument("--cells", default="*", help="comma-separated cell id patterns (fnmatch)")
    ap.add_argument("--plan", action="store_true", help="list the cells, key nothing")
    ap.add_argument("--gr-python", help="python with GNU Radio + gr-dtv (decodes the downlink captures)")
    ap.add_argument("--keep-captures", action="store_true")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(HERE), "bench_out", "repeater_matrix"))
    ap.add_argument("--user", default=os.environ.get("DVBT_USER"), help="dashboard user (password: DVBT_PASSWORD)")
    a = ap.parse_args()
    if a.atten > -30.0:
        sys.exit("--atten above -30 dB is not a bench level")

    pats = [p.strip() for p in a.cells.split(",") if p.strip()]
    cells = [(u, d) for u in UPLINKS for d in DOWNLINKS if any(fnmatch.fnmatch(cell_id(u, d), p) for p in pats)]
    if a.plan:
        for u, d in cells:
            print(f"{cell_id(u, d)}: uplink 2 MHz {u[0]} {u[1]} @ {a.in_freq} -> downlink 6 MHz {d[0]} {d[1]} @ {a.out_freq}")
        return 0
    a.gr_env = None
    if a.gr_python:
        e = os.path.dirname(os.path.abspath(a.gr_python))     # a conda env on Windows needs its DLL directories
        a.gr_env = dict(os.environ, PATH=os.pathsep.join([e, os.path.join(e, "Library", "bin"), os.path.join(e, "Scripts"),
                                                           os.environ.get("PATH", "")]))
    os.makedirs(a.out, exist_ok=True)

    st = bt.Board(a.station); st.ensure_http_auth(username=a.user, need_admin=True)
    rp = bt.Board(a.repeater); rp.ensure_http_auth(username=a.user, need_admin=True)
    for b in (st, rp):
        if b.tx_only:
            sys.exit(f"{b.host} has a TX-only image: both boards need the RX core")
        if b.tx_status().get("on_air"):
            print(f"{b.host} is on air (someone is using it): not testing"); return 2
    keep = {}
    for b in (st, rp):
        t0 = b.tx_status()
        k = {x: t0.get(x) for x in bt.TX_RESTORE_KEYS}; k.update(source=t0.get("source"), auto_key=t0.get("auto_key"))
        rx = bt.rx_config_from_status(b.rx_status())
        if b.rx_status().get("pilot_smooth_select"):
            rx["pilot_smooth"] = b.rx_status().get("pilot_smooth", 5)
        keep[b.host] = (k, rx)
        print(f"saved {b.host} ({b.model}): TX {k}  RX {rx}", flush=True)

    results = []
    try:
        for u, d in cells:
            cid = cell_id(u, d)
            print(f"\n######## {cid}: uplink 2 MHz {u[0]} {u[1]} -> downlink 6 MHz {d[0]} {d[1]} ########", flush=True)
            for b in (st, rp):
                if b.tx_status().get("on_air"):
                    print(f"{b.host} is on air between cells (its operator keyed it): stopping the run"); raise KeyboardInterrupt
            t0 = time.time()
            fails, m = run_cell(a, st, rp, u, d, a.out)
            results.append({"id": cid, "uplink": f"{u[0]} {u[1]}", "downlink": f"{d[0]} {d[1]}", "status": "FAIL" if fails else "PASS",
                            "failures": fails, "metrics": m, "seconds": round(time.time() - t0)})
            print(f"  ==>  {'FAIL: ' + '; '.join(fails) if fails else 'PASS'}", flush=True)
            json.dump(results, open(os.path.join(a.out, "repeater_matrix.json"), "w"), indent=1, default=str)
            time.sleep(3)
    except KeyboardInterrupt:
        print("interrupted")
    finally:
        for b in (st, rp):
            bt.make_safe(b)
            k, rx = keep[b.host]
            src = str(k.get("source") or "")
            if k.get("auto_key") and not src.startswith("file"):      # armed on a stream source: keys only on real input
                b.http(8089, "/api/tx/start", {x: v for x, v in k.items() if v is not None})
            else:
                b.http(8089, "/api/tx/start", bt.tx_restore_body(k)); bt.make_safe(b)
            b.http(8088, "/api/config", rx)
            s = b.tx_status()
            print(f"restored {b.host}: TX", {x: s.get(x) for x in ("on_air", "rf_port", "freq_mhz", "bw_mhz", "atten_db", "iq_gain_db",
                                                                    "source", "auto_key")},
                  "RX", {x: b.rx_status().get(x) for x in ("freq_hz", "rf_port", "fec_rate", "bw_hz")}, flush=True)
            b.close()

    print("\n================ REPEATER MATRIX ================")
    print("| Cell | Uplink (2 MHz) | Downlink (6 MHz) | Result | Uplink bad % | Underruns | Clips | HW RX bad % | GNU Radio packets | Notes |")
    print("|---|---|---|---|---|---|---|---|---|---|")
    for r in results:
        m = r["metrics"]; g = m.get("downlink_gr") or {}
        print(f"| `{r['id']}` | {r['uplink']} | {r['downlink']} | **{r['status']}** | {(m.get('uplink') or {}).get('bad_pct', '')} | "
              f"{(m.get('repeater_tx') or {}).get('underruns', '')} | {(m.get('repeater_tx') or {}).get('clips', '')} | "
              f"{(m.get('downlink_hw') or {}).get('bad_pct', '')} | "
              f"{str(g.get('packets', '')) + ' / ~' + str(g.get('expected_pkts', '')) if g else ''} | {'; '.join(r['failures'])[:160]} |")
    return 0 if results and all(r["status"] == "PASS" for r in results) else 1


if __name__ == "__main__":
    sys.exit(main())
