#!/usr/bin/env python3
"""End-to-end transport-stream latency of a DVB-T link, measured with one clock.

The PC sends timestamped TS packets into the TX board's live input (TCP :9002 or
UDP :5000), the TX board keys up on them (auto-key), and the PC reads the RX
board's decoded /stream.ts and matches the packets. Sender and receiver share
the PC's clock, so the boards' clocks do not matter.

Reports:
  key-up   first byte sent -> TX on air, and -> first probe packet decoded
  latency  per-packet send -> decode delay (min / median / p95 / max)
  loss     probe packets that never arrived (after the link was up)
  unkey    last byte sent -> TX off air

--transport rtmp pushes an ffmpeg test pattern (x264 zerolatency + AAC) to the
TX board's RTMP :1935 listener instead, the OBS path. Probe packets can't
cross the remuxer, so latency there is the video PTS lag: arrival time minus
(ffmpeg start + PTS). It includes ffmpeg's own start-up (a constant of tens of
ms), so compare runs with each other rather than reading it as absolute. The
TX board's ingest_backlog_ms (new daemons) is sampled alongside.

TX radiates on the port you choose, so the same rules as board_test.py apply:
dummy loads on the TX ports, or a deliberately tiny antenna link.

  python tools/latency_probe.py <tx-host> --rx-host <rx-host> --dummy-loads \
      --rf-port 2 --atten -10 --callsign <CALL>
"""
import argparse
import json
import os
import shutil
import socket
import statistics
import struct
import subprocess
import sys
import threading
import time
import urllib.request

import board_test as bt

PROBE_PID = 0x0ABC
MAGIC = b"LPRB"
NULL_PKT = bytes([0x47, 0x1F, 0xFF, 0x10]) + bytes([0xFF]) * 184


def probe_packet(seq, cc):
    """One 188-byte TS packet: private PID, payload = magic, seq, send time."""
    hdr = bytes([0x47, 0x40 | (PROBE_PID >> 8), PROBE_PID & 0xFF, 0x10 | (cc & 0x0F)])
    body = MAGIC + struct.pack(">Id", seq, time.perf_counter())
    return hdr + body + bytes([0xFF]) * (184 - len(body))


def pes_video_pts(pkt):
    """PTS (seconds) of a video PES that starts in this TS packet, else None."""
    off = 4
    if pkt[3] & 0x20:
        off += 1 + pkt[4]
    if off + 14 > 188 or pkt[3] & 0x10 == 0:
        return None
    p = pkt[off:]
    if p[0:3] != b"\x00\x00\x01" or p[3] & 0xF0 != 0xE0 or p[7] & 0x80 == 0:
        return None
    b = p[9:14]
    v = ((b[0] >> 1) & 7) << 30 | b[1] << 22 | (b[2] >> 1) << 15 | b[3] << 7 | b[4] >> 1
    return v / 90000.0


def find_ffmpeg():
    for c in (shutil.which("ffmpeg"), r"C:\ffmpeg\bin\ffmpeg.exe", "/c/ffmpeg/bin/ffmpeg"):
        if c and os.path.exists(c):
            return c
    sys.exit("--transport rtmp needs ffmpeg on the PC")


def send_rtmp(tx_host, key, mux_bps, fill, seconds, state, burst_s=0.0, stop_ev=None):
    """Push a live x264/AAC test pattern to rtmp://<tx>:1935/live/<key> for `seconds`."""
    vb = int(max(200_000, mux_bps * fill - 120_000))
    # burst_s > 0 sends that much media at once on connect, as OBS does with its buffered start-up
    pace = ["-readrate", "1", "-readrate_initial_burst", str(burst_s)] if burst_s > 0 else ["-re"]
    cmd = [find_ffmpeg(), "-hide_banner", "-loglevel", "error", *pace,
           "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30",
           "-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=48000",
           "-t", str(seconds),
           "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-g", "30",
           "-b:v", str(vb), "-maxrate", str(vb), "-bufsize", str(vb // 2), "-pix_fmt", "yuv420p",
           "-c:a", "aac", "-b:a", "64k",
           "-f", "flv", f"rtmp://{tx_host}:1935/live/{key}"]
    state["video_bps"] = vb
    state["t_first"] = time.perf_counter()
    proc = None
    try:
        proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        state["proc"] = proc
        deadline = time.perf_counter() + seconds + 30
        while proc.poll() is None:
            if (stop_ev is not None and stop_ev.is_set()) or time.perf_counter() > deadline:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=3)
                break
            time.sleep(0.05)
        err = proc.stderr.read() if proc.stderr else ""
        state["ffmpeg_rc"] = proc.returncode
        if proc.returncode:
            state["ffmpeg_err"] = err.strip()[-300:]
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait(timeout=3)
        state["t_last"] = time.perf_counter()
        state["sent"] = 0


class Receiver(threading.Thread):
    """Reads the RX board's /stream.ts and records (seq, send time, arrival time)."""

    def __init__(self, board):
        super().__init__(daemon=True)
        self.board = board
        self.hits = []          # (seq, t_send, t_recv)
        self.pts = []           # (video PTS in s, t_recv)
        self.ts_pkts = 0
        self.stop = threading.Event()
        self.error = None

    def run(self):
        buf = b""
        while not self.stop.is_set():
            try:
                req = urllib.request.Request(f"http://{self.board.host}:8088/stream.ts")
                self.board.auth_headers(req)
                with urllib.request.urlopen(req, timeout=5) as resp:
                    while not self.stop.is_set():
                        chunk = resp.read1(4096)
                        now = time.perf_counter()
                        if not chunk:
                            break
                        buf += chunk
                        while len(buf) >= 188:
                            if buf[0] != 0x47:
                                nxt = buf.find(b"\x47", 1)
                                buf = buf[nxt:] if nxt > 0 else b""
                                continue
                            pkt, buf = buf[:188], buf[188:]
                            self.ts_pkts += 1
                            pid = ((pkt[1] & 0x1F) << 8) | pkt[2]
                            if pid == PROBE_PID and pkt[4:8] == MAGIC:
                                seq, t_send = struct.unpack(">Id", pkt[8:20])
                                self.hits.append((seq, t_send, now))
                            elif pkt[1] & 0x40:
                                pts = pes_video_pts(pkt)
                                if pts is not None:
                                    self.pts.append((pts, now))
            except Exception as e:  # noqa: BLE001 - the stream drops when the RX loses lock
                self.error = str(e)
                time.sleep(0.2)


def send_stream(tx_host, transport, mux_bps, fill, probe_hz, seconds, state, stop_ev=None):
    """Pace probe packets (plus null filler up to `fill` x mux rate) for `seconds`."""
    pkts_per_s = max(probe_hz, mux_bps * fill / (188 * 8))
    burst = 7 if transport == "udp" else max(1, int(pkts_per_s / 200))   # ~5 ms bursts on TCP
    probe_every = max(1, int(round(pkts_per_s / probe_hz)))
    if transport == "tcp":
        s = socket.create_connection((tx_host, 9002), timeout=5)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8192)
    else:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect((tx_host, 5000))
    seq = n = 0
    t0 = time.perf_counter()
    state["t_first"] = t0
    try:
        while time.perf_counter() - t0 < seconds and not (stop_ev is not None and stop_ev.is_set()):
            out = b""
            for _ in range(burst):
                if n % probe_every == 0:
                    out += probe_packet(seq, seq)
                    seq += 1
                else:
                    out += NULL_PKT
                n += 1
            s.sendall(out) if transport == "tcp" else s.send(out)
            due = t0 + n / pkts_per_s
            delay = due - time.perf_counter()
            if delay > 0:
                if stop_ev is not None:
                    if stop_ev.wait(delay):
                        break
                else:
                    time.sleep(delay)
    finally:
        state["t_last"] = time.perf_counter()
        state["sent"] = seq
        state["pkts_per_s"] = pkts_per_s
        s.close()


def poll_until(fn, timeout, period=0.05):
    t0 = time.perf_counter()
    while time.perf_counter() - t0 < timeout:
        if fn():
            return time.perf_counter()
        time.sleep(period)
    return None


def pct(vals, p):
    vals = sorted(vals)
    return vals[min(len(vals) - 1, int(round(p / 100 * (len(vals) - 1))))]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host", help="TX board")
    ap.add_argument("--rx-host", help="RX board (default: the TX board)")
    ap.add_argument("--dummy-loads", action="store_true", help="confirm the TX ports are safe to key")
    ap.add_argument("--rf-port", type=int, choices=[1, 2], default=1)
    ap.add_argument("--atten", type=float, default=-30.0, help="TX attenuation in dB (default -30)")
    ap.add_argument("--transport", choices=["tcp", "udp", "rtmp"], default="tcp")
    ap.add_argument("--rtmp-key", default="obs", help="RTMP stream key (default obs)")
    ap.add_argument("--freq", type=float, default=435.25,
                    help="channel centre in MHz (default 435.25); must be a frequency you are licensed for")
    ap.add_argument("--burst-s", type=float, default=0.0,
                    help="rtmp: send this many seconds of media at once on connect (OBS-like start-up)")
    ap.add_argument("--fill", type=float, default=0.9,
                    help="send rate as a fraction of the channel mux rate (default 0.9; "
                         "0 = probe packets only, which shows the empty-queue floor)")
    ap.add_argument("--probe-hz", type=float, default=100.0)
    ap.add_argument("--seconds", type=float, default=15.0)
    ap.add_argument("--callsign")
    ap.add_argument("--operator")
    ap.add_argument("--json", help="write the results to this file")
    ap.add_argument("--csv", help="write every probe packet (seq, send s, latency ms) to this file")
    a = ap.parse_args()
    if not a.dummy_loads:
        sys.exit("refusing to key the TX without --dummy-loads")
    bt.RF_PORT = a.rf_port
    bt.TX_FREQ = a.freq

    tx = bt.Board(a.host)
    rx = bt.Board(a.rx_host) if a.rx_host else tx
    res = {"transport": a.transport, "fill": a.fill, "atten_db": a.atten, "rf_port": a.rf_port}
    rx_restore = None
    tx0 = {}
    tx_owned = False
    recv = None
    sender = None
    stop_send = threading.Event()
    state = {}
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
        rx_restore = bt.rx_config_from_status(rx.rx_status())

        code, r = rx.http(8088, "/api/config", {"rf_port": a.rf_port, "freq_mhz": bt.TX_FREQ,
                                                "bw_mhz": bt.TX_BW, "fec_rate": bt.TX_FEC, "gi_sel": 0,
                                                "gain_mode": "slow_attack", "gain_db": 50})
        bt.check(code == 200 and r.get("ok") is not False, "RX tuned to the test channel", f"HTTP {code}")
        if code != 200 or r.get("ok") is False:
            sys.exit(f"RX tune failed: HTTP {code} {r.get('error', '')}")
        tx_owned = True
        code, r = tx.http(8089, "/api/tx/start", {"freq_mhz": bt.TX_FREQ, "bw_mhz": bt.TX_BW,
                                                  "fec_rate": bt.TX_FEC, "modulation": "QPSK", "gi_sel": 0,
                                                  "atten_db": a.atten,
                                                  "source": a.transport if a.transport != "rtmp" else "tcp",
                                                  "auto_key": True,
                                                  "rf_port": a.rf_port})
        bt.check(code == 200, "TX armed (auto-key)", f"HTTP {code} {r.get('error', '')}")
        time.sleep(1.0)
        st = tx.tx_status()
        bt.check(st.get("armed") is True and not st.get("on_air"), "TX armed and still muted",
                 st.get("summary", ""))
        mux = int(st.get("muxrate_bps") or 0)
        res["muxrate_bps"] = mux

        recv = Receiver(rx)
        recv.start()
        if a.transport == "rtmp":
            sender = threading.Thread(target=send_rtmp, daemon=True,
                                      args=(a.host, a.rtmp_key, mux, a.fill if a.fill > 0 else 0.6,
                                            a.seconds, state, a.burst_s, stop_send))
        else:
            sender = threading.Thread(target=send_stream, daemon=True,
                                      args=(a.host, a.transport, mux, a.fill, a.probe_hz, a.seconds, state, stop_send))
        sender.start()
        while "t_first" not in state and sender.is_alive():
            time.sleep(0.001)
        t_on = poll_until(lambda: tx.tx_status().get("on_air"), 10)
        backlog = []    # (t, ingest_backlog_ms, catchup_drops, payload_pct)
        while sender.is_alive():
            lt = tx.tx_status().get("latency")
            if lt:
                backlog.append((time.perf_counter() - state["t_first"], lt.get("ingest_backlog_ms"),
                                lt.get("catchup_drops"), lt.get("payload_pct")))
            time.sleep(0.2)
        sender.join()
        t_off = poll_until(lambda: not tx.tx_status().get("on_air"), 10)
        time.sleep(1.0)
        recv.stop.set()
        recv.join(timeout=5.0)

        t_first, t_last = state["t_first"], state["t_last"]
        hits = recv.hits
        res["keyup_on_air_s"] = round(t_on - t_first, 3) if t_on else None
        res["unkey_s"] = round(t_off - t_last, 3) if t_off else None
        res["probe_sent"] = state["sent"]
        res["probe_received"] = len(hits)
        res["rx_ts_pkts"] = recv.ts_pkts
        if hits:
            res["keyup_first_decode_s"] = round(hits[0][2] - t_first, 3)
            # steady state: skip the first second after the first decoded packet; end at sender's final seq
            steady = [(s, ts, tr) for (s, ts, tr) in hits if tr > hits[0][2] + 1.0]
            lat = [(tr - ts) * 1000 for (_, ts, tr) in steady] or [(tr - ts) * 1000 for (_, ts, tr) in hits]
            res["latency_ms"] = {"min": round(min(lat), 1), "median": round(statistics.median(lat), 1),
                                 "p95": round(pct(lat, 95), 1), "max": round(max(lat), 1),
                                 "n": len(lat)}
            if steady:
                seq_start = steady[0][0]
                seq_end = max(steady[-1][0], state["sent"] - 1)
                span = seq_end - seq_start + 1
                got_unique = len({s for (s, _, _) in steady if seq_start <= s <= seq_end})
                res["loss_pct_steady"] = round(100.0 * (span - got_unique) / span, 2)
        if a.transport == "rtmp":
            res["video_bps"] = state.get("video_bps")
            if state.get("ffmpeg_rc"):
                print(f"  !!    ffmpeg exited {state['ffmpeg_rc']}: {state.get('ffmpeg_err')}")
            pts = recv.pts
            if pts:
                res["keyup_first_decode_s"] = round(pts[0][1] - t_first, 3)
                lag = [(tr - t_first - p) * 1000 for (p, tr) in pts if tr > pts[0][1] + 1.0] or \
                      [(tr - t_first - p) * 1000 for (p, tr) in pts]
                res["pts_lag_ms"] = {"min": round(min(lag), 1), "median": round(statistics.median(lag), 1),
                                     "p95": round(pct(lag, 95), 1), "max": round(max(lag), 1), "n": len(lag)}
                third = max(1, len(lag) // 3)
                res["pts_lag_first_third_ms"] = round(statistics.median(lag[:third]), 1)
                res["pts_lag_last_third_ms"] = round(statistics.median(lag[-third:]), 1)
            hits = pts
        if backlog:
            bl = [b[1] for b in backlog if b[1] is not None]
            if bl:
                res["ingest_backlog_ms"] = {"median": round(statistics.median(bl), 1), "max": round(max(bl), 1)}
            res["catchup_drops"] = backlog[-1][2]
            res["payload_pct"] = statistics.median([b[3] for b in backlog if b[3] is not None and b[3] >= 0] or [-1])
        lt1 = tx.tx_status().get("latency") or {}
        res["keyup_ms_daemon"] = lt1.get("keyup_ms")
        res["unkey_ms_daemon"] = lt1.get("last_unkey_ms")
        res["unkey_reason"] = lt1.get("unkey_reason")
        if a.csv:
            with open(a.csv, "w", encoding="utf-8") as f:
                if a.transport == "rtmp":
                    f.write("pts_s,recv_s,pts_lag_ms\n")
                    for (p, tr) in hits:
                        f.write(f"{p:.4f},{tr - t_first:.4f},{(tr - t_first - p) * 1000:.1f}\n")
                else:
                    f.write("seq,send_s,latency_ms\n")
                    for (sq, ts, tr) in hits:
                        f.write(f"{sq},{ts - t_first:.4f},{(tr - ts) * 1000:.1f}\n")
        st1 = tx.tx_status()
        res["tx_ring_drops"] = st1.get("ring_drops")
        res["tx_underruns"] = st1.get("fpga", {}).get("underruns")
        rx1 = rx.rx_status()
        res["rx_bad_pkts"] = rx1.get("bad_pkts")

        print(f"== latency probe: {a.transport.upper()} at {a.fill:.0%} of {mux} bit/s, "
              f"TX{a.rf_port} {a.atten} dB -> {rx.host}")
        print(f"  key-up   : on air after {res['keyup_on_air_s']} s, "
              f"first packet decoded after {res.get('keyup_first_decode_s')} s")
        if "pts_lag_ms" in res:
            m = res["pts_lag_ms"]
            print(f"  PTS lag  : min {m['min']} / median {m['median']} / p95 {m['p95']} / max {m['max']} ms "
                  f"(first third {res['pts_lag_first_third_ms']}, last third {res['pts_lag_last_third_ms']}; "
                  f"video {res['video_bps']} bit/s)")
        if "ingest_backlog_ms" in res:
            print(f"  backlog  : TX ingest median {res['ingest_backlog_ms']['median']} / max "
                  f"{res['ingest_backlog_ms']['max']} ms, {res.get('catchup_drops')} nulls shed, "
                  f"payload {res.get('payload_pct')} % of the mux")
        if res.get("unkey_reason"):
            print(f"  daemon   : key-up {res['keyup_ms_daemon']} ms, unkey {res['unkey_ms_daemon']} ms "
                  f"after last input ({res['unkey_reason']})")
        if "latency_ms" in res:
            m = res["latency_ms"]
            print(f"  latency  : min {m['min']} / median {m['median']} / p95 {m['p95']} / max {m['max']} ms "
                  f"({m['n']} packets)")
            print(f"  loss     : {res.get('loss_pct_steady')} % of probe packets in steady state "
                  f"({res['probe_received']}/{res['probe_sent']} overall)")
        elif a.transport != "rtmp":
            print(f"  latency  : NO probe packets decoded ({recv.ts_pkts} TS packets seen; "
                  f"last stream error: {recv.error})")
        print(f"  unkey    : off air {res['unkey_s']} s after the last byte")
        bt.check(bool(hits), "probe packets crossed the link")
    finally:
        stop_send.set()
        proc = state.get("proc")
        if proc is not None and proc.poll() is None:
            proc.terminate()
        if sender is not None and sender.is_alive():
            sender.join(timeout=5.0)
        if recv is not None:
            recv.stop.set()
            if recv.is_alive():
                recv.join(timeout=5.0)
        if tx_owned:
            bt.check(bt.make_safe(tx), "final state: TX muted")
            try:
                # Put the saved TX settings back without keying: arm with no input, then stop.
                tx.http(8089, "/api/tx/start", bt.tx_restore_body(tx0))
                bt.make_safe(tx)
            except Exception as e:  # noqa: BLE001
                print(f"  !!    could not restore the saved TX port: {e}")
        if rx_restore is not None:
            code, _ = rx.http(8088, "/api/config", rx_restore)
            bt.check(code == 200, f"RX on {rx.host} restored")
        tx.close()
        if rx is not tx:
            rx.close()
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(res, f, indent=2)
    sys.exit(1 if bt.results.count(False) else 0)


if __name__ == "__main__":
    main()
