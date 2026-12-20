#!/usr/bin/env python3
"""Check a decoded 640x480 rgb24 file against the 75 percent colour bars and the 1 kHz tone."""
import array, math, sys

std, rgb, pcm = sys.argv[1:4]
W, H = 640, 480
FRAME = W * H * 3
BARS = [(191, 191, 191), (191, 191, 0), (0, 191, 191), (0, 191, 0), (191, 0, 191), (191, 0, 0), (0, 0, 191), (0, 0, 0)]
TOL = 40

d = open(rgb, 'rb').read()
n = len(d) // FRAME
if n < 10:
    sys.exit('%s: only %d pictures decoded' % (std, n))
f = d[-FRAME:]
worst = 0
for y in range(10, 300, 7):
    for b, e in enumerate(BARS):
        o = 3 * (y * W + b * 80 + 40)
        worst = max(worst, max(abs(f[o + i] - e[i]) for i in range(3)))
if worst > TOL:
    sys.exit('%s: colour bar error %d > %d' % (std, worst, TOL))

a = array.array('h')
a.frombytes(open(pcm, 'rb').read())
a = a[4000:]
best = max(range(800, 1201, 50), key=lambda hz: abs(sum(v * complex(math.cos(2 * math.pi * hz * k / 48000), -math.sin(2 * math.pi * hz * k / 48000)) for k, v in enumerate(a[:4800]))))
rms = math.sqrt(sum(v * v for v in a) / len(a))
if best != 1000 or rms < 5000:
    sys.exit('%s: audio tone %d Hz rms %d' % (std, best, rms))
print('%s: %d pictures, bar error %d, audio %d Hz rms %d: ok' % (std, n, worst, best, rms))
