"""addnoise.py <clean.cs16> <out_prefix> <snr_db>...  White Gaussian noise at a total-band SNR
(signal power measured over the non-silent part; noise across the whole sample rate).
ECHO="delay gain hz" in the environment adds an echo first: delay in samples, gain, and how many
times per second it turns at 48/7 MS/s."""
import os, sys, numpy as np
x = np.fromfile(sys.argv[1], dtype=np.int16).astype(np.float64)
z = x[0::2] + 1j * x[1::2]
if os.environ.get("ECHO"):
    d, g, f = (float(v) for v in os.environ["ECHO"].split())
    d = int(d); clean = z.copy()
    z[d:] += g * clean[:-d] * np.exp(2j * np.pi * f * np.arange(d, z.size) * 7 / 48e6)
act = np.abs(z) > 0
p_sig = np.mean(np.abs(z[act]) ** 2)
rng = np.random.default_rng(12345)
for s in sys.argv[3:]:
    snr = float(s)
    pn = p_sig / 10 ** (snr / 10)
    n = (rng.standard_normal(z.size) + 1j * rng.standard_normal(z.size)) * np.sqrt(pn / 2)
    y = z + n
    out = np.empty(2 * y.size, dtype=np.int16)
    out[0::2] = np.clip(np.round(y.real), -32768, 32767)
    out[1::2] = np.clip(np.round(y.imag), -32768, 32767)
    out.tofile(f"{sys.argv[2]}_{s}dB.cs16")
    print(f"snr {snr:5.1f} dB: signal rms {np.sqrt(p_sig):.0f}, noise rms {np.sqrt(pn):.0f}")
