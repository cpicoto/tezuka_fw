#!/usr/bin/env python3
"""Checks the structure of the bench signals and writes them as .cs16: check_signals.py IN OUT"""
import sys

import numpy as np

src, dst = sys.argv[1:3]
FS = {"6": 48e6 / 7, "1.7": 131e6 / 71}
SYMBOLS = {("gr8k", "6"): 61, ("gr8k", "1.7"): 49, ("2k", "6"): 206, ("2k", "1.7"): 54}
bad = False


def db(x):
    return 10 * np.log10(x + 1e-30)


for bw in FS:
    a = np.fromfile(f"{src}/cmp_{bw}.cf32", np.complex64)
    b = np.fromfile(f"{src}/gr2k_{bw}.cf32", np.complex64, a.size)
    g = np.vdot(a, b) / np.vdot(a, a)
    d = db(np.mean(abs(b - g * a) ** 2) / np.mean(abs(b) ** 2))
    ok = d < -100
    bad |= not ok
    print(f"{'ok  ' if ok else 'FAIL'}  {bw} MHz: our 2K encoder against GNU Radio, same input: {d:.1f} dB")
for n in ("gr8k", "gr2k", "our2k"):
    for bw, fs in FS.items():
        z = np.fromfile(f"{src}/{n}_{bw}.cf32", np.complex64)
        fft, gi = (8192, 512) if n == "gr8k" else (2048, 64)
        ns = SYMBOLS["gr8k" if n == "gr8k" else "2k", bw]
        fl = 2048 + ns * (fft + gi)
        frames, wrong = z.size // fl, 0
        for f in range(frames):     # every guard interval equals the end of its symbol, every P1 the first one
            s = z[f * fl + 2048:(f + 1) * fl].reshape(ns, fft + gi)
            wrong += int(np.sum(np.max(abs(s[:, :gi] - s[:, fft:]), axis=1) > 1e-4 * np.max(abs(s))))
            wrong += not np.allclose(z[f * fl:f * fl + 2048], z[:2048], atol=1e-5)
        p = np.mean(abs(np.fft.fft(z[2048:fl].reshape(ns, fft + gi)[:, gi:], axis=1)) ** 2, axis=0)
        carriers = int(np.sum(p > p.max() * 1e-4))
        rms = np.sqrt(np.mean(abs(z) ** 2))
        o = np.empty(2 * z.size, np.float32)
        o[0::2], o[1::2] = np.round(z.real * 5000 / rms), np.round(z.imag * 5000 / rms)
        clipped = int(np.sum(abs(o) > 32767))
        np.clip(o, -32767, 32767).astype(np.int16).tofile(f"{dst}/{n}_{bw}.cs16")
        ok = not wrong and not z.size % fl and not clipped and carriers == (6913 if n == "gr8k" else 1705)
        bad |= not ok
        print(f"{'ok  ' if ok else 'FAIL'}  {n}_{bw}: {frames} T2 frames of {1e3 * fl / fs:.1f} ms, {wrong} wrong symbols, "
              f"{carriers} carriers = {carriers * fs / fft / 1e6:.3f} MHz, {clipped} clipped")
sys.exit(bad)
