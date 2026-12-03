// tv.c -- one interlaced analog TV frame as complex baseband (FM or VSB-AM).
// The frame is built so that it is exactly periodic: the FPGA DMA replays it
// in cyclic mode with no seam and no CPU load while on air.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "beacon.h"

typedef struct {
	int lines;        // lines per frame
	double H;         // line period (s)
	int f1, f2;       // half-line index where each field's vsync starts
	int neq;          // equalising/broad half-lines in each group
	int v1a, v1b;     // field 1 video lines (1-based, inclusive)
	int v2a, v2b;     // field 2 video lines
	double hsync, eq, act0, act1;
} tvstd_t;

static const tvstd_t PAL = { 625, 64e-6, 0, 625, 5, 23, 310, 336, 623, 4.7e-6, 2.35e-6, 10.5e-6, 62.5e-6 };
static const tvstd_t NTSC = { 525, 63.5e-6, 6, 531, 6, 22, 261, 285, 524, 4.7e-6, 2.3e-6, 10.9e-6, 62.0e-6 };

void tv_image_size(int ntsc, int *w, int *h)
{
	*w = ntsc ? 640 : 768;
	*h = ntsc ? 480 : 576;
}

static double frame_time(int ntsc)
{
	const tvstd_t *s = ntsc ? &NTSC : &PAL;
	return s->lines * s->H;
}

double tv_frame_periodic(int ntsc, double f)
{
	double T = frame_time(ntsc);
	return round(f * T) / T;
}

enum { HL_NORMAL, HL_EQ, HL_BROAD };

static int half_type(const tvstd_t *s, int hl)
{
	int nhl = 2 * s->lines, fs[2] = { s->f1, s->f2 }, i, d;

	for (i = 0; i < 2; i++) {
		d = ((hl - fs[i]) % nhl + nhl) % nhl;
		if (d < s->neq)
			return HL_BROAD;
		if (d < 2 * s->neq)
			return HL_EQ;
		if (d >= nhl - s->neq)
			return HL_EQ;
	}
	return HL_NORMAL;
}

// Composite level (0 = sync tip, 0.3 = blanking, 1 = white) for one frame.
static float *composite(const tvstd_t *s, double fs, const uint8_t *rgb, int w, int h, size_t *n)
{
	int nline = (int)lround(s->H * fs), nhalf = nline / 2, L, x, i;
	size_t total = (size_t)nline * s->lines;
	float *v = malloc(total * sizeof(float));
	float *luma = malloc((size_t)w * h * sizeof(float));
	int i_h = (int)lround(s->hsync * fs), i_eq = (int)lround(s->eq * fs);
	int i_br = nhalf - i_h, a0 = (int)lround(s->act0 * fs), a1 = (int)lround(s->act1 * fs);

	if (!v || !luma)
		abort();
	for (i = 0; i < w * h; i++) {
		const uint8_t *p = &rgb[i * 3];
		luma[i] = (float)((0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2]) / 255.0);
	}
	for (L = 1; L <= s->lines; L++) {
		float *line = v + (size_t)(L - 1) * nline;
		int row = -1, half;

		for (i = 0; i < nline; i++)
			line[i] = 0.3f;
		if (L >= s->v1a && L <= s->v1b)
			row = 2 * (L - s->v1a);
		else if (L >= s->v2a && L <= s->v2b)
			row = 2 * (L - s->v2a) + 1;
		for (half = 0; half < 2; half++) {
			int t = half_type(s, 2 * (L - 1) + half), off = half * nhalf;
			if (t == HL_NORMAL) {
				if (!half)
					for (i = 0; i < i_h; i++)
						line[i] = 0;
				if (row >= 0 && row < h) {
					int b = half ? nhalf : a0, e = half ? a1 : (a1 < nhalf ? a1 : nhalf);
					if (b < a0)
						b = a0;
					for (i = b; i < e; i++) {
						double xf = (double)(i - a0) / (a1 - a0) * w - 0.5, f;
						if (xf < 0)
							xf = 0;
						if (xf > w - 1)
							xf = w - 1;
						x = (int)xf;
						f = xf - x;
						line[i] = (float)(0.3 + 0.7 * (luma[row * w + x] * (1 - f) +
							(x + 1 < w ? luma[row * w + x + 1] : luma[row * w + x]) * f));
					}
				}
			} else {
				int len = t == HL_EQ ? i_eq : i_br;
				for (i = 0; i < len; i++)
					line[off + i] = 0;
			}
		}
	}
	free(luma);
	*n = total;
	return v;
}

static void kaiser_lp(float *hk, int ntaps, double fc_norm)
{
	int i, m = ntaps / 2;
	double beta = 6.0, i0b = 0, sum = 0, t;

	for (i = 0; i < 30; i++) {
		double k = 1;
		for (int j = 1; j <= i; j++)
			k *= (beta / 2) / j;
		i0b += k * k;
	}
	for (i = 0; i < ntaps; i++) {
		double r = (double)(i - m) / m, arg = beta * sqrt(1 - r * r), i0 = 0, win, sinc;
		for (int q = 0; q < 30; q++) {
			double k = 1;
			for (int j = 1; j <= q; j++)
				k *= (arg / 2) / j;
			i0 += k * k;
		}
		win = i0 / i0b;
		t = i - m;
		sinc = t == 0 ? 2 * fc_norm : sin(2 * M_PI * fc_norm * t) / (M_PI * t);
		hk[i] = (float)(sinc * win);
		sum += hk[i];
	}
	for (i = 0; i < ntaps; i++)
		hk[i] /= (float)sum;
}

// Circular real FIR (keeps the frame periodic).
static void cfir(const float *in, float *out, size_t n, const float *hk, int ntaps)
{
	int m = ntaps / 2;
	size_t i;

	for (i = 0; i < n; i++) {
		double acc = 0;
		for (int k = 0; k < ntaps; k++) {
			long j = (long)i + k - m;
			if (j < 0)
				j += (long)n;
			else if (j >= (long)n)
				j -= (long)n;
			acc += hk[k] * in[j];
		}
		out[i] = (float)acc;
	}
}

static inline int16_t s16(double x)
{
	if (x > 32767)
		return 32767;
	if (x < -32767)
		return -32767;
	return (int16_t)lrint(x);
}

int16_t *tv_build(const tv_cfg_t *c, const uint8_t *rgb, int w, int h, size_t *nsamp)
{
	const tvstd_t *s = c->ntsc ? &NTSC : &PAL;
	double fs = c->rate, T, fa, fsnd, bb, sign = c->sign < 0 ? -1 : 1;
	float *v, *vf, hk[63];
	size_t n, i;
	int16_t *iq;

	v = composite(s, fs, rgb, w, h, &n);
	vf = malloc(n * sizeof(float));
	iq = malloc(n * 2 * sizeof(int16_t));
	if (!vf || !iq)
		abort();
	T = n / fs;
	// Everything periodic over the frame so the cyclic replay is seamless.
	fa = round(1000.0 * T) / T;
	fsnd = round(c->sound * T) / T;
	bb = round(c->bb_off * T) / T;

	if (!c->am) {
		double dev = c->dev > 0 ? c->dev : 2e6, ph = 0, total = 0, corr;
		double sdev = 0.15 * dev, beta = 50e3 / fa;

		// 5 MHz video lowpass before the FM modulator.
		kaiser_lp(hk, 63, (dev > 3e6 ? 6e6 : 5e6) / fs);
		cfir(v, vf, n, hk, 63);
		for (i = 0; i < n; i++) {
			double t = i / fs, f = dev * (2 * vf[i] - 1);
			if (fsnd > 0)
				f += sdev * sin(2 * M_PI * fsnd * t + beta * sin(2 * M_PI * fa * t));
			f = sign * f + bb;
			vf[i] = (float)f;
			total += f / fs;
		}
		// Tiny constant correction so the phase returns to 0 after one frame.
		corr = (round(total) - total) * fs / n;
		for (i = 0; i < n; i++) {
			ph += 2 * M_PI * (vf[i] + corr) / fs;
			if (ph > M_PI)
				ph -= 2 * M_PI;
			else if (ph < -M_PI)
				ph += 2 * M_PI;
			iq[2 * i] = s16(c->level * 32767 * cos(ph));
			iq[2 * i + 1] = s16(c->level * 32767 * sin(ph));
		}
	} else {
		float *qf = malloc(n * sizeof(float)), hr[63], hi[63];
		double peak = 0, sc;
		int k, m = 31;

		if (!qf)
			abort();
		// Negative modulation: sync tip 100 %, blanking 75 %, white 12.5 %.
		for (i = 0; i < n; i++)
			v[i] = 1.0f - 0.875f * v[i];
		// Vestigial sideband: complex filter passing -1.25 .. +5.5 MHz.
		kaiser_lp(hk, 63, 3.375e6 / fs);
		for (k = 0; k < 63; k++) {
			double a = 2 * M_PI * 2.125e6 * (k - m) / fs;
			hr[k] = (float)(hk[k] * cos(a));
			hi[k] = (float)(hk[k] * sin(a));
		}
		cfir(v, vf, n, hr, 63);
		cfir(v, qf, n, hi, 63);
		for (i = 0; i < n; i++) {
			double t = i / fs, re = vf[i], im = qf[i], ca, sa;
			if (fsnd > 0) {
				double p = 2 * M_PI * fsnd * t + (50e3 / fa) * sin(2 * M_PI * fa * t);
				re += 0.1 * cos(p);
				im += 0.1 * sin(p);
			}
			im *= sign;
			if (bb != 0) {
				ca = cos(2 * M_PI * bb * t);
				sa = sin(2 * M_PI * bb * t);
				double r2 = re * ca - im * sa;
				im = re * sa + im * ca;
				re = r2;
			}
			vf[i] = (float)re;
			qf[i] = (float)im;
			if (re * re + im * im > peak)
				peak = re * re + im * im;
		}
		sc = c->level * 32767 / sqrt(peak);
		for (i = 0; i < n; i++) {
			iq[2 * i] = s16(vf[i] * sc);
			iq[2 * i + 1] = s16(qf[i] * sc);
		}
		free(qf);
	}
	free(v);
	free(vf);
	*nsamp = n;
	return iq;
}
