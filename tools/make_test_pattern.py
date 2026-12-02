#!/usr/bin/env python3
"""Make a DVB-T test-pattern TS for the board's file source, with the transmission settings shown on screen.

  python tools/make_test_pattern.py --from-board <sdr-ip> --out test_pattern_1255_6m.ts
  python tools/make_test_pattern.py --freq 1255 --bw 6 --fec 1/2 --gi 1/32 --callsign AD7NP --out tp.ts

The TX daemon sends a file source as fast as the channel takes it, so the file is muxed CBR at exactly the
channel's useful bit rate (the same figure /api/tx/status reports as muxrate_bps): it then plays at real time
and loops every --seconds with no timestamp drift. A file made for another rate plays too fast or too slow
(the stock 2 MHz test card at 6 MHz runs 2.2x real time and loops every 4.5 s).

Picture: HD SMPTE bars, a sweeping white square (motion), and the settings, callsign and a running clock /
frame counter (a frozen clock shows a stall). Sound: 1 kHz tone. PIDs as the repeater sources use: PMT 0x640,
video 0x641, audio 0x642, service 435. Needs ffmpeg with libx264 and drawtext (freetype).

Install on a board (keep the stock test_pattern.ts) and play it, e.g.:
  scp -O tp.ts root@<board>:/boot/dvbt/test_pattern_1255_6m.ts
  POST /api/tx/start {"source": "file:/boot/dvbt/test_pattern_1255_6m.ts", "auto_key": false, ...}
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from fractions import Fraction

BITS = {"QPSK": 2, "16QAM": 4, "64QAM": 6}
FECS = ("1/2", "2/3", "3/4", "5/6", "7/8")
GIS = ("1/32", "1/16", "1/8", "1/4")


def filter_script_option(ffmpeg="ffmpeg"):
    """`-/filter_complex <file>` exists from FFmpeg 7; older releases (Ubuntu 22.04 / 24.04 packages) only have
    `-filter_complex_script`, which FFmpeg 7 deprecates. Pick by the installed version."""
    try:
        out = subprocess.run([ffmpeg, "-hide_banner", "-version"], capture_output=True, text=True, timeout=10).stdout
        m = re.search(r"ffmpeg version n?(\d+)\.", out)
        if (m and int(m.group(1)) >= 7) or re.search(r"ffmpeg version N-", out):   # N-...: a current git build
            return "-/filter_complex"
    except (OSError, subprocess.SubprocessError):
        pass
    return "-filter_complex_script"


def dvbt_rate(bw_mhz, modulation, fec, gi):
    """Useful bit rate of DVB-T 2K (EN 300 744): 1512 data carriers x bits x code rate x 188/204 per symbol,
    symbol = 2048 samples at 8/7 x BW MHz, plus the guard interval."""
    fs = Fraction(8, 7) * Fraction(bw_mhz) * 10 ** 6
    ts = Fraction(2048) / fs * (1 + Fraction(gi))
    return round(1512 * BITS[modulation] * Fraction(fec) * Fraction(188, 204) / ts)


def from_board(host):
    """The board's TX settings, through board_test's client (logs in with DVBT_USER / DVBT_PASSWORD when
    dashboard access control is on)."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import board_test as bt
    b = bt.Board(host)
    try:
        b.ensure_http_auth(os.environ.get("DVBT_USER"))
        code, st = b.http(8089, "/api/tx/status", timeout=6)
    finally:
        b.close()
    if code != 200:
        sys.exit(f"{host}: /api/tx/status HTTP {code} (access control on? set DVBT_USER / DVBT_PASSWORD)")
    return {"freq": st["freq_mhz"], "bw": st["bw_mhz"], "modulation": st["modulation"], "fec": st["fec_rate"],
            "gi": st["gi_str"], "port": st.get("rf_port", 1), "atten": st.get("atten_db"), "iq_gain": st.get("iq_gain_db"),
            "callsign": st.get("callsign") or "", "muxrate": st.get("muxrate_bps")}


def default_font(bold=False):
    for f in (["C:/Windows/Fonts/consolab.ttf"] if bold else []) + ["C:/Windows/Fonts/consola.ttf",
              "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf" if bold else "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
              "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", "/System/Library/Fonts/Menlo.ttc"]:
        if os.path.exists(f):
            return f
    sys.exit("no monospace font found: pass --font / --font-bold")


def esc(s):
    """Text / path for an ffmpeg filter-script value inside '...'."""
    return s.replace("\\", "\\\\").replace("'", "\\'").replace(":", "\\:").replace("%", "\\%")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--from-board", metavar="HOST", help="take the settings from the board's /api/tx/status")
    ap.add_argument("--freq", type=float, help="MHz (shown on screen)")
    ap.add_argument("--bw", type=float, choices=[1, 2, 3, 4, 5, 6, 7, 8])
    ap.add_argument("--modulation", choices=sorted(BITS))
    ap.add_argument("--fec", choices=FECS)
    ap.add_argument("--gi", choices=GIS)
    ap.add_argument("--port", type=int, choices=[1, 2], help="TX port (shown on screen)")
    ap.add_argument("--atten", type=float, help="TX attenuation dB (shown on screen)")
    ap.add_argument("--iq-gain", type=float, help="IQ gain dB (shown on screen)")
    ap.add_argument("--callsign", help="shown on screen and as the service name")
    ap.add_argument("--board-name", default="", help="e.g. Pluto+ (shown next to the TX port)")
    ap.add_argument("--label", default="DVB-T TEST PATTERN", help="bottom line")
    ap.add_argument("--muxrate", type=int, help="bit/s; default: computed from bw / modulation / fec / gi")
    ap.add_argument("--seconds", type=int, default=60, help="loop length")
    ap.add_argument("--size", default="1280x720")
    ap.add_argument("--video-kbps", type=int, help="default: about 66 %% of the mux rate")
    ap.add_argument("--audio-kbps", type=int, default=128)
    ap.add_argument("--font"), ap.add_argument("--font-bold")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()

    s = {"freq": None, "bw": 2, "modulation": "QPSK", "fec": "2/3", "gi": "1/32", "port": None, "atten": None,
         "iq_gain": None, "callsign": "", "muxrate": None}
    if a.from_board:
        s.update({k: v for k, v in from_board(a.from_board).items() if v is not None})
    for k, v in (("freq", a.freq), ("bw", a.bw), ("modulation", a.modulation), ("fec", a.fec), ("gi", a.gi), ("port", a.port),
                 ("atten", a.atten), ("iq_gain", a.iq_gain), ("callsign", a.callsign), ("muxrate", a.muxrate)):
        if v is not None:
            s[k] = v
    calc = dvbt_rate(s["bw"], s["modulation"], s["fec"], s["gi"])
    mux = a.muxrate or calc
    overridden = any(v is not None for v in (a.bw, a.modulation, a.fec, a.gi))
    if s["muxrate"] and not a.muxrate and not overridden and abs(s["muxrate"] - calc) > 2:
        print(f"note: the board reports {s['muxrate']} bit/s, the formula gives {calc}: using the board's", file=sys.stderr)
        mux = s["muxrate"]
    vk = a.video_kbps or max(300, int(mux * 0.66 / 1000) - a.audio_kbps)
    if (vk + a.audio_kbps) * 1000 > mux * 0.85:
        sys.exit(f"video {vk} + audio {a.audio_kbps} kbit/s does not fit a {mux} bit/s mux")

    bw = f"{s['bw']:g}"
    line1 = "   ".join(x for x in (s["callsign"], f"{s['freq']:.3f} MHz" if s["freq"] else "", f"DVB-T {bw} MHz") if x)
    tx = "   ".join(x for x in (f"{a.board_name} TX{s['port']}".strip() if s["port"] else a.board_name,
                                f"{s['atten']:g} dB" if s["atten"] is not None else "",
                                f"IQ {s['iq_gain']:+g} dB" if s["iq_gain"] is not None else "") if x)
    line2 = f"2K   {s['modulation']}   FEC {s['fec']}   GI {s['gi']}   {mux / 1e6:.3f} Mbit/s" + (f"   |   {tx}" if tx else "")
    w, h = (int(x) for x in a.size.split("x"))
    font, bold = esc(a.font or default_font()), esc(a.font_bold or default_font(True))
    k = h / 720
    filt = ",\n".join([
        f"smptehdbars=size={a.size}:rate=30000/1001",
        f"drawbox=x=0:y=0:w={w}:h={int(96 * k)}:color=black@0.72:t=fill",
        f"drawbox=x=0:y={int(636 * k)}:w={w}:h={h - int(636 * k)}:color=black@0.72:t=fill",
        f"drawbox=x='mod(t*{int(240 * k)}\\,{w - int(40 * k)})':y={int(560 * k)}:w={int(40 * k)}:h={int(40 * k)}:color=white:t=fill",
        f"drawtext=fontfile='{bold}':fontsize={int(36 * k)}:fontcolor=white:x={int(24 * k)}:y={int(12 * k)}:text='{esc(line1)}'",
        f"drawtext=fontfile='{font}':fontsize={int(24 * k)}:fontcolor=yellow:x={int(24 * k)}:y={int(58 * k)}:text='{esc(line2)}'",
        f"drawtext=fontfile='{font}':fontsize={int(26 * k)}:fontcolor=0x33ff33:x={int(24 * k)}:y={int(652 * k)}"
        f":text='{esc(f'{a.label}   {a.size} 29.97p H.264')}'",
        f"drawtext=fontfile='{bold}':fontsize={int(30 * k)}:fontcolor=white:x={int(24 * k)}:y={int(684 * k)}:text='%{{pts\\:hms}}   frame %{{n}}'",
    ])
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False, encoding="utf-8") as f:
        f.write(filt)
        script = f.name
    name = f"{s['callsign']} {s['freq']:g} TEST".strip() if s["freq"] else f"{s['callsign']} TEST".strip()
    cmd = ["ffmpeg", "-hide_banner", "-v", "error", "-y", "-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=48000",
           filter_script_option(), script, "-t", str(a.seconds),
           "-c:v", "libx264", "-profile:v", "baseline", "-level", "4.0", "-preset", "medium", "-pix_fmt", "yuv420p",
           "-g", "30", "-keyint_min", "30", "-sc_threshold", "0", "-b:v", f"{vk}k", "-minrate", f"{vk}k", "-maxrate", f"{vk}k",
           "-bufsize", f"{vk // 2}k", "-x264-params", "nal-hrd=cbr:force-cfr=1",
           "-c:a", "mp2", "-b:a", f"{a.audio_kbps}k", "-ac", "2",
           "-f", "mpegts", "-muxrate", str(mux), "-pcr_period", "20", "-mpegts_service_id", "435",
           "-mpegts_pmt_start_pid", "0x640", "-mpegts_start_pid", "0x641",
           "-metadata", f"service_name={name}", "-metadata", f"service_provider={s['callsign'] or 'TEZUKA'}", a.out]
    try:
        subprocess.run(cmd, check=True)
    finally:
        os.unlink(script)
    size = os.path.getsize(a.out)
    print(f"{a.out}: {size} bytes, {a.seconds} s at {mux} bit/s mux (file rate {size * 8 / a.seconds:.0f} bit/s), "
          f"video {vk} kbit/s, audio {a.audio_kbps} kbit/s")
    print(f"  on screen: {line1}  |  {line2}")


if __name__ == "__main__":
    main()
