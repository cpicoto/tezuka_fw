#!/usr/bin/env python3
"""On-air bench for one DVB-T board: its transmitter into its own receiver, DVB-T and DVB-T2.

  python3 air_bench.py <board> --freq 435.25 --out bench_out

For each mode the board is keyed with a 30 s test card (ffmpeg, as UDP to the TS input) at low level, its
receiver is tuned to the same frequency and standard, and the receiver is polled once a second. A mode
passes when the transmitter keyed, the receiver stayed locked after the first seconds, no packet was lost
while locked, and the board is back as it was found.

The received stream is recorded too and looked into (ts_check.py): sound and picture must be there without
a gap, in time for the PCR, with the tone of this mode from start to end, and the multiplexer must have
dropped nothing. The narrow channels carry sound only. --no-content leaves this out.

THIS TRANSMITS. Choose a frequency you may use, the RF output that goes to an antenna or a load (never to
an amplifier), and a level that fits the coupling between that output and the receive input.

The run pairs a temporary device with the code of the board's LAN-only code page and removes it at the end.
It keys nothing if the board is on the air, inhibited or disarmed, and unkeys at once if the board goes on
the air on another output or frequency. Transmit and receive settings, both standards included, are put
back after every mode.

--capture runs a command of your own while the board is on the air, for a recording with another receiver:
{freq} (MHz), {seconds}, {out} (a file name in the output folder) and {mode} are filled in.

Needs python3 and ffmpeg with libx264 on the PC. Results: <out>/<mode>/result.json and run_log.jsonl.
"""
import argparse
import json
import os
import shlex
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request

import ts_check

MODES = {  # name: (standard, DVB-T2 modulation, code rate, channel width in MHz or None for --bw, tone in Hz)
    "dvbt_qpsk_2_3": ("dvbt", None, "2/3", None, 1000),
    "dvbt2_qpsk_2_3": ("dvbt2", "QPSK", "2/3", None, 1200),
    "dvbt2_16qam_2_3": ("dvbt2", "16QAM", "2/3", None, 1400),
    "dvbt2_64qam_3_5": ("dvbt2", "64QAM", "3/5", None, 1600),
    "dvbt2_gi16_qpsk_2_3": ("dvbt2", "QPSK", "2/3", None, 1300),
    # narrow channels: no room for the picture, sound only
    "dvbt_333k_qpsk_1_2": ("dvbt", None, "1/2", 0.333, 700),
    "dvbt_125k_qpsk_1_2": ("dvbt", None, "1/2", 0.125, 800),
    "dvbt_62k5_qpsk_1_2": ("dvbt", None, "1/2", 0.0625, 900),
    "dvbt2_333k_qpsk_1_2": ("dvbt2", "QPSK", "1/2", 0.333, 1100),
}
GI = {"dvbt2_gi16_qpsk_2_3": "1/16"}     # guard interval, 1/32 for the others
CARD_BPS = 1500000          # the test card's transport stream rate, less where the channel is slower
CARD_MIN = 800000           # the picture needs that much
TX_KEYS = ("freq_mhz", "bw_mhz", "fec_rate", "gi_str", "modulation", "atten_db", "iq_gain_db", "rf_port", "source", "auto_key")
STD_KEYS = ("standard", "t2_modulation", "t2_rate")


class Board:
    def __init__(self, host):
        self.host, self.token = host, ""

    def http(self, port, path, body=None, timeout=6):
        req = urllib.request.Request(f"http://{self.host}:{port}{path}", data=None if body is None else json.dumps(body).encode(),
                                     headers={"Authorization": "Bearer " + self.token, "Content-Type": "application/json"},
                                     method="GET" if body is None else "POST")
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                return r.status, json.loads(r.read().decode() or "{}")
        except urllib.error.HTTPError as e:
            try:
                return e.code, json.loads(e.read().decode() or "{}")
            except ValueError:
                return e.code, {}

    def tx(self):
        return self.http(8089, "/api/tx/status")[1]

    def rx(self):
        return self.http(8088, "/api/status")[1]


def mux_drops(b):
    """Packets the multiplexer left out, all sources together; None without the counters."""
    c, d = b.http(8089, "/api/mux/status")
    src = d.get("mux", {}).get("sources")
    return sum(x.get("drop_pkts", 0) + x.get("overflow_drops", 0) for x in src) if c == 200 and isinstance(src, list) else None


def record(b, path, seconds, done):
    """The stream the receiver gives out, for so many seconds. Runs in a thread of its own."""
    end = time.time() + seconds
    try:
        req = urllib.request.Request(f"http://{b.host}:8088/stream.ts", headers={"Authorization": "Bearer " + b.token})
        with urllib.request.urlopen(req, timeout=5) as r, open(path, "wb") as f:
            while time.time() < end:
                d = r.read1(65536)
                if not d:
                    break
                f.write(d)
    except OSError as e:
        done["error"] = str(e)


def card(a, name, bw, bps):
    """The ffmpeg call for the test card: colour bars and the mode's tone at bps, or in a narrow channel the tone alone."""
    tone = MODES[name][4]
    cmd = [a.ffmpeg, "-hide_banner", "-loglevel", "error", "-re"]
    if bw >= 1:     # H.264 + AAC, constant rate below the channel rate
        v = "%dk" % ((bps - 400000) // 1000)
        cmd += ["-f", "lavfi", "-i", "smptebars=size=640x360:rate=25", "-f", "lavfi", "-i", f"sine=frequency={tone}:sample_rate=48000",
                "-c:v", "libx264", "-preset", "veryfast", "-tune", "zerolatency", "-pix_fmt", "yuv420p",
                "-g", "25", "-b:v", v, "-maxrate", v, "-bufsize", "600k", "-c:a", "aac", "-b:a", "96k", "-muxrate", str(bps)]
    else:
        cmd += ["-f", "lavfi", "-i", f"sine=frequency={tone}:sample_rate=16000", "-c:a", "aac", "-b:a", "24k" if bw > 0.2 else "10k",
                "-ac", "1", "-pat_period", "1"]
    return cmd + ["-t", str(a.seconds), "-metadata", "service_name=BENCH", "-f", "mpegts", f"udp://{a.board}:5000?pkt_size={1316 if bw >= 1 else 188}"]


def run_mode(a, name, out):
    std, t2mod, t2rate, bw, tone = MODES[name]
    t2, bw = std == "dvbt2", bw or a.bw
    fec = "2/3" if t2 else t2rate
    content = None
    os.makedirs(out, exist_ok=True)
    logf = open(os.path.join(out, "run_log.jsonl"), "w", encoding="utf-8")
    t_start = time.time()

    def log(ev, **kw):
        logf.write(json.dumps({"t": round(time.time() - t_start, 2), "ev": ev, **kw}) + "\n")
        logf.flush()

    b = Board(a.board)
    result = {"mode": name, "standard": std, "freq_mhz": a.freq, "atten_db": a.atten, "rf_port": a.port, "keyed": False, "why": ""}

    def finish(why=""):
        result["why"] = why
        json.dump(result, open(os.path.join(out, "result.json"), "w"), indent=1)
        logf.close()
        return result

    c, d = b.http(8089, "/api/pair/code")
    c, d = b.http(8089, "/api/pair", {"name": "Air bench (temporary)", "code": d.get("code", "")})
    if c != 200 or not d.get("token"):
        return finish("could not pair (HTTP %d)" % c)
    b.token = d["token"]

    def unpair():
        c, d = b.http(8089, "/api/pair/unpair", {})
        log("unpaired", code=c, ok=d.get("ok"))
        result["unpaired"] = c == 200

    t0, r0, std0 = b.tx(), b.rx(), b.http(8089, "/api/tx/standard")[1]
    tx_saved = {k: t0.get(k) for k in TX_KEYS}
    std_saved = {k: std0[k] for k in STD_KEYS if std0.get(k)}
    rx_saved = {"rf_port": r0.get("rf_port", 1), "freq_mhz": r0.get("freq_hz", 0) / 1e6, "bw_mhz": r0.get("bw_mhz", 6),
                "standard": r0.get("standard", "dvbt"), "fec_rate": r0.get("fec_rate"), "gi_sel": r0.get("gi_sel", 0),
                "gain_mode": r0.get("gain_mode"), "gain_db": r0.get("gain_db")}
    log("saved", tx=tx_saved, standard=std_saved, rx=rx_saved, armed=t0.get("armed"), on_air=t0.get("on_air"))
    if t0.get("on_air") or t0.get("inhibit") or t0.get("sdr_disarmed"):
        unpair()
        return finish("board on the air, inhibited or disarmed: nothing keyed")

    def stop_tx(why):
        c, d = b.http(8089, "/api/tx/stop", {})
        log("tx_stop", why=why, code=c, on_air=d.get("on_air"))

    body = {"standard": std, "bw_mhz": bw}
    if t2:
        body.update(t2_modulation=t2mod, t2_rate=t2rate)
    c, d = b.http(8089, "/api/tx/standard", body)
    log("tx_standard_set", code=c, standard=d.get("standard"), muxrate=d.get("muxrate_bps"), err=d.get("error"))
    if c != 200 or d.get("standard") != std:
        if c == 200:
            b.http(8089, "/api/tx/standard", std_saved)
        unpair()
        return finish("the board did not take the standard: %s" % d.get("error"))

    hb_run, ff, cap, polls, key_s = [True], None, None, [], None

    def heartbeat():
        while hb_run[0]:
            try:
                b.http(8089, "/api/tx/heartbeat", {}, timeout=4)
            except OSError as e:
                log("heartbeat_error", err=str(e))
            time.sleep(3)

    try:
        c, d = b.http(8089, "/api/tx/start", {"standard": std, "freq_mhz": a.freq, "bw_mhz": bw, "fec_rate": fec, "gi_str": GI.get(name, "1/32"),
                                              "modulation": "QPSK", "atten_db": a.atten, "rf_port": a.port, "source": "udp",
                                              "auto_key": True, "require_heartbeat": True})
        log("tx_armed", code=c, freq=d.get("freq_mhz"), port=d.get("rf_port"), atten=d.get("atten_db"), on_air=d.get("on_air"), err=d.get("error"))
        if c != 200 or abs(float(d.get("freq_mhz", 0)) - a.freq) > 0.001 or d.get("rf_port") != a.port or abs(float(d.get("atten_db", 0)) - a.atten) > 0.01:
            raise RuntimeError("the board did not take the bench settings: nothing keyed")
        # the rate of the channel as it is now: before the start the board still had its own width and code rate
        c, d = b.http(8089, "/api/tx/standard")
        net = int(d.get("muxrate_bps") or 0)
        bps = min(CARD_BPS, net - 100000)
        log("rate", code=c, muxrate=net, card=bps)
        if c != 200 or net <= 0 or (bw >= 1 and bps < CARD_MIN):
            raise RuntimeError("the mode is too slow for the test card (%d bit/s): nothing keyed" % net)
        threading.Thread(target=heartbeat, daemon=True).start()
        c, d = b.http(8088, "/api/config", {"standard": std, "rf_port": a.port, "freq_mhz": a.freq, "bw_mhz": bw, "fec_rate": fec,
                                            "gi_sel": 0, "gain_mode": "slow_attack"})
        log("rx_tuned", code=c, err=d.get("error"))
        time.sleep(1.0)
        drops0 = mux_drops(b)
        ff = subprocess.Popen(card(a, name, bw, bps), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        t_feed = time.time()
        while time.time() - t_feed < a.seconds + 1:
            s = b.tx()
            on = bool(s.get("on_air"))
            if on and (s.get("rf_port") != a.port or abs(float(s.get("freq_mhz", 0)) - a.freq) > 0.001):
                stop_tx("on the air on the wrong output or frequency")
                raise RuntimeError("unkeyed: wrong output or frequency")
            if on and key_s is None:
                key_s = round(time.time() - t_feed, 2)
                result["keyed"] = True
                log("on_air", after_s=key_s, hw_atten=s.get("hw_atten"), port=s.get("rf_port"), freq=s.get("freq_mhz"))
                if a.capture:
                    cmd = a.capture.format(freq=a.freq, seconds=a.capture_seconds, out=os.path.join(out, "capture.cs16"), mode=name)
                    cap = subprocess.Popen(shlex.split(cmd, posix=os.name != "nt"), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if on:
                r = b.rx()
                q = r.get("t2", {})
                polls.append({"t": round(time.time() - t_feed, 1),
                              "lock": bool(r.get("ts_locked")) and (not t2 or bool(q.get("locked"))),
                              "ok": r.get("ok_pkts"), "bad": r.get("bad_pkts"), "rs": r.get("rs_fixes"), "rssi": r.get("rssi_db"),
                              "mer_db": q.get("mer_db") if t2 else r.get("mer_db"), "rx_standard": r.get("standard"),
                              "t2_modulation": q.get("modulation"), "t2_rate": q.get("rate"), "t2_frames": q.get("frames"),
                              "t2_frames_bad": q.get("frames_bad"), "t2_frames_skipped": q.get("frames_skipped"), "t2_bad_blocks": q.get("bad_blocks"),
                              "underruns": s.get("fpga", {}).get("underruns"), "tx_standard": s.get("standard")})
                log("poll", **polls[-1])
                # from the first lock that has settled to a little before the end
                left = a.seconds - 2 - (time.time() - t_feed)
                if not a.no_content and content is None and polls[-1]["lock"] and time.time() - t_feed - key_s >= a.settle and left >= 5:
                    content = {"seconds": left, "file": os.path.join(out, "received.ts")}
                    content["thread"] = threading.Thread(target=record, args=(b, content["file"], left, content), daemon=True)
                    content["thread"].start()
            if ff.poll() is not None and not on and key_s is not None:
                break
            time.sleep(1.0)
        if cap:
            result["capture"] = (cap.communicate(timeout=120)[0].strip().splitlines() or [""])[-1][:400]
        ffout = ff.communicate(timeout=20)[0]
        if ffout.strip():
            log("ffmpeg", out=ffout.strip()[-300:])
        t_end, unkey = time.time(), None
        while time.time() - t_end < 8:
            if not b.tx().get("on_air"):
                unkey = round(time.time() - t_end, 2)
                break
            time.sleep(0.25)
        result.update(key_up_s=key_s, unkey_s=unkey)
        if content:
            content.pop("thread").join(10)
            if "error" in content:
                result["content"] = {"ok": False, "text": "no recording: " + content["error"]}
            else:
                ok, r = ts_check.check(content["file"], tone, bw >= 1, content["seconds"] * 0.8, a.ffmpeg)
                result["content"] = {"ok": ok, "text": ts_check.text(r), "findings": r}
            log("content", **result["content"])
        drops1 = mux_drops(b)
        result["mux_drops"] = None if drops0 is None or drops1 is None else drops1 - drops0
    except (RuntimeError, OSError, subprocess.SubprocessError) as e:
        result["why"] = str(e)
        log("error", err=str(e))
    finally:
        hb_run[0] = False
        for p in (ff, cap):
            if p and p.poll() is None:
                p.kill()
        stop_tx("end of run")
        time.sleep(5)
        # back to the board's own settings, armed in standby as it was; this call must not key
        c, d = b.http(8089, "/api/tx/standard", std_saved)
        log("tx_standard_restored", code=c, standard=d.get("standard"), err=d.get("error"))
        c, d = b.http(8089, "/api/tx/start", dict(tx_saved, auto_key=True, require_heartbeat=False, standard=std_saved.get("standard", "dvbt")))
        time.sleep(2)
        s = b.tx()
        if s.get("on_air"):
            stop_tx("the restore keyed the transmitter")
        diff = {k: (tx_saved[k], s.get(k)) for k in TX_KEYS if s.get(k) != tx_saved[k]}
        if s.get("standard") != std_saved.get("standard"):
            diff["standard"] = (std_saved.get("standard"), s.get("standard"))
        log("tx_restored", code=c, diff=diff, armed=s.get("armed"), on_air=s.get("on_air"), hw_atten=s.get("hw_atten"))
        c, d = b.http(8088, "/api/config", rx_saved)
        time.sleep(1)
        r = b.rx()
        log("rx_restored", code=c, standard=r.get("standard"), freq_hz=r.get("freq_hz"), rf_port=r.get("rf_port"))
        result["end_state"] = {"on_air": bool(b.tx().get("on_air")), "tx_diff": diff,
                               "rx_back": r.get("standard") == rx_saved["standard"] and abs(r.get("freq_hz", 0) / 1e6 - rx_saved["freq_mhz"]) < 0.001}
        unpair()
    result["polls"] = polls
    return finish(result["why"])


def verdict(r, settle, content=True):
    p = r.get("polls", [])
    late = [x for x in p if x["t"] >= settle]
    locked = [x for x in p if x["lock"]]
    bad = locked[-1]["bad"] - locked[0]["bad"] if locked else None
    mer = [x["mer_db"] for x in locked if isinstance(x.get("mer_db"), (int, float)) and x["mer_db"] > 0]
    end = r.get("end_state", {})
    ok = (r.get("keyed") and late and all(x["lock"] for x in late) and bad == 0 and not end.get("on_air", True)
          and not end.get("tx_diff") and end.get("rx_back") and r.get("unpaired"))
    ct = r.get("content") or {"ok": False, "text": "nothing recorded"}
    if content:
        ok = ok and ct["ok"] and r.get("mux_drops") == 0      # None: the counters could not be read
    last = locked[-1] if locked else {}
    return bool(ok), ("locked %d of %d polls, bad packets %s, MER %s dB, T2 frames bad %s skipped %s, key-up %s s%s%s"
                      % (len(locked), len(p), bad, "%.1f to %.1f" % (min(mer), max(mer)) if mer else "-",
                         last.get("t2_frames_bad"), last.get("t2_frames_skipped"), r.get("key_up_s"),
                         "; multiplexer dropped %s; received: %s" % (r.get("mux_drops"), ct["text"]) if content else "",
                         "; " + r["why"] if r.get("why") else ""))


def main():
    ap = argparse.ArgumentParser(description="On-air bench for one DVB-T board, DVB-T and DVB-T2. THIS TRANSMITS.")
    ap.add_argument("board", help="host name or address of the board")
    ap.add_argument("--freq", type=float, required=True, help="MHz; a frequency you may transmit on")
    ap.add_argument("--out", default="air_bench_out")
    ap.add_argument("--atten", type=float, default=-20.0, help="transmit attenuation in dB, 0 = full level (default -20)")
    ap.add_argument("--port", type=int, default=2, choices=(1, 2), help="RF output and input of the board (default 2)")
    ap.add_argument("--bw", type=float, default=2.0, help="channel width in MHz of the modes without one of their own (default 2)")
    ap.add_argument("--seconds", type=int, default=30)
    ap.add_argument("--settle", type=float, default=5.0, help="seconds on the air after which the receiver must stay locked")
    ap.add_argument("--modes", default=",".join(MODES), help="comma separated, of: " + ", ".join(MODES))
    ap.add_argument("--ffmpeg", default="ffmpeg")
    ap.add_argument("--no-content", action="store_true", help="only locks and packet counters: do not record and look into the received stream")
    ap.add_argument("--capture", help="command to run while on the air; {freq} {seconds} {out} {mode} are filled in")
    ap.add_argument("--capture-seconds", type=float, default=4.0)
    a = ap.parse_args()
    if a.atten > 0 or a.atten < -89:
        ap.error("--atten is 0 to -89 dB")
    names = [m for m in a.modes.split(",") if m]
    for m in names:
        if m not in MODES:
            ap.error("unknown mode " + m)
    fails = 0
    for m in names:
        r = run_mode(a, m, os.path.join(a.out, m))
        ok, text = verdict(r, a.settle, not a.no_content)
        fails += not ok
        print("%-20s %s  %s" % (m, "PASS" if ok else "FAIL", text), flush=True)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
