// dvbt_detect.h - finds an OFDM channel in a spectrum: a block with a flat top and steep edges, whose width is
// that of a channel the receiver can tune. The way it is recognised is that of datvtools (datv-hackrf, detect.rs):
//   1. A running minimum and then a running maximum take away what is narrower than a channel: carriers, DC.
//   2. From the strongest point down, the block around it is cut at several depths below its top.
//   3. Both edges are measured between the block and what lies just beside it. Both must be steep and the
//      block must stand out against both sides. No noise floor of the whole span is needed for that.
//   4. The width must fit a channel. It does not tell DVB-T from DVB-T2.
#ifndef DVBT_DETECT_H
#define DVBT_DETECT_H

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DET_N          16384      // bins of the spectrum, the tuned frequency at DET_N / 2
#define DET_OPEN_HZ    18e3
#define DET_SMOOTH_HZ  4e3
#define DET_MIN_BINS   16.0
#define DET_CONTRAST   4.0        // dB over both sides, at least (QPSK 1/2 needs about 5 to be decoded)
#define DET_BAND_SHARE 0.75       // the noise falls off towards both ends of the band and looks like a wide channel
#define DET_BAND_DB    7.0        // so one that fills this much of it must stand out more
#define DET_WIDTH_TOL  0.06
#define DET_OCCUPIED   (8.0 / 7.0 * 1704.0 / 2048.0)     // of the channel width

typedef struct {
    double centre_hz;             // from the tuned frequency
    double width_hz;
    double level_db;              // over what lies beside it
    double bw_mhz[2];             // the channels it fits, best first; 0 = none
} det_signal_t;

typedef struct {
    int    n, smooth;
    float  avg[DET_N], open[DET_N], tmp[DET_N];
    double sum[DET_N + 1];
    int    q[DET_N];
} det_work_t;

static inline double det_db(double p) { return 10.0 * log10(p > 1e-20 ? p : 1e-20); }
static inline double det_occupied_hz(double exact_mhz) { return exact_mhz * 1e6 * DET_OCCUPIED; }

static inline double det_around(const det_work_t* w, int i, int k) {   // average of k bins (odd), fewer at the ends
    int a = i - k / 2, b = i + k / 2 + 1;
    if (a < 0) a = 0;
    if (b > w->n) b = w->n;
    return b > a ? (w->sum[b] - w->sum[a]) / (double)(b - a) : 0.0;
}
static int det_cmp(const void* a, const void* b) {
    const float x = *(const float*)a, y = *(const float*)b;
    return x < y ? -1 : x > y;
}
static inline double det_typical(det_work_t* w, int a, int b) {        // median: a carrier or DC does not move it
    if (b > w->n) b = w->n;
    if (b < 1) b = 1;
    if (a > b - 1) a = b - 1;
    if (a < 0) a = 0;
    // of some hundred bins it is as good as of thousands
    const int step = (b - a) / 400 + 1;
    int k = 0;
    for (int i = a; i < b; i += step) w->tmp[k++] = w->avg[i];
    qsort(w->tmp, (size_t)k, sizeof(float), det_cmp);
    return w->tmp[k / 2];
}
// running minimum (sign 1) or maximum (sign -1) over k bins (odd)
static inline void det_running(det_work_t* w, const float* x, float* out, int k, float sign) {
    const int h = k / 2;
    int head = 0, tail = 0;
    for (int i = 0; i < w->n + h; ++i) {
        if (i < w->n) {
            while (tail > head && sign * x[w->q[tail - 1]] >= sign * x[i]) --tail;
            w->q[tail++] = i;
        }
        if (i >= h) {
            while (w->q[head] + k <= i) ++head;
            out[i - h] = x[w->q[head]];
        }
    }
}
// The quietest stretch within 12 % of the width beside an edge (a neighbour can be that close); < 0: no room
static inline double det_beside(const det_work_t* w, int edge, double width, int dir) {
    int s = (int)(0.012 * width);
    if (s < w->smooth) s = w->smooth;
    s |= 1;
    const int from = s / 2 + w->smooth / 2 + 2;
    int to = (int)(0.12 * width);
    if (to < from) to = from;
    double best = -1.0;
    for (int k = from; k <= to + 1; ++k) {
        const int i = edge + dir * k;
        if (i - s / 2 < 0 || i + s / 2 >= w->n) break;
        const double v = det_around(w, i, s);
        if (best < 0.0 || v < best) best = v;
    }
    return best;
}
// Is there a block at the bins a..b? Its edges, and the level inside and beside it
static inline int det_measure(det_work_t* w, int a, int b, double* left, double* right, double* in, double* beside) {
    const double wd = (double)(b - a + 1);
    int smooth = (int)(wd * 7.0 / 1705.0);     // seven carriers: one weak carrier is as deep as an edge
    if (smooth < w->smooth) smooth = w->smooth;
    smooth |= 1;
    double edge[2], out[2];
    for (int k = 0; k < 2; ++k) {
        const int dir = k ? 1 : -1, at = k ? b : a;
        const int i0 = a + (int)((k ? 0.85 : 0.05) * wd), i1 = a + (int)((k ? 0.95 : 0.15) * wd);
        const double inner = det_typical(w, i0, i1 > i0 ? i1 : i0 + 1), outer = det_beside(w, at, wd, dir);
        if (outer < 0.0) return 0;
        const double height = det_db(inner) - det_db(outer);
        if (height < (wd > DET_BAND_SHARE * w->n ? DET_BAND_DB : DET_CONTRAST)) return 0;
        // halfway up; at most 10 dB down, as the filters round off the corners of a wide channel
        const double level = height > 6.0 ? inner * pow(10.0, -(height < 20.0 ? height / 2.0 : 10.0) / 10.0) : (inner + outer) / 2.0;
        int i = a + (int)((k ? 0.9 : 0.1) * wd);
        double e = -1.0, p = det_around(w, i, smooth);
        for (; i + dir >= 0 && i + dir < w->n; i += dir) {
            const double q = det_around(w, i + dir, smooth);
            if (q < level) { e = i + dir * (p > level ? (p - level) / (p - q) : 0.0); break; }
            p = q;
        }
        if (e < 0.0) return 0;
        // steep: most of the step, or 10 dB of it, within 4 % of the width each way
        const double reach = 0.04 * wd + smooth + 1.0;
        int x0 = (int)lround(e - dir * reach), x1 = (int)lround(e + dir * reach);
        x0 = x0 < 0 ? 0 : x0 >= w->n ? w->n - 1 : x0;
        x1 = x1 < 0 ? 0 : x1 >= w->n ? w->n - 1 : x1;
        const double need = 0.65 * height < 10.0 ? 0.65 * height : 10.0;
        if (det_db(det_around(w, x0, smooth)) - det_db(det_around(w, x1, smooth)) < need) return 0;
        edge[k] = e;
        out[k] = outer;
    }
    const double width = edge[1] - edge[0];
    if (width < DET_MIN_BINS) return 0;
    *in = det_typical(w, (int)lround(edge[0] + 0.04 * width), (int)lround(edge[1] - 0.04 * width));
    const double floor_db = det_db(out[0] > out[1] ? out[0] : out[1]);
    double need = 0.3 * (det_db(*in) - floor_db);
    if (need < 0.5 * DET_CONTRAST) need = 0.5 * DET_CONTRAST;
    for (int k = 0; k < 10; ++k) {     // filled from edge to edge
        const int i0 = (int)lround(edge[0] + width * (0.04 + 0.092 * k)), i1 = (int)lround(edge[0] + width * (0.04 + 0.092 * (k + 1)));
        if (det_db(det_typical(w, i0, i1)) - floor_db < need) return 0;
    }
    *left = edge[0];
    *right = edge[1];
    *beside = (out[0] + out[1]) / 2.0;
    return 1;
}
// The channels (exact widths, MHz) that fit a width; how many of the two best
static inline int det_fit(double width_hz, double err_hz, const double* bw, int n_bw, double* best) {
    double d[2] = {1e9, 1e9};
    int n = 0;
    best[0] = best[1] = 0.0;
    for (int i = 0; i < n_bw; ++i) {
        const double occ = det_occupied_hz(bw[i]);
        double off = fabs(width_hz - occ) - err_hz;
        if (off > DET_WIDTH_TOL * occ) continue;
        off = fabs(log(width_hz / occ));
        ++n;
        if (off < d[0]) { d[1] = d[0]; best[1] = best[0]; d[0] = off; best[0] = bw[i]; }
        else if (off < d[1]) { d[1] = off; best[1] = bw[i]; }
    }
    return n > 2 ? 2 : n;
}

// The strongest channel whose centre is within `reach_hz` of the tuned frequency; 1 = found.
// pw: power per bin (DET_N, linear), fs: sample rate, usable_hz: the part of it to look at.
static inline int det_find(det_work_t* w, const float* pw, double fs, double usable_hz, double reach_hz,
                           const double* bw, int n_bw, det_signal_t* out) {
    static const double cuts[] = { 2, 3, 5, 8, 12, 18, 25 };
    const double step = fs / DET_N;
    int half = (int)(usable_hz / 2.0 / step);
    if (half > DET_N / 2 - 1) half = DET_N / 2 - 1;
    const int lo = DET_N / 2 - half, dc = half;
    w->n = 2 * half + 1;
    w->smooth = (int)(DET_SMOOTH_HZ / step) | 1;
    w->sum[0] = 0.0;
    for (int i = 0; i < w->n; ++i) w->sum[i + 1] = w->sum[i] + pw[lo + i];
    for (int i = 0; i < w->n; ++i) w->avg[i] = (float)det_around(w, i, w->smooth);
    int k = (int)(DET_OPEN_HZ / step);
    k = (k < 5 ? 5 : k) | 1;
    det_running(w, w->avg, w->tmp, k, 1.0f);
    det_running(w, w->tmp, w->open, k, -1.0f);
    for (int i = 0; i < w->n; ++i) w->open[i] = (float)det_db(w->open[i]);
    memcpy(w->tmp, w->open, sizeof(float) * (size_t)w->n);
    qsort(w->tmp, (size_t)w->n, sizeof(float), det_cmp);
    const double floor_db = w->tmp[w->n / 50];     // only where to stop looking
    // The channel looked for lies over the tuned frequency: it is grown from the strongest points around that
    int span = (int)(reach_hz / step) + 1;
    if (span > half) span = half;
    int seed = dc;
    for (int i = dc - span; i <= dc + span; ++i) if (w->open[i] > w->open[seed]) seed = i;
    const double top = w->open[seed];
    if (top < floor_db + DET_CONTRAST) return 0;
    int la = -1, lb = -1;
    for (size_t c = 0; c < sizeof(cuts) / sizeof(cuts[0]); ++c) {
        const double level = top - cuts[c];
        if (level < floor_db + 0.5 && c > 0) break;
        int a = seed, b = seed;
        while (a > 0 && w->open[a - 1] >= level) --a;
        while (b + 1 < w->n && w->open[b + 1] >= level) ++b;
        if (a == la && b == lb) continue;
        la = a;
        lb = b;
        double l, r, in, beside;
        if (!det_measure(w, a, b, &l, &r, &in, &beside)) continue;
        det_signal_t s;
        s.width_hz = (r - l) * step;
        s.centre_hz = ((l + r) / 2.0 - dc) * step;
        s.level_db = det_db(in) - det_db(beside);
        if (fabs(s.centre_hz) > reach_hz + step || !det_fit(s.width_hz, 2.0 * step, bw, n_bw, s.bw_mhz)) continue;
        *out = s;
        return 1;
    }
    return 0;
}

// ---- the spectrum: averaged power of DET_N point transforms -------------------------------------------------
typedef struct {
    float re[DET_N], im[DET_N], win[DET_N], cs[DET_N / 2], sn[DET_N / 2], pw[DET_N];
    int   ready, frames;
} det_fft_t;

static inline void det_fft_begin(det_fft_t* f) {
    if (!f->ready) {
        for (int i = 0; i < DET_N; ++i) f->win[i] = (float)(0.5 - 0.5 * cos(2.0 * M_PI * i / DET_N));
        for (int i = 0; i < DET_N / 2; ++i) {
            f->cs[i] = (float)cos(2.0 * M_PI * i / DET_N);
            f->sn[i] = (float)-sin(2.0 * M_PI * i / DET_N);
        }
        f->ready = 1;
    }
    memset(f->pw, 0, sizeof(f->pw));
    f->frames = 0;
}
// DET_N samples, I and Q in turn. Decimation in frequency; the bit reversed order is undone when the power is added
static inline void det_fft_add(det_fft_t* f, const short* iq) {
    float* const re = f->re;
    float* const im = f->im;
    for (int i = 0; i < DET_N; ++i) { re[i] = iq[2 * i] * f->win[i]; im[i] = iq[2 * i + 1] * f->win[i]; }
    for (int len = DET_N, st = 1; len > 1; len >>= 1, st <<= 1) {
        const int h = len / 2;
        for (int b = 0; b < DET_N; b += len) {
            float *ar = re + b, *ai = im + b, *br = ar + h, *bi = ai + h;
            for (int i = 0, t = 0; i < h; ++i, t += st) {
                const float xr = ar[i] - br[i], xi = ai[i] - bi[i];
                ar[i] += br[i];
                ai[i] += bi[i];
                br[i] = xr * f->cs[t] - xi * f->sn[t];
                bi[i] = xr * f->sn[t] + xi * f->cs[t];
            }
        }
    }
    unsigned r = 0;
    for (unsigned i = 0; i < DET_N; ++i) {      // r = bit reversed i; bin 0 goes to the middle
        f->pw[r ^ (DET_N / 2)] += re[i] * re[i] + im[i] * im[i];
        unsigned bit = DET_N >> 1;
        while (r & bit) { r ^= bit; bit >>= 1; }
        r |= bit;
    }
    f->frames++;
}
#endif
