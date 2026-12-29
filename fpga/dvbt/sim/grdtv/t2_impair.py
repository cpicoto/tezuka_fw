#!/usr/bin/env python3
"""Make a clean T2 sample file look like a capture: a carrier frequency offset, a sample clock
that is off, a level, white noise and a stretch of silence before the signal.

  t2_impair.py IN.cf32 OUT CFO_SPACINGS PPM GAIN SNR_DB LEAD_SAMPLES cf32|cs16

CFO_SPACINGS is in carrier spacings (sample rate / 2048). PPM is the receiver's sample clock
error: the signal is resampled with a 32-tap windowed sinc. SNR_DB is relative to the mean
power of the signal. cs16 writes 16-bit I/Q at a peak of about 20000 x GAIN. Used by
run_t2_phase0.sh to test t2_rx_model --track.
"""
import sys

import numpy as np

src, dst = sys.argv[1], sys.argv[2]
cfo, ppm, gain, snr = (float(v) for v in sys.argv[3:7])
lead, fmt = int(sys.argv[7]), sys.argv[8]
x = np.fromfile(src, dtype=np.complex64).astype(np.complex128)
x = np.concatenate([np.zeros(lead + 20), x, np.zeros(4096)])
# the receiver's clock is ppm fast: its sample n is the signal at n / (1 + ppm)
n = np.arange(int((len(x) - 40) * (1 + ppm * 1e-6)))
t = n / (1 + ppm * 1e-6) + 20
k0 = np.floor(t).astype(np.int64)
fr = t - k0
y = np.zeros(len(n), dtype=np.complex128)
for j in range(-15, 17):
    u = fr - j
    y += np.sinc(u) * (0.5 + 0.5 * np.cos(np.pi * u / 16.5)) * x[np.clip(k0 + j, 0, len(x) - 1)]
y *= np.exp(2j * np.pi * cfo * np.arange(len(y)) / 2048 + 0.7j) * gain
p = np.mean(np.abs(y[lead + 3000:-5000]) ** 2)
s = np.sqrt(0.5 * p * 10 ** (-snr / 10))
rng = np.random.default_rng(5)
y += s * (rng.standard_normal(len(y)) + 1j * rng.standard_normal(len(y)))
if fmt == "cs16":
    o = np.empty(2 * len(y), dtype=np.int16)
    o[0::2] = np.round(y.real * 20000).clip(-32768, 32767)
    o[1::2] = np.round(y.imag * 20000).clip(-32768, 32767)
    o.tofile(dst)
else:
    y.astype(np.complex64).tofile(dst)
