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

H.265 (the board passes it through, it does not encode; needs ffmpeg with libx265):

  python3 tools/make_testcards.py --call AD7NP --board "PlutoSky R2" --out cards/ --codec hevc
  python3 tools/make_testcards.py --call AD7NP --board "PlutoSky R2" --out cards/ --codec hevc --muxrate 1000000 --aux

--codec hevc makes the same three cards as H.265 Main (8 bit), same PIDs, program and rates, PMT stream
type 0x24, named test_pattern_hevc.ts, test_smpte_hevc.ts, test_motion_hevc.ts so they sit next to the
H.264 ones in /boot/dvbt (the TX daemon plays any /boot/dvbt/test_*.ts: source "file:/boot/dvbt/<name>").
--muxrate makes cards for another channel rate (for example 1000000 for a 1.0 Mbit/s mode); the name gets
the rate, as in test_pattern_hevc_1000k.ts. The TX daemon takes the largest of these versions by itself when
the card that was chosen does not fit the channel: --muxrate 1000000 is for DVB-T2 at 1.7 MHz QPSK 2/3 and
--muxrate 500000 for every 1 MHz mode. --aux also makes the repeater's aux card (aux_testcard.ts for
H.264, to the recipe in doc/dvbt_repeater_dev.md; aux_testcard_hevc.ts for H.265), which is not installed
by --install: copy it to /boot/dvbt/aux_testcard.ts on the board to use it.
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
STREAM_TYPE = {"h264": 0x1B, "hevc": 0x24}


def card_file(card, codec, muxrate):
    """File name of a card: the H.264 cards at the default rate keep the names the daemon and pages know"""
    name = card + ("_hevc" if codec == "hevc" else "")
    if muxrate != MUXRATE:
        name += f"_{muxrate // 1000}k"
    return name + ".ts"


def video_args(codec, muxrate):
    """Encoder arguments: constant bit rate, an IDR every 30 frames, no B-frames, one reference"""
    if codec == "h264" and muxrate == MUXRATE:        # the cards that shipped: unchanged
        return ["-c:v", "libx264", "-profile:v", "baseline", "-level", "3.1", "-preset", "medium", "-pix_fmt", "yuv420p",
                "-bf", "0", "-g", "30", "-b:v", "1450k", "-minrate", "1450k", "-maxrate", "1450k", "-bufsize", "1450k",
                "-x264-params", "nal-hrd=cbr:force-cfr=1:keyint=30:min-keyint=30:scenecut=0:ref=1"]
    # video gets the share of the channel it has at 2.01 Mbit/s (1450 of 2010 kbit/s); the rest is the
    # audio (64 kbit/s), the PES / TS headers, the tables and some null padding
    # small cards: the audio, the tables and the PCRs need about 130 kbit/s whatever the rate
    vk = max(100, int(round(min(muxrate * 1450.0 / MUXRATE, 0.92 * muxrate / 1000.0 - 130.0) / 10.0)) * 10)     # kbit/s
    if codec == "h264":
        return ["-c:v", "libx264", "-profile:v", "baseline", "-level", "3.1", "-preset", "medium", "-pix_fmt", "yuv420p",
                "-bf", "0", "-g", "30", "-b:v", f"{vk}k", "-minrate", f"{vk}k", "-maxrate", f"{vk}k", "-bufsize", f"{vk}k",
                "-x264-params", "nal-hrd=cbr:force-cfr=1:keyint=30:min-keyint=30:scenecut=0:ref=1"]
    # H.265 Main, 8 bit, level 3.1 (720p30): parameter sets with every IDR and an access unit delimiter in
    # front of every picture, as a receiver that tunes in mid-stream needs
    return ["-c:v", "libx265", "-profile:v", "main", "-preset", "medium", "-pix_fmt", "yuv420p",
            "-bf", "0", "-g", "30", "-b:v", f"{vk}k", "-maxrate", f"{vk}k", "-bufsize", f"{vk}k",
            "-x265-params", (f"log-level=error:level-idc=3.1:keyint=30:min-keyint=30:scenecut=0:bframes=0:ref=1:"
                             f"open-gop=0:repeat-headers=1:aud=1:hrd=1:vbv-maxrate={vk}:vbv-bufsize={vk}")]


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


def have_encoder(name):
    r = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True, text=True)
    return any(len(ln.split()) > 1 and ln.split()[1] == name for ln in r.stdout.splitlines())


def make(card, call, board, out, codec="h264", muxrate=MUXRATE):
    font = font_arg()
    svc = f"{call} {board}"[:32]
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
           "-f", "lavfi", "-i", graph(card, call, board, font),
           "-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=48000",
           "-frames:v", str(FRAMES), "-t", "10.01"] + video_args(codec, muxrate) + [
           "-c:a", "mp2", "-b:a", "64k", "-ar", "48000", "-ac", "2",
           "-f", "mpegts", "-muxrate", str(muxrate), "-pcr_period", "40", "-pat_period", "0.1",
           "-mpegts_service_id", "435", "-mpegts_pmt_start_pid", "1600", "-mpegts_start_pid", "1601",
           "-metadata", f"service_name={svc}", "-metadata", f"service_provider={call}", out]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"ffmpeg failed for {card}: {r.stderr.strip()[-400:]}")


def make_aux(out, codec):
    """The repeater's aux card (doc/dvbt_repeater_dev.md, "Test card asset"): 720x480 colour bars, 120 frames,
    an IDR every 60, no audio, 200 kbit/s TS, program 1, PMT 0x100, video 0x101"""
    if codec == "hevc":
        venc = ["-c:v", "libx265", "-profile:v", "main", "-preset", "veryslow", "-pix_fmt", "yuv420p",
                "-b:v", "60k", "-maxrate", "60k", "-bufsize", "240k",
                "-x265-params", ("log-level=error:level-idc=3.0:keyint=60:min-keyint=60:scenecut=0:bframes=0:open-gop=0:"
                                 "repeat-headers=1:aud=1:hrd=1:vbv-maxrate=60:vbv-bufsize=240")]
    else:
        venc = ["-c:v", "libx264", "-preset", "veryslow", "-tune", "stillimage", "-profile:v", "main", "-level:v", "3.0",
                "-pix_fmt", "yuv420p",
                "-x264-params", "keyint=60:min-keyint=60:scenecut=0:bframes=0:nal-hrd=cbr:force-cfr=1",
                "-b:v", "60k", "-maxrate", "60k", "-bufsize", "240k"]
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
           "-f", "lavfi", "-i", f"smptebars=size=720x480:rate={FPS}", "-frames:v", "120", "-an"] + venc + [
           "-f", "mpegts", "-muxrate", "200k", "-pcr_period", "30", "-muxdelay", "0.5",
           "-mpegts_service_id", "1", "-mpegts_pmt_start_pid", "0x100", "-mpegts_start_pid", "0x101",
           "-metadata", "service_name=AUX TEST", "-metadata", "service_provider=TEZUKA", out]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"ffmpeg failed for the aux card: {r.stderr.strip()[-400:]}")


def pmt_video_type(d, pmt_pid, video_pid):
    """stream_type of video_pid in the first PMT on pmt_pid (a PMT that fits one packet), or None"""
    for k in range(len(d) // 188):
        p = d[188 * k:188 * k + 188]
        if (((p[1] & 0x1F) << 8) | p[2]) != pmt_pid or not (p[1] & 0x40) or not (p[3] & 0x10):
            continue
        o = 4 + ((1 + p[4]) if (p[3] & 0x20) else 0)
        sec = p[o + 1 + p[o]:]
        if len(sec) < 12 or sec[0] != 0x02:
            continue
        end = min(len(sec), 3 + (((sec[1] & 0x0F) << 8) | sec[2]) - 4)
        i = 12 + (((sec[10] & 0x0F) << 8) | sec[11])
        while i + 5 <= end:
            if (((sec[i + 1] & 0x1F) << 8) | sec[i + 2]) == video_pid:
                return sec[i]
            i += 5 + (((sec[i + 3] & 0x0F) << 8) | sec[i + 4])
        return None
    return None


def check(path, codec=None, need=(0x0, 0x11, 0x640, 0x641, 0x642), pmt_pid=0x640, video_pid=0x641):
    """Same structure as the shipped cards: 188-byte aligned, PIDs, constant rate, decodes clean; with
    codec, also the video stream type the PMT announces (0x1B H.264, 0x24 H.265)"""
    d = open(path, "rb").read()
    if len(d) % 188 or any(d[i] != 0x47 for i in range(0, len(d), 188)):
        return "not 188-byte aligned"
    pids = {}
    for k in range(len(d) // 188):
        pid = ((d[188 * k + 1] & 0x1F) << 8) | d[188 * k + 2]
        pids[pid] = pids.get(pid, 0) + 1
    need = set(need)
    if not need <= set(pids):
        return f"missing PIDs {sorted(need - set(pids))}"
    if codec:
        st = pmt_video_type(d, pmt_pid, video_pid)
        if st != STREAM_TYPE[codec]:
            return f"PMT video stream type {st if st is None else hex(st)}, expected {hex(STREAM_TYPE[codec])}"
    r = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-f", "null", "-"], capture_output=True, text=True)
    if r.stderr.strip():
        return "decode errors: " + r.stderr.strip()[:200]
    return None


def install(host, out, files=None):
    files = files or [f"{c}.ts" for c in CARDS]
    state = ssh(host, "devmem 0x43C40000").strip()
    if state != "0x00000000":
        sys.exit(f"{host}: the TX core is not off ({state}): not installing")
    back = os.path.join(out, f"backup-{host}")
    os.makedirs(back, exist_ok=True)
    for fn in files:
        bp = os.path.join(back, fn)
        ssh(host, f"cat /boot/dvbt/{fn}", binary_out=bp)
        if os.path.exists(bp) and os.path.getsize(bp) == 0:   # a card the board did not have yet
            os.remove(bp)
    print(f"old cards saved in {back}")
    for fn in files:
        src = os.path.join(out, fn)
        md5 = hashlib.md5(open(src, "rb").read()).hexdigest()
        rc = ssh(host, f"cat > /boot/dvbt/{fn}.new", binary_in=src, timeout=120)
        got = ssh(host, f"md5sum /boot/dvbt/{fn}.new").split()[0] if rc == 0 else ""
        if got != md5:
            ssh(host, f"rm -f /boot/dvbt/{fn}.new")
            sys.exit(f"{host}: checksum mismatch on {fn} (card not replaced)")
        ssh(host, f"mv /boot/dvbt/{fn}.new /boot/dvbt/{fn} && sync")
        print(f"installed {fn}  {md5}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host")
    ap.add_argument("--call")
    ap.add_argument("--board")
    ap.add_argument("--out", required=True)
    ap.add_argument("--install", action="store_true")
    ap.add_argument("--install-only", action="store_true",
                    help="skip making the cards and install the ones already in --out (after you have looked at them)")
    ap.add_argument("--codec", choices=("h264", "hevc"), default="h264",
                    help="video codec of the cards (default h264); hevc needs ffmpeg with libx265")
    ap.add_argument("--muxrate", type=int, default=MUXRATE,
                    help=f"TS bit rate of the cards in bit/s (default {MUXRATE}, the 2 MHz QPSK 2/3 channel rate)")
    ap.add_argument("--aux", action="store_true", help="also make the repeater's aux card (not installed by --install)")
    a = ap.parse_args()
    if a.muxrate < 300000 or a.muxrate > 32000000:
        sys.exit("--muxrate: 300000 to 32000000 bit/s")
    files = [card_file(c, a.codec, a.muxrate) for c in CARDS]
    if a.install_only:
        if not a.host:
            sys.exit("--install-only needs --host")
        for fn in files:
            p = os.path.join(a.out, fn)
            bad = check(p, a.codec) if os.path.exists(p) else "missing"
            if bad:
                sys.exit(f"{p}: {bad}")
        install(a.host, a.out, files)
        return
    enc = "libx265" if a.codec == "hevc" else "libx264"
    if not have_encoder(enc):
        sys.exit(f"this ffmpeg has no {enc} encoder: --codec {a.codec} needs it")
    call, board = a.call, a.board
    if a.host and not (call and board):
        c2, b2 = board_identity(a.host)
        call, board = call or c2, board or b2
    if not call or not board:
        sys.exit("give --host, or --call and --board")
    os.makedirs(a.out, exist_ok=True)
    for c, fn in zip(CARDS, files):
        p = os.path.join(a.out, fn)
        make(c, call, board, p, a.codec, a.muxrate)
        bad = check(p, a.codec)
        print(f"{fn}  {os.path.getsize(p)} bytes  {call} / {board}" + (f"  PROBLEM: {bad}" if bad else "  ok"))
        if bad:
            sys.exit(1)
    if a.aux:
        fn = "aux_testcard_hevc.ts" if a.codec == "hevc" else "aux_testcard.ts"
        p = os.path.join(a.out, fn)
        make_aux(p, a.codec)
        bad = check(p, a.codec, need=(0x0, 0x100, 0x101), pmt_pid=0x100, video_pid=0x101)
        print(f"{fn}  {os.path.getsize(p)} bytes" + (f"  PROBLEM: {bad}" if bad else "  ok"))
        if bad:
            sys.exit(1)
    if a.install:
        if not a.host:
            sys.exit("--install needs --host")
        install(a.host, a.out, files)


if __name__ == "__main__":
    main()
