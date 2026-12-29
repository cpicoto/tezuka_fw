#!/usr/bin/env python3
"""Look into a recorded transport stream: is there sound and picture, in time, and the right tone?

  python3 ts_check.py <file.ts> [--tone 1000] [--no-video] [--seconds 20]

Prints one line of findings and "PASS" or "FAIL" with the reasons. air_bench.py uses it for each mode.
Checked: continuity counters, PES headers of sound and picture, how far their PTS are ahead of the PCR,
the test tone in every quarter of a second but the first and the last, and that pictures decode from start to end. Needs python3 and ffmpeg."""
import argparse
import array
import math
import subprocess
import sys

VIDEO, AUDIO = (0x01, 0x02, 0x1B, 0x24), (0x03, 0x04, 0x0F, 0x11, 0x81)
RATE, PART = 16000, 4000        # sound is looked at in parts of a quarter of a second
KEY_S = 2.5                     # the pictures may start so much later than the stream, or end earlier


def _sections(payload):
    """The first section of a packet that starts one, b"" if it is not whole."""
    s = payload[1 + payload[0]:]
    n = ((s[1] & 15) << 8 | s[2]) + 3 if len(s) > 3 else 0
    return s[:n] if 0 < n <= len(s) else b""


def _pts(pes):
    """PTS of a PES header in 90 kHz, None without one."""
    if len(pes) < 14 or pes[:3] != b"\0\0\1" or not pes[7] & 0x80:
        return None
    p = pes[9:14]
    return (p[0] >> 1 & 7) << 30 | p[1] << 22 | (p[2] >> 1) << 15 | p[3] << 7 | p[4] >> 1


def parse(data):
    """What is in the packets of the first program."""
    r = {"packets": 0, "cc_gaps": 0, "marked_bad": 0, "video_pes": 0, "audio_pes": 0, "lead_ms": {}, "pcr_gap_ms": None}
    start = 0
    while start + 376 < len(data) and not data[start] == data[start + 188] == data[start + 376] == 0x47:
        start += 1
    pmt_pid = pcr_pid = None
    kind, cc, pcrs, pts = {}, {}, [], []
    n = 0
    for o in range(start, len(data) - 187, 188):
        p = data[o:o + 188]
        n += 1
        if p[0] != 0x47:
            r["marked_bad"] += 1
            continue
        pid, afc = (p[1] & 31) << 8 | p[2], p[3] >> 4 & 3
        if p[1] & 0x80:
            r["marked_bad"] += 1
            continue
        if pid == 8191:
            continue
        at, jump = 4, False
        if afc & 2:
            at = 5 + p[4]
            if p[4]:
                jump = bool(p[5] & 0x80)
                if p[5] & 0x10 and pid == pcr_pid:
                    pcrs.append((n, (p[6] << 25 | p[7] << 17 | p[8] << 9 | p[9] << 1 | p[10] >> 7), jump))
        if not afc & 1 or at >= 188:
            continue
        # a packet may be sent twice, with the same counter and the same payload; the same counter with another
        # payload, or a third time, means that packets are missing
        c, was = p[3] & 15, cc.get(pid)
        twice = was is not None and c == was[0] and p[at:] == was[1] and not was[2]
        if was and not jump and not twice and c != (was[0] + 1) % 16:
            r["cc_gaps"] += 1
        cc[pid] = (c, p[at:], twice)
        if twice:
            continue
        if not p[1] & 0x40:
            continue
        body = p[at:]
        if pid == 0:
            s = _sections(body)
            for i in range(8, len(s) - 7, 4):
                if s[i] << 8 | s[i + 1]:
                    pmt_pid = (s[i + 2] & 31) << 8 | s[i + 3]
                    break
        elif pid == pmt_pid:
            s = _sections(body)
            if len(s) > 16:
                pcr_pid = (s[8] & 31) << 8 | s[9]
                i = 12 + ((s[10] & 15) << 8 | s[11])
                while i + 5 <= len(s) - 4:
                    kind[(s[i + 1] & 31) << 8 | s[i + 2]] = "video" if s[i] in VIDEO else "audio" if s[i] in AUDIO else "other"
                    i += 5 + ((s[i + 3] & 15) << 8 | s[i + 4])
        elif kind.get(pid) in ("video", "audio") and body[:3] == b"\0\0\1":
            r[kind[pid] + "_pes"] += 1
            t = _pts(body)
            if t is not None:
                pts.append((n, kind[pid], t))
    r["packets"] = n
    # the PCR at a packet between two others, by its place: this is a constant rate stream
    k, lead = 0, {}
    for at, what, t in pts:
        while k + 1 < len(pcrs) and pcrs[k + 1][0] <= at:
            k += 1
        if k + 1 >= len(pcrs) or pcrs[k][0] > at or pcrs[k + 1][2]:
            continue
        (n0, t0, _), (n1, t1, _) = pcrs[k], pcrs[k + 1]
        now = t0 + ((t1 - t0) % (1 << 33)) * (at - n0) / (n1 - n0)
        d = (t - now + (1 << 32)) % (1 << 33) - (1 << 32)
        lead.setdefault(what, []).append(d / 90.0)
    r["lead_ms"] = {w: [round(min(v)), round(max(v))] for w, v in lead.items()}
    if len(pcrs) > 1:
        gaps = [(b[1] - a[1]) % (1 << 33) for a, b in zip(pcrs, pcrs[1:]) if not b[2]]
        r["pcr_gap_ms"] = round(max(gaps) / 90.0) if gaps else None
        r["seconds"] = round(((pcrs[-1][1] - pcrs[0][1]) % (1 << 33)) / 90000.0, 1)
    return r


def tone_parts(pcm, tone):
    """For each part, whether it has the tone: the tone holds more than half of the power then."""
    w = 2 * math.pi * tone / RATE
    c = 2 * math.cos(w)
    good = []
    for i in range(0, len(pcm) - PART + 1, PART):
        a = b = e = 0.0
        for x in pcm[i:i + PART]:
            a, b = x + c * a - b, a
            e += x * x
        good.append(e / PART > 100.0 and 2.0 * (a * a + b * b - c * a * b) / (PART * e) > 0.5)
    return good


def picture_times(out):
    """Times in seconds of the decoded pictures, from the lines of ffmpeg's framecrc."""
    tb, t = 0.0, []
    for x in out.splitlines():
        if x.startswith("#tb 0:"):
            n, d = x.split(":")[1].split("/")
            tb = float(n) / float(d)
        elif x and x[0] != "#":
            t.append(int(x.split(",")[2]) * tb)
    return sorted(t)


def check(path, tone=1000, video=True, seconds=0.0, ffmpeg="ffmpeg"):
    """(True or False, findings). seconds: the least length of sound that is expected."""
    with open(path, "rb") as f:
        r = parse(f.read())
    run = lambda *x: subprocess.run([ffmpeg, "-hide_banner", "-v", "error", "-i", path] + list(x), stdin=subprocess.DEVNULL,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
    pcm = array.array("h")
    raw = run("-map", "0:a:0", "-f", "s16le", "-ac", "1", "-ar", str(RATE), "-").stdout
    pcm.frombytes(raw[:len(raw) & ~1])
    if sys.byteorder == "big":
        pcm.byteswap()
    r["sound_s"] = round(len(pcm) / RATE, 1)
    good = tone_parts(pcm, tone)
    r["tone_hz"], r["tone_parts"], r["parts"] = tone, sum(good), len(good)
    why = []
    if r["cc_gaps"] or r["marked_bad"]:
        why.append("%d gaps, %d bad packets" % (r["cc_gaps"], r["marked_bad"]))
    if not r["audio_pes"]:
        why.append("no sound")
    # the first and the last part may be cut, and a decoder starts with silence
    elif not all(good[1:-1]) or not any(good):
        why.append("the %d Hz tone in %d of %d parts" % (tone, r["tone_parts"], r["parts"]))
    if r["sound_s"] < seconds:
        why.append("%.1f s of sound, %.1f expected" % (r["sound_s"], seconds))
    for w, (lo, _) in r["lead_ms"].items():
        if lo <= 0:
            why.append("%s up to %d ms late" % (w, -lo))
    for w in ("audio", "video") if video else ("audio",):
        if w not in r["lead_ms"]:
            why.append("no %s PTS to compare with the PCR" % w)
    if video:
        t = picture_times(run("-map", "0:v:0", "-f", "framecrc", "-").stdout.decode("ascii", "replace"))
        r["pictures"] = len(t)
        if not r["video_pes"] or not t:
            why.append("no picture")
        else:
            # a decoder waits for a key picture; from there on to the end
            r["picture_s"] = round(t[-1] - t[0], 1)
            r["picture_gap_s"] = round(max([b - a for a, b in zip(t, t[1:])] or [0.0]), 2)
            # the PCR is often in the packets of the picture and stops with it: the sound tells the length too
            whole = max(r.get("seconds") or 0.0, r["sound_s"])
            if r["picture_s"] < whole - KEY_S:
                why.append("pictures for %.1f of %.1f s" % (r["picture_s"], whole))
            if r["picture_gap_s"] > 0.5:
                why.append("%.2f s without a picture" % r["picture_gap_s"])
    r["why"] = "; ".join(why)
    return not why, r


def text(r):
    s = "%s s, %d packets, %d gaps, tone in %d of %d parts" % (r.get("seconds"), r["packets"], r["cc_gaps"], r["tone_parts"], r["parts"])
    if "pictures" in r:
        s += ", %d pictures" % r["pictures"]
    for w, v in sorted(r["lead_ms"].items()):
        s += ", %s %d to %d ms ahead" % (w, v[0], v[1])
    return s + ("; " + r["why"] if r["why"] else "")


def main():
    ap = argparse.ArgumentParser(description="Sound, picture and timing of a recorded transport stream")
    ap.add_argument("file")
    ap.add_argument("--tone", type=int, default=1000)
    ap.add_argument("--no-video", action="store_true", help="the program has sound only")
    ap.add_argument("--seconds", type=float, default=0.0, help="least length of sound expected")
    ap.add_argument("--ffmpeg", default="ffmpeg")
    a = ap.parse_args()
    ok, r = check(a.file, a.tone, not a.no_video, a.seconds, a.ffmpeg)
    print("PASS" if ok else "FAIL", text(r))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
