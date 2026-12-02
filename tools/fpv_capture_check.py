#!/usr/bin/env python3
"""Picture stability and sound of an analog video receiver through a USB capture card (e.g. the RC832 FPV
receiver into "USB3 Video"), for the FM ATV cells of scripts/ci/matrix.py.

  python tools/fpv_capture_check.py --capture 30 --out cap.mkv [--video "USB3 Video"] [--audio "..."] --json r.json
  python tools/fpv_capture_check.py --file cap.mkv --json r.json

Per frame: no signal (the receiver's blue screen), and the picture's vertical position against the median
frame (cross-correlation of the row profile): a jump of >= 3 rows between consecutive frames is a sync slip.
Sound: share of the power at --tone Hz and its 2nd / 3rd harmonics (if the capture has audio).
"""
import argparse
import json
import os
import subprocess
import sys

import numpy as np

W, H = 160, 90


def capture(seconds, out, video, audio):
    src = f"video={video}" + (f":audio={audio}" if audio else "")
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-f", "dshow", "-rtbufsize", "500M", "-i", src,
           "-t", str(seconds), "-c:v", "libx264", "-preset", "veryfast", "-crf", "20"]
    cmd += ["-c:a", "pcm_s16le"] if audio else ["-an"]
    subprocess.run(cmd + [out], check=True)


def offset(p, q):
    best, bs = 0, -1e18
    pc, qc = p - p.mean(), q - q.mean()
    for s in range(-H // 2, H // 2):
        c = float(np.dot(np.roll(pc, s), qc))
        if c > bs:
            bs, best = c, s
    return best


def video_metrics(path):
    raw = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-vf", f"scale={W}:{H}", "-pix_fmt", "rgb24",
                          "-f", "rawvideo", "-"], capture_output=True, check=True).stdout
    fr = np.frombuffer(raw, np.uint8).reshape(-1, H, W, 3).astype(np.float32)
    n = len(fr)
    r, g, b = fr[..., 0].mean((1, 2)), fr[..., 1].mean((1, 2)), fr[..., 2].mean((1, 2))
    blue = (b > 100) & (r < 40) & (g < 40)
    dark = fr.mean(axis=(1, 2, 3)) < 8                              # no video at all
    nosig = blue | dark
    prof = fr.mean(axis=3).mean(axis=2)
    good = np.where(~nosig)[0]
    ref = np.median(prof[good], axis=0) if len(good) else prof[0]
    off = np.array([offset(prof[i], ref) if not nosig[i] else 0 for i in range(n)])
    pic = ~nosig
    jumps = [i for i in range(1, n) if pic[i] and pic[i - 1] and abs(off[i] - off[i - 1]) >= 3]
    rate = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "stream=avg_frame_rate",
                           "-of", "csv=p=0", path], capture_output=True, text=True).stdout.strip() or "60/1"
    num, _, den = rate.partition("/")
    fps = float(num) / float(den or 1) if float(den or 1) else 60.0
    seconds = n / fps if fps > 0 else 0
    return {"frames": n, "seconds": round(seconds, 1), "no_signal_pct": round(100 * float(nosig.mean()), 2),
            "steady_pct": round(100 * float((pic & (np.abs(off) <= 1)).sum()) / max(1, int(pic.sum())), 2),
            "jumps": len(jumps), "jumps_per_min": round(len(jumps) / max(seconds, 1e-9) * 60, 1),
            "jump_times_s": [round(j / fps, 2) for j in jumps[:20]]}


def audio_metrics(path, tone):
    try:
        pcm = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-vn", "-ac", "1", "-ar", "48000", "-f", "s16le", "-"],
                             capture_output=True, check=True).stdout
    except subprocess.CalledProcessError:
        return None
    x = np.frombuffer(pcm, "<i2").astype(float)
    if len(x) < 48000:
        return None
    seg = x[24000:]
    f = np.abs(np.fft.rfft(seg * np.hanning(len(seg)))) ** 2
    fr = np.fft.rfftfreq(len(seg), 1 / 48000)
    tot = f[fr > 20].sum() + 1e-20
    band = lambda c: f[(fr > c - 20) & (fr < c + 20)].sum()        # noqa: E731
    h1 = band(tone)
    return {"rms": round(float(seg.std()), 1), "tone_hz": tone, "tone_fraction": round(float(h1 / tot), 4),
            "h2_db": round(float(10 * np.log10(band(2 * tone) / (h1 + 1e-20) + 1e-20)), 1),
            "h3_db": round(float(10 * np.log10(band(3 * tone) / (h1 + 1e-20) + 1e-20)), 1)}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--capture", type=float, help="record this many seconds first (Windows dshow)")
    ap.add_argument("--file", help="analyse an existing recording")
    ap.add_argument("--out", default="fpv_capture.mkv")
    ap.add_argument("--video", default="USB3 Video")
    ap.add_argument("--audio", default="Digital Audio Interface (USB3 Digital Audio)")
    ap.add_argument("--tone", type=float, default=1000.0)
    ap.add_argument("--json")
    a = ap.parse_args()
    path = a.file
    if a.capture:
        capture(a.capture, a.out, a.video, a.audio)
        path = a.out
    if not path or not os.path.exists(path):
        sys.exit("nothing to analyse: give --capture or --file")
    r = {"file": path, "video": video_metrics(path), "audio": audio_metrics(path, a.tone)}
    print(json.dumps(r, indent=1))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(r, f, indent=1)


if __name__ == "__main__":
    main()
