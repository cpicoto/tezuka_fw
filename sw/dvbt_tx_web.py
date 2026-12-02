#!/usr/bin/env python3
"""
Lightweight HTTP Web Control Panel for LibreSDR DVB-T TX (wraps sw/dvbt_tx.py).
Serves web/tx.html on http://0.0.0.0:8089/ and exposes:
  GET  /api/tx/status
  POST /api/tx/start
  POST /api/tx/stop
Always mutes AD9363A TX cleanly on stop or exit.
"""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import signal
import socket
import subprocess
import sys
import threading
import time

ROOT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TX_SCRIPT = os.path.join(ROOT_DIR, "sw", "dvbt_tx.py")
TX_HTML = os.path.join(ROOT_DIR, "web", "tx.html")


class TxManager:
    def __init__(self, sdr_ip: str):
        self.sdr_ip = sdr_ip
        self.lock = threading.Lock()
        self.iio_lock = threading.Lock()
        self.proc = None
        self.summary = ""
        self.on_air = False
        self.inhibit = False
        self.auto_key = False
        self.auto_cfg = None
        self.hw_atten = "--"
        self.hw_fs_mhz = 0.0
        self.hw_powerdown = 1
        self.host_ip = self._detect_host_ip()
        self.log_lines = ["Ready (TX muted)."]
        self._refresh_hw()

    def _detect_host_ip(self) -> str:
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.connect((self.sdr_ip, 80))
            ip = s.getsockname()[0]
            s.close()
            return ip
        except Exception:
            return "127.0.0.1"

    def _refresh_hw(self):
        uri = f"ip:{self.sdr_ip}"
        with self.iio_lock:
            try:
                g = subprocess.check_output(
                    ["iio_attr", "-u", uri, "-c", "ad9361-phy", "-o", "voltage0", "hardwaregain"],
                    stderr=subprocess.DEVNULL, text=True, timeout=2
                ).strip()
                fs = subprocess.check_output(
                    ["iio_attr", "-u", uri, "-c", "ad9361-phy", "-i", "voltage0", "sampling_frequency"],
                    stderr=subprocess.DEVNULL, text=True, timeout=2
                ).strip()
                pd = subprocess.check_output(
                    ["iio_attr", "-u", uri, "-c", "ad9361-phy", "-o", "altvoltage1", "powerdown"],
                    stderr=subprocess.DEVNULL, text=True, timeout=2
                ).strip()
                with self.lock:
                    self.hw_atten = g
                    self.hw_fs_mhz = float(fs.split()[0]) / 1e6
                    self.hw_powerdown = int(pd.split()[0])
            except Exception:
                pass

    def _mute_hw(self):
        uri = f"ip:{self.sdr_ip}"
        with self.iio_lock:
            for ch, attr, val in [("voltage0", "hardwaregain", "-89.00"), ("altvoltage1", "powerdown", "1")]:
                subprocess.run(
                    ["iio_attr", "-u", uri, "-c", "ad9361-phy", "-o", ch, attr, val],
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=3
                )
        self._refresh_hw()

    def set_live_atten(self, atten_db: float) -> dict:
        if atten_db > 0.0:
            atten_db = -atten_db
        atten_db = max(-89.75, min(0.0, atten_db))
        with self.lock:
            if self.auto_cfg is not None:
                self.auto_cfg["atten"] = atten_db
            on_air = (self.proc is not None and self.proc.poll() is None and self.on_air and not self.inhibit)
        if not on_air:
            return {"ok": True, "applied": False, "hw_atten": self.hw_atten}
        uri = f"ip:{self.sdr_ip}"
        with self.iio_lock:
            out = subprocess.check_output(
                ["iio_attr", "-u", uri, "-c", "ad9361-phy", "-o", "voltage0", "hardwaregain", f"{atten_db:.2f}"],
                stderr=subprocess.STDOUT, text=True, timeout=3
            ).strip()
        with self.lock:
            self.hw_atten = out
            self.log_lines.append(f"[ui] Live TX atten updated -> {out}")
            if len(self.log_lines) > 80:
                self.log_lines = self.log_lines[-80:]
        return {"ok": True, "applied": True, "hw_atten": out}

    def _reader(self, proc):
        benign = ("allocate_buffer", "Broken pipe", "Error muxing a packet", "Error closing file", "Error writing trailer", "Error submitting a packet")
        for line in proc.stderr:
            txt = line.rstrip("\r\n")
            if not txt or any(b in txt for b in benign):
                continue
            if "[dvbt_tx] STREAM_ACTIVE" in txt:
                with self.lock:
                    if self.proc is proc:
                        self.on_air = True
                threading.Timer(0.4, self._refresh_hw).start()
                continue
            if "Error during demuxing" in txt or "Error retrieving a packet from demuxer" in txt:
                continue
            with self.lock:
                self.log_lines.append(txt)
                if len(self.log_lines) > 80:
                    self.log_lines = self.log_lines[-80:]
        proc.wait()
        rearm_cfg = None
        with self.lock:
            if self.proc is proc:
                self.proc = None
                self.summary = ""
                self.on_air = False
                if self.auto_key and not self.inhibit and self.auto_cfg is not None:
                    rearm_cfg = dict(self.auto_cfg)
        self._refresh_hw()
        if rearm_cfg is not None:
            time.sleep(0.4)
            with self.lock:
                still_armed = self.auto_key and not self.inhibit and self.proc is None
            if still_armed:
                try:
                    self._launch(rearm_cfg, wait_for_stream=True, keep_log=True)
                except Exception as e:
                    with self.lock:
                        self.log_lines.append(f"[ui] Auto-key re-arm error: {e}")

    def stop(self, quiet: bool = False, clear_auto: bool = True):
        with self.lock:
            p = self.proc
            self.proc = None
            self.summary = ""
            self.on_air = False
            if clear_auto:
                self.auto_key = False
                self.auto_cfg = None
        was_running = p is not None and p.poll() is None
        if was_running:
            p.send_signal(signal.SIGINT)
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
        if not quiet:
            self._mute_hw()
            if was_running:
                with self.lock:
                    self.log_lines.append("[ui] TX stopped & muted.")

    def set_inhibit(self, inhibit: bool):
        with self.lock:
            self.inhibit = bool(inhibit)
        if inhibit:
            # Immediately stop & mute TX (preserving auto_key preference or disarming safely!)
            self.stop(quiet=False, clear_auto=False)
            with self.lock:
                self.log_lines.append("[ui] TX INHIBIT ENABLED (Maintenance Lockout — RF & stream auto-key blocked!).")
        else:
            rearm_cfg = None
            with self.lock:
                self.log_lines.append("[ui] TX INHIBIT cleared (normal operation restored).")
                if self.auto_key and self.auto_cfg is not None and self.proc is None:
                    rearm_cfg = dict(self.auto_cfg)
            if rearm_cfg is not None:
                self._launch(rearm_cfg, wait_for_stream=True, keep_log=True)

    def set_auto_key(self, enabled: bool, cfg: dict):
        if not enabled:
            self.stop(quiet=False, clear_auto=True)
            with self.lock:
                self.log_lines.append("[ui] Auto-Key TX on Stream DISARMED.")
            return
        src = str(cfg.get("source", ""))
        if not src.startswith(("rtmp:", "srt:", "rtp:", "udp:", "udp_copy:", "rtsp://", "rtp://", "srt://", "rtmp://")):
            raise ValueError("Select a network stream source (RTMP, SRT, RTP, UDP, or RTSP) before arming Auto-Key!")
        cfg_copy = dict(cfg)
        cfg_copy["duration"] = 0.0
        with self.lock:
            self.auto_key = True
            self.auto_cfg = cfg_copy
            inhibited = self.inhibit
        if inhibited:
            self.stop(quiet=True, clear_auto=False)
            with self.lock:
                self.log_lines.append("[ui] Auto-Key armed, but TX INHIBIT is ON (RF stays locked out until maintenance toggle is cleared).")
            return
        self.stop(quiet=True, clear_auto=False)
        self._launch(cfg_copy, wait_for_stream=True, keep_log=False)

    def start(self, cfg: dict):
        with self.lock:
            if self.inhibit:
                raise RuntimeError("TX INHIBIT (Maintenance Lockout) is ON! Disable Maintenance Lockout before transmitting.")
        src = str(cfg.get("source", ""))
        dur = float(cfg.get("duration", 15.0))
        is_net = src.startswith(("rtmp:", "srt:", "rtp:", "udp:", "udp_copy:", "rtsp://", "rtp://", "srt://", "rtmp://"))
        if is_net and dur == 0.0:
            # Keep RTMP/SRT/RTP/UDP listener persistently armed across OBS stop/start cycles!
            self.set_auto_key(True, cfg)
            return
        self.stop(quiet=True, clear_auto=True)
        self._launch(cfg, wait_for_stream=False, keep_log=False)

    def _launch(self, cfg: dict, wait_for_stream: bool = False, keep_log: bool = False):
        freq = float(cfg.get("freq", 435.25))
        bw = float(cfg.get("bw", 2.0))
        constel = str(cfg.get("constel", "qpsk"))
        fec = str(cfg.get("fec", "2/3"))
        gi = str(cfg.get("gi", "1/32"))
        mode = str(cfg.get("mode", "2k"))
        atten = float(cfg.get("atten", -20.0))
        video_kbps = int(cfg.get("video_kbps", 1400))
        if video_kbps > 1500:
            video_kbps = 1500
        if video_kbps < 250:
            video_kbps = 250
        callsign = str(cfg.get("callsign", "NOCALL"))[:20]
        source = str(cfg.get("source", "motion"))
        res = str(cfg.get("res", "1280x720"))
        if res not in ("1920x1080", "1280x720", "960x540", "720x480", "640x360", "auto"):
            res = "1280x720"
        clock_mode = str(cfg.get("clock_mode", "auto"))
        if clock_mode not in ("auto", "duplex6m", "native"):
            clock_mode = "duplex6m" if bool(cfg.get("duplex_6m", False)) else "auto"
        duration = float(cfg.get("duration", 15.0))

        cmd = [
            sys.executable, TX_SCRIPT,
            "--sdr", self.sdr_ip,
            "--freq", f"{freq:.4f}",
            "--bw", f"{bw:g}",
            "--constel", constel,
            "--fec", fec,
            "--gi", gi,
            "--mode", mode,
            "--atten", f"{atten:.1f}",
            "--video-kbps", str(video_kbps),
            "--res", res,
            "--callsign", callsign,
            "--source", source,
            "--clock-mode", clock_mode,
            "--duration", f"{duration:.1f}",
        ]
        if wait_for_stream:
            cmd.append("--wait-for-stream")

        summary = f"{freq:.3f} MHz {bw:g}M {constel.upper()} {fec} ({res}, {video_kbps/1000:.2f}M)"
        with self.lock:
            msg = f"[ui] Armed Auto-Key listener: {source} -> {summary}" if wait_for_stream else f"[ui] Starting: {summary}"
            if keep_log:
                self.log_lines.append(msg)
                if len(self.log_lines) > 80:
                    self.log_lines = self.log_lines[-80:]
            else:
                self.log_lines = [msg]
            self.on_air = False
            self.proc = subprocess.Popen(
                cmd,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
                bufsize=1,
            )
            self.summary = summary
            p = self.proc
        t = threading.Thread(target=self._reader, args=(p,), daemon=True)
        t.start()
        threading.Timer(1.2, self._refresh_hw).start()

    def status(self) -> dict:
        with self.lock:
            running = self.proc is not None and self.proc.poll() is None
            if not running:
                self.proc = None
                self.summary = ""
                self.on_air = False
            return {
                "running": running,
                "on_air": running and self.on_air,
                "armed": running and (not self.on_air),
                "auto_key": self.auto_key,
                "inhibit": self.inhibit,
                "summary": self.summary,
                "hw_atten": self.hw_atten,
                "hw_fs_mhz": round(self.hw_fs_mhz, 3),
                "hw_powerdown": self.hw_powerdown,
                "host_ip": self.host_ip,
                "log": "\n".join(self.log_lines),
            }


def make_handler(mgr: TxManager):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def _send_json(self, obj: dict, code: int = 200):
            body = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path in ("/", "/tx.html", "/index.html"):
                with open(TX_HTML, "rb") as f:
                    data = f.read()
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()
                self.wfile.write(data)
                return
            if self.path == "/api/tx/status":
                self._send_json(mgr.status())
                return
            self.send_response(404)
            self.end_headers()

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length) if length > 0 else b"{}"
            if self.path == "/api/tx/start":
                try:
                    cfg = json.loads(raw.decode("utf-8"))
                    mgr.start(cfg)
                    self._send_json(mgr.status())
                except Exception as e:
                    st = mgr.status()
                    st["error"] = str(e)
                    self._send_json(st, 400)
                return
            if self.path == "/api/tx/stop":
                mgr.stop()
                self._send_json(mgr.status())
                return
            if self.path == "/api/tx/atten":
                try:
                    cfg = json.loads(raw.decode("utf-8"))
                    res = mgr.set_live_atten(float(cfg.get("atten", -20.0)))
                    self._send_json(res)
                except Exception as e:
                    self._send_json({"ok": False, "error": str(e)}, 400)
                return
            if self.path == "/api/tx/inhibit":
                try:
                    cfg = json.loads(raw.decode("utf-8"))
                    mgr.set_inhibit(bool(cfg.get("inhibit", False)))
                    self._send_json(mgr.status())
                except Exception as e:
                    self._send_json({"ok": False, "error": str(e)}, 400)
                return
            if self.path == "/api/tx/autokey":
                try:
                    cfg = json.loads(raw.decode("utf-8"))
                    mgr.set_auto_key(bool(cfg.get("enabled", False)), cfg)
                    self._send_json(mgr.status())
                except Exception as e:
                    st = mgr.status()
                    st["error"] = str(e)
                    self._send_json(st, 400)
                return
            self.send_response(404)
            self.end_headers()

    return Handler


def main() -> int:
    ap = argparse.ArgumentParser(description="LibreSDR DVB-T TX Web Control Panel")
    ap.add_argument("--sdr", default="192.168.2.1")
    ap.add_argument("--port", type=int, default=8089)
    args = ap.parse_args()

    mgr = TxManager(args.sdr)
    srv = ThreadingHTTPServer(("0.0.0.0", args.port), make_handler(mgr))

    def on_sig(signum, frame):
        mgr.stop()
        threading.Thread(target=srv.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, on_sig)
    signal.signal(signal.SIGTERM, on_sig)

    print(f"[tx_web] DVB-T TX Control Panel listening on http://0.0.0.0:{args.port}/ (target SDR={args.sdr})", flush=True)
    try:
        srv.serve_forever()
    finally:
        mgr.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
