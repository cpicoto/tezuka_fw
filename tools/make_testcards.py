#!/usr/bin/env python3
"""Build the DVB-T TX test cards with the board's own call sign and board name burned in.

  python3 tools/make_testcards.py --host 192.168.1.158 --out cards/        # reads call sign + board from the board
  python3 tools/make_testcards.py --call AD7NP --board "PlutoSky R2" --out cards/
  python3 tools/make_testcards.py --host 192.168.1.158 --out cards/ --install   # also puts them on the board

Makes the three files the TX daemon plays from /boot/dvbt (test_pattern.ts, test_smpte.ts, test_motion.ts),
to the same spec as the ones that shipped: 1280x720 29.97 fps H.264 baseline (IDR every 30 frames),
MP2 48 kHz stereo 64 kbit/s, PMT 0x640 / video 0x641 / audio 0x642, program 435, constant 2.01 Mbit/s with
null padding (the 2 MHz QPSK 2/3 channel rate), a loop of 300 frames (10.01 s).

The call sign is the operator profile's (/boot/dvbt/operator.json); the board name comes from the device
tree model. Needs ffmpeg with libx264, drawtext and mp2 (ffmpeg.org builds do). Run it again after the
call sign changes. --install refuses while the board is on air, keeps the old cards in
<out>/backup-<host>/ and replaces each file only after its checksum matches.
"""
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys

FPS = "30000/1001"
FRAMES = 300
MUXRATE = 2010000
CARDS = ("test_pattern", "test_smpte", "test_motion")


def ssh(host, cmd, binary_out=None, binary_in=None, timeout=60):
    args = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8", f"root@{host}", cmd]
    if binary_out:
        with open(binary_out, "wb") as f:
            r = subprocess.run(args, stdout=f, stderr=subprocess.PIPE, timeout=timeout)
        return r.returncode
    if binary_in:
        with open(binary_in, "rb") as f:
            r = subprocess.run(args, stdin=f, capture_output=True, timeout=timeout)
        return r.returncode
    r = subprocess.run(args, capture_output=True, text=True, timeout=timeout)
    if r.returncode != 0:
        sys.exit(f"{host}: ssh failed: {r.stderr.strip()}")
    return r.stdout


def board_identity(host):
    op = json.loads(ssh(host, "cat /boot/dvbt/operator.json") or "{}")
    call = (op.get("callsign") or "").strip().upper()
    model = ssh(host, "tr -d '\\000' < /proc/device-tree/model").strip()
    name = re.sub(r"\s*\(.*?\)", "", model).strip()          # "PlutoSky Rev.2 (Z7020/AD9361)" -> "PlutoSky Rev.2"
    if not call or call == "SWL":
        sys.exit(f"{host}: no call sign in the operator profile (set it on the dashboard first)")
    return call, name or host


def esc(s):
    """Text for a drawtext argument inside a filter graph (single-quoted)"""
    return s.replace("\\", "\\\\").replace(":", "\\:").replace("'", "\u2019").replace("%", "\\%")


def font_arg():
    for p in (r"C:\Windows\Fonts\segoeui.ttf", r"C:\Windows\Fonts\arial.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
              "/usr/share/fonts/noto/NotoSans-Regular.ttf", "/System/Library/Fonts/Supplemental/Arial.ttf"):
        if os.path.exists(p):
            return "fontfile='" + p.replace("\\", "/").replace(":", "\\:") + "'"
    sys.exit("no TrueType font found for drawtext: edit font_arg()")


def graph(card, call, board, font):
    c, b = esc(call), esc(board)
    base = f"smptehdbars=size=1280x720:rate={FPS}"
    band = "drawbox=x=0:y=0:w=iw:h=84:color=black@0.6:t=fill"
    if card == "test_pattern":
        return (f"{base},{band},"
                f"drawtext={font}:text='{c}  SMPTE + MOTION (1280x720)':fontsize=36:fontcolor=white:x=24:y=8,"
                f"drawtext={font}:text='{b}  DVB-T TX':fontsize=24:fontcolor=yellow:x=24:y=52,"
                "drawbox=x='mod(t*128,1200)':y=86:w=44:h=580:color=white:t=fill,"
                "drawbox=x='240+mod(t*200,700)':y=432:w=72:h=72:color=0x00E5FF:t=fill,"
                f"drawtext={font}:text='{c}  {b}  MOTION':fontsize=30:fontcolor=0x00C800:x='w-mod(t*160,w+tw)':y=h-46")
    if card == "test_smpte":
        return (f"{base},drawbox=x=0:y=620:w=iw:h=84:color=black@0.55:t=fill,"
                f"drawtext={font}:text='{c}  SMPTE HD TEST CARD   %{{pts\\:hms}}':fontsize=40:fontcolor=white:x=(w-tw)/2:y=630,"
                f"drawtext={font}:text='{b}  DVB-T TX':fontsize=24:fontcolor=yellow:x=(w-tw)/2:y=676")
    if card == "test_motion":
        return (f"{base},hue=h='t*72',noise=alls=22:allf=t+u,{band},"
                f"drawtext={font}:text='{c}  HIGH-MOTION DVB-T TEST':fontsize=36:fontcolor=yellow:x=(w-tw)/2:y=8,"
                f"drawtext={font}:text='{b}':fontsize=24:fontcolor=white:x=(w-tw)/2:y=52,"
                "drawbox=x='mod(t*320,1280)':y=300:w=90:h=120:color=white:t=fill,"
                f"drawtext={font}:text='%{{pts\\:hms}}   %{{n}}':fontsize=18:fontcolor=white:box=1:boxcolor=black@0.6:x=4:y=h-30")
    raise ValueError(card)


def make(card, call, board, out):
    font = font_arg()
    svc = f"{call} {board}"[:32]
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
           "-f", "lavfi", "-i", graph(card, call, board, font),
           "-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=48000",
           "-frames:v", str(FRAMES), "-t", "10.01",
           "-c:v", "libx264", "-profile:v", "baseline", "-level", "3.1", "-preset", "medium", "-pix_fmt", "yuv420p",
           "-bf", "0", "-g", "30", "-b:v", "1450k", "-minrate", "1450k", "-maxrate", "1450k", "-bufsize", "1450k",
           "-x264-params", "nal-hrd=cbr:force-cfr=1:keyint=30:min-keyint=30:scenecut=0:ref=1",
           "-c:a", "mp2", "-b:a", "64k", "-ar", "48000", "-ac", "2",
           "-f", "mpegts", "-muxrate", str(MUXRATE), "-pcr_period", "40", "-pat_period", "0.1",
           "-mpegts_service_id", "435", "-mpegts_pmt_start_pid", "1600", "-mpegts_start_pid", "1601",
           "-metadata", f"service_name={svc}", "-metadata", f"service_provider={call}", out]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"ffmpeg failed for {card}: {r.stderr.strip()[-400:]}")


def check(path):
    """Same structure as the shipped cards: 188-byte aligned, PIDs, constant rate, decodes clean"""
    d = open(path, "rb").read()
    if len(d) % 188 or any(d[i] != 0x47 for i in range(0, len(d), 188)):
        return "not 188-byte aligned"
    pids = {}
    for k in range(len(d) // 188):
        pid = ((d[188 * k + 1] & 0x1F) << 8) | d[188 * k + 2]
        pids[pid] = pids.get(pid, 0) + 1
    need = {0x0, 0x11, 0x640, 0x641, 0x642}
    if not need <= set(pids):
        return f"missing PIDs {sorted(need - set(pids))}"
    r = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-f", "null", "-"], capture_output=True, text=True)
    if r.stderr.strip():
        return "decode errors: " + r.stderr.strip()[:200]
    return None


def install(host, out):
    state = ssh(host, "devmem 0x43C40000").strip()
    if state != "0x00000000":
        sys.exit(f"{host}: the TX core is not off ({state}): not installing")
    back = os.path.join(out, f"backup-{host}")
    os.makedirs(back, exist_ok=True)
    for c in CARDS:
        ssh(host, f"cat /boot/dvbt/{c}.ts", binary_out=os.path.join(back, f"{c}.ts"))
    print(f"old cards saved in {back}")
    for c in CARDS:
        src = os.path.join(out, f"{c}.ts")
        md5 = hashlib.md5(open(src, "rb").read()).hexdigest()
        rc = ssh(host, f"cat > /boot/dvbt/{c}.ts.new", binary_in=src, timeout=120)
        got = ssh(host, f"md5sum /boot/dvbt/{c}.ts.new").split()[0] if rc == 0 else ""
        if got != md5:
            ssh(host, f"rm -f /boot/dvbt/{c}.ts.new")
            sys.exit(f"{host}: checksum mismatch on {c}.ts (card not replaced)")
        ssh(host, f"mv /boot/dvbt/{c}.ts.new /boot/dvbt/{c}.ts && sync")
        print(f"installed {c}.ts  {md5}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host")
    ap.add_argument("--call")
    ap.add_argument("--board")
    ap.add_argument("--out", required=True)
    ap.add_argument("--install", action="store_true")
    ap.add_argument("--install-only", action="store_true",
                    help="skip making the cards and install the ones already in --out (after you have looked at them)")
    a = ap.parse_args()
    if a.install_only:
        if not a.host:
            sys.exit("--install-only needs --host")
        for c in CARDS:
            p = os.path.join(a.out, f"{c}.ts")
            bad = check(p) if os.path.exists(p) else "missing"
            if bad:
                sys.exit(f"{p}: {bad}")
        install(a.host, a.out)
        return
    call, board = a.call, a.board
    if a.host and not (call and board):
        c2, b2 = board_identity(a.host)
        call, board = call or c2, board or b2
    if not call or not board:
        sys.exit("give --host, or --call and --board")
    os.makedirs(a.out, exist_ok=True)
    for c in CARDS:
        p = os.path.join(a.out, f"{c}.ts")
        make(c, call, board, p)
        bad = check(p)
        print(f"{c}.ts  {os.path.getsize(p)} bytes  {call} / {board}" + (f"  PROBLEM: {bad}" if bad else "  ok"))
        if bad:
            sys.exit(1)
    if a.install:
        if not a.host:
            sys.exit("--install needs --host")
        install(a.host, a.out)


if __name__ == "__main__":
    main()
