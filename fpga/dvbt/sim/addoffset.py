"""addoffset.py <in.cs16> <out.cs16> <carriers> [carriers at the end]  Carrier frequency offset, in carrier
spacings of the 2K FFT (sample rate / 2048), constant or changing evenly over the file."""
import sys, numpy as np
x = np.fromfile(sys.argv[1], dtype=np.int16).astype(np.float64)
z = x[0::2] + 1j * x[1::2]
a = float(sys.argv[3]); b = float(sys.argv[4]) if len(sys.argv) > 4 else a
f = np.linspace(a, b, z.size, endpoint=False) / 2048.0
z *= np.exp(2j * np.pi * np.cumsum(f))
out = np.empty(2 * z.size, dtype=np.int16)
out[0::2] = np.clip(np.round(z.real), -32768, 32767)
out[1::2] = np.clip(np.round(z.imag), -32768, 32767)
out.tofile(sys.argv[2])
