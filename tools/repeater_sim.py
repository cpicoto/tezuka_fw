#!/usr/bin/env python3
"""Bench repeater simulation on one LibreSDR: receive 2 MHz and transmit 6 MHz at the same time, relaying.

  Pluto+ TX2  2 MHz QPSK 2/3 @ --rx-freq (test card, -30 dB)  ->  LibreSDR RX2 (2 MHz)
  LibreSDR /stream.ts  --(this PC relays)-->  LibreSDR UDP :5000  ->  LibreSDR TX2 6 MHz QPSK 1/2 @ --tx-freq (-30 dB)
  optional: a B210 (python uhd) records the output for MER / an offline decode (--b210-fpga <usrp_b210_fpga.bin>).

Phases: A baseline RX only, B repeater (RX + TX + relay), C repeater + mux mode (a second service from this PC
on UDP :5002). Fails (exit 1) on bad packets over --max-bad-pct, lost lock, TX underflows, the TX not keying, or
a mux source not running. Both boards are put back on their saved TX / RX / mux settings afterwards.
Only for the bench: both TX2 ports into small in-room antennas or dummy loads, frequencies you are licensed for.

  python3 tools/repeater_sim.py <pluto+> <libresdr> [--rx-freq 906] [--tx-freq 921] [--json out.json]
"""
import argparse
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import board_test as bt  # noqa: E402

FS6 = 48e6 / 7.0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("pluto"); ap.add_argument("libre")
    ap.add_argument("--rx-freq", type=float, default=906.0, help="repeater input channel, MHz (2 MHz wide)")
    ap.add_argument("--tx-freq", type=float, default=921.0, help="repeater output channel, MHz (6 MHz wide)")
    ap.add_argument("--atten", type=float, default=-30.0)
    ap.add_argument("--max-bad-pct", type=float, default=0.1)
    ap.add_argument("--seconds", type=int, default=25, help="measurement window per phase")
    ap.add_argument("--no-mux", action="store_true", help="skip phase C")
    ap.add_argument("--b210-fpga", help="record the output with a B210 (python uhd) using this FPGA image")
    ap.add_argument("--capture-dir", default=tempfile.gettempdir())
    ap.add_argument("--user", default=os.environ.get("DVBT_USER"), help="dashboard user (password: DVBT_PASSWORD)")
    ap.add_argument("--json")
    a = ap.parse_args()

    tx = bt.Board(a.pluto); tx.ensure_http_auth(username=a.user, need_admin=True)
    lb = bt.Board(a.libre); lb.ensure_http_auth(username=a.user, need_admin=True)
    for b in (tx, lb):
        if b.tx_status().get("on_air"):
            print(f"{b.host} is on air (someone is using it): not testing"); sys.exit(2)
    p0, l0 = tx.tx_status(), lb.tx_status()
    keep_p = {k: p0.get(k) for k in bt.TX_RESTORE_KEYS}; keep_p.update(source=p0.get("source"), auto_key=p0.get("auto_key"))
    keep_l = {k: l0.get(k) for k in bt.TX_RESTORE_KEYS}; keep_l.update(source=l0.get("source"), auto_key=l0.get("auto_key"))
    mux_l0 = lb.http(8089, "/api/mux/config")[1] or {}
    rx_restore = bt.rx_config_from_status(lb.rx_status())
    if lb.rx_status().get("pilot_smooth_select"):
        rx_restore["pilot_smooth"] = lb.rx_status().get("pilot_smooth", 5)
    print("saved Pluto+ TX:", keep_p, "\nsaved LibreSDR TX:", keep_l, "\nsaved LibreSDR RX:", rx_restore, flush=True)

    res, fails = {}, []

    def need(ok, what):
        print(("PASS  " if ok else "FAIL  ") + what, flush=True)
        if not ok:
            fails.append(what)

    def underflows():
        """FPGA TX underflow counter (a daemon-lifetime total), or None when the telemetry is missing"""
        return ((lb.http(8089, "/api/perf")[1] or {}).get("fpga") or {}).get("underflows")

    def rx_window(secs, tag):
        a0 = lb.rx_status(); t0 = time.time(); cpu = []; locked = n = 0; under = None
        under0 = underflows()                       # baseline: only underflows during this window count
        while time.time() - t0 < secs:
            time.sleep(1.0)
            if tag == "A" and lb.tx_status().get("on_air"):
                raise SystemExit("LibreSDR keyed by its operator during the baseline")
            p = lb.http(8089, "/api/perf")[1] or {}
            c = (p.get("cpu") or {}).get("total_pct")
            if c is not None:
                cpu.append(c)
            locked += 1 if (p.get("rx") or {}).get("ts_locked") else 0; n += 1
            u = (p.get("fpga") or {}).get("underflows")
            under = u if u is not None else under
        b1 = lb.rx_status(); dt = time.time() - t0
        ok = (b1.get("ok_pkts") or 0) - (a0.get("ok_pkts") or 0)
        bad = (b1.get("bad_pkts") or 0) - (a0.get("bad_pkts") or 0)
        st = lb.tx_status()
        out = {"seconds": round(dt, 1), "ok_pkts_s": round(ok / dt), "bad_pkts": bad,
               "bad_pct": round(100 * bad / max(1, ok + bad), 4), "lock": f"{locked}/{n}",
               "libre_cpu_pct": round(sorted(cpu)[len(cpu) // 2], 1) if cpu else None,
               "libre_tx_on_air": st.get("on_air"), "libre_tx_summary": st.get("summary"), "libre_tx_underflows": under}
        print(tag, json.dumps(out), flush=True)
        need(ok > 0 and out["bad_pct"] <= a.max_bad_pct and locked >= n - 1,
             f"{tag}: RX {out['ok_pkts_s']} pkt/s, {bad} bad ({out['bad_pct']} %), lock {out['lock']}")
        if tag != "A":
            need(bool(st.get("on_air")), f"{tag}: LibreSDR transmitting {a.tx_freq} MHz / 6 MHz while receiving")
            if under0 is None or under is None:
                need(False, f"{tag}: TX underflow telemetry unavailable (/api/perf fpga.underflows)")
            else:
                out["libre_tx_underflows"] = under - under0
                need(under - under0 == 0, f"{tag}: TX underflows during the window {under - under0}")
        return out

    def b210_capture(tag, seconds=3.0, gain=45.0):
        import numpy as np
        import uhd
        u = uhd.usrp.MultiUSRP(f"type=b200,fpga={a.b210_fpga},master_clock_rate={FS6 * 4}")
        u.set_rx_rate(FS6, 0); u.set_rx_freq(uhd.types.TuneRequest(a.tx_freq * 1e6), 0)
        u.set_rx_antenna("RX2", 0); u.set_rx_bandwidth(7.5e6, 0); u.set_rx_gain(gain, 0)
        time.sleep(0.5)
        n = int(FS6 * seconds)
        st = u.get_rx_stream(uhd.usrp.StreamArgs("fc32", "sc16"))
        buf = np.zeros((1, 8192), dtype=np.complex64); x = np.zeros(n, dtype=np.complex64)
        md = uhd.types.RXMetadata(); cmd = uhd.types.StreamCMD(uhd.types.StreamMode.start_cont); cmd.stream_now = True
        got = 0
        deadline = time.time() + seconds + 10.0     # a stalled B210 must not keep both transmitters keyed
        st.issue_stream_cmd(cmd)
        try:
            while got < n:
                if time.time() > deadline:
                    raise RuntimeError(f"B210 capture stalled: {got}/{n} samples after {seconds + 10.0:.0f} s")
                k = st.recv(buf, md, 1.0)
                if md.error_code not in (uhd.types.RXMetadataErrorCode.none, uhd.types.RXMetadataErrorCode.timeout):
                    # an overflow / sample loss leaves a gap: stitching across it would fake a continuous capture
                    raise RuntimeError(f"B210 receive error {md.error_code} after {got}/{n} samples; capture discarded")
                k = min(k, n - got); x[got:got + k] = buf[0, :k]; got += k
        finally:
            st.issue_stream_cmd(uhd.types.StreamCMD(uhd.types.StreamMode.stop_cont))
            del st, u
        pk = float(np.max(np.abs(np.concatenate([x.real, x.imag])))) or 1.0
        iq = np.empty(2 * n, dtype=np.int16); iq[0::2] = np.round(x.real / pk * 12000.0); iq[1::2] = np.round(x.imag / pk * 12000.0)
        path = os.path.join(a.capture_dir, f"repeater_{tag}.cs16"); iq.tofile(path)
        print(f"B210 {tag}: {n} samples -> {path}", flush=True)
        return path

    stop_relay = threading.Event()

    def relay():
        """LibreSDR /stream.ts -> LibreSDR UDP :5000. Reads time out after 1 s so a cancellation is seen promptly,
        and nothing is sent once stop_relay is set (a late packet would auto-key the restored transmitter)."""
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); buf = b""
        req = urllib.request.Request(f"http://{a.libre}:8088/stream.ts")
        lb.auth_headers(req)                        # /stream.ts is protected when access control is on
        try:
            with urllib.request.urlopen(req, timeout=1.0) as r:
                while not stop_relay.is_set():
                    try:
                        chunk = r.read(1316 * 8)
                    except (socket.timeout, TimeoutError):
                        continue
                    if not chunk:
                        break
                    buf += chunk
                    i = buf.find(b"\x47")
                    if i > 0:
                        buf = buf[i:]
                    while len(buf) >= 1316 and not stop_relay.is_set():
                        s.sendto(buf[:1316], (a.libre, 5000)); buf = buf[1316:]
        finally:
            s.close()

    relay_thread = None
    procs = []
    try:
        code, r = lb.http(8088, "/api/config", {"rf_port": 2, "freq_mhz": a.rx_freq, "bw_mhz": 2, "fec_rate": "2/3",
                                                "gi_sel": 0, "gain_mode": "slow_attack", "gain_db": 50})
        need(code == 200, f"LibreSDR RX2 tuned to {a.rx_freq} MHz / 2 MHz")
        code, r = tx.http(8089, "/api/tx/start", {"freq_mhz": a.rx_freq, "bw_mhz": 2, "fec_rate": "2/3", "modulation": "QPSK",
                                                  "gi_sel": 0, "atten_db": a.atten, "rf_port": 2, "auto_key": False,
                                                  "source": "file:/boot/dvbt/test_pattern.ts"})
        need(code == 200, f"Pluto+ TX2 test card on {a.rx_freq} MHz")
        if fails:
            return 1
        time.sleep(8)
        res["A_rx_only"] = rx_window(a.seconds, "A")
        if mux_l0.get("enabled"):
            # phase B is the plain relay path: a mux left on by the operator would make B and C the same TX path
            code, r = lb.http(8089, "/api/mux/config", {"enabled": False})
            need(code == 200 and not (r or {}).get("enabled"), "B: saved mux mode switched off for the plain relay phase")
            if fails:
                return 1
        code, r = lb.http(8089, "/api/tx/start", {"freq_mhz": a.tx_freq, "bw_mhz": 6, "fec_rate": "1/2", "modulation": "QPSK",
                                                  "gi_sel": 0, "atten_db": a.atten, "rf_port": 2, "source": "udp",
                                                  "auto_key": True})
        need(code == 200, f"LibreSDR TX2 armed on {a.tx_freq} MHz / 6 MHz QPSK 1/2")
        relay_thread = threading.Thread(target=relay, daemon=True)
        relay_thread.start()
        for _ in range(30):
            time.sleep(0.5)
            if lb.tx_status().get("on_air"):
                break
        time.sleep(6)
        res["B_repeater"] = rx_window(a.seconds, "B")
        if a.b210_fpga:
            res["B_capture"] = b210_capture("B")
        if not a.no_mux:
            spec = os.path.join(a.capture_dir, "repeater_sim_service2.ts")
            if not os.path.exists(spec):
                subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-f", "lavfi", "-i", "testsrc=size=640x360:rate=5",
                                "-f", "lavfi", "-i", "sine=f=440:r=48000", "-t", "60", "-c:v", "libx264", "-preset", "veryfast",
                                "-b:v", "300k", "-maxrate", "300k", "-bufsize", "300k", "-g", "10", "-pix_fmt", "yuv420p",
                                "-c:a", "aac", "-b:a", "64k", "-ac", "1", "-f", "mpegts", spec], check=True)
            code, r = lb.http(8089, "/api/mux/config", {"enabled": True, "s1_enabled": True, "s1_port": 5002, "s1_cap_kbps": 800,
                                                         "s0_label": "Repeater in", "s1_label": "IAX", "default_service": 0})
            need(code == 200 and (r or {}).get("enabled"), "mux mode enabled with service 2 on UDP :5002")
            procs.append(subprocess.Popen(["ffmpeg", "-hide_banner", "-loglevel", "error", "-re", "-stream_loop", "-1", "-i", spec,
                                           "-map", "0", "-c", "copy", "-f", "mpegts", f"udp://{a.libre}:5002?pkt_size=1316"],
                                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            for _ in range(30):
                time.sleep(0.5)
                s = lb.tx_status()
                if s.get("on_air") and s.get("mux_enabled"):
                    break
            time.sleep(8)
            res["C_repeater_mux"] = rx_window(a.seconds, "C")
            ms = lb.http(8089, "/api/mux/status")[1] or {}
            res["C_mux_status"] = ms
            srcs = [s for s in ((ms.get("mux") or ms).get("sources") or []) if s.get("enabled")]
            need(len(srcs) >= 2 and all(s.get("running") for s in srcs), f"C: {len(srcs)} mux sources, all running")
            if a.b210_fpga:
                res["C_capture"] = b210_capture("C")
    finally:
        # Stop every sender and wait for it before anything is restored: an armed auto-key transmitter would key on
        # a late relay or feeder packet, on the operator's saved channel, port and level.
        stop_relay.set()
        for p in procs:
            p.terminate()
        if relay_thread is not None:
            relay_thread.join(timeout=5.0)
            if relay_thread.is_alive():
                print("!! relay thread did not stop within 5 s", flush=True)
        for p in procs:
            try:
                p.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                p.kill(); p.wait(timeout=5.0)
        bt.make_safe(tx); bt.make_safe(lb)
        if mux_l0:
            lb.http(8089, "/api/mux/config", {k: mux_l0.get(k) for k in ("enabled", "default_service", "s0_label", "s1_label",
                                                                       "s1_enabled", "s1_port", "s1_cap_kbps") if k in mux_l0})
        # Restore without a keying transition. Both boards were off air at the start (checked above).
        #  - saved auto-key on a stream source (udp / tcp): put it back exactly; armed, it keys only on real input,
        #    which is how it was;
        #  - a file source or auto-key off would key at once: restore channel, port and level armed on TCP with
        #    auto-key (no input, no keying), then stop. Source / auto-key stay as noted, not restored.
        for nm, b, keep in (("Pluto+", tx, keep_p), ("LibreSDR", lb, keep_l)):
            src = str(keep.get("source") or "")
            if keep.get("auto_key") and not src.startswith("file"):
                b.http(8089, "/api/tx/start", {k: v for k, v in keep.items() if v is not None})
            else:
                b.http(8089, "/api/tx/start", bt.tx_restore_body(keep))
                bt.make_safe(b)
                print(f"{nm}: saved source {src or '?'} / auto_key {keep.get('auto_key')} would key at once: "
                      "channel, port and level restored, TX left stopped", flush=True)
            if b.tx_status().get("on_air"):
                print(f"!! {nm} is on air after the restore (live input arrived): left as is", flush=True)
        lb.http(8088, "/api/config", rx_restore)
        for nm, b in (("Pluto+", tx), ("LibreSDR", lb)):
            s = b.tx_status()
            print(f"restored {nm} TX:", {k: s.get(k) for k in ("on_air", "rf_port", "freq_mhz", "bw_mhz", "fec_rate", "atten_db",
                                                                "source", "auto_key", "mux_enabled")})
        print("restored LibreSDR RX:", {k: lb.rx_status().get(k) for k in ("freq_hz", "rf_port", "fec_rate", "bw_hz")})
        if a.json:
            json.dump({"results": res, "failures": fails}, open(a.json, "w"), indent=1, default=str)
        tx.close(); lb.close()
    print(f"== repeater sim: {'ALL PASSED' if not fails else str(len(fails)) + ' FAILED'}")
    return 1 if fails else 0


if __name__ == "__main__":
    bt.graceful_signals()           # SIGTERM / Ctrl-Break from bench.py still run the restore in `finally`
    sys.exit(main())
