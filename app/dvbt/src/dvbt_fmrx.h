/*
 * FM ATV receiver in software, behind the FPGA front end (fpga/dvbt/rtl/fmatv_rx_front.v, app/fmatv/fmfront.h).
 *
 * In:  the packed words of the front end, one per two radio samples: composite video, and the 48 kHz sound.
 * Out: progressive 4:2:0 pictures at a steady 30000/1001 or 25 per second of the sample clock, and the sound.
 *
 *   sync    a matched filter for the line pulse, a flywheel for lines and one for fields
 *   levels  sync tip and blanking of each line, averaged; no white level is needed
 *   colour  every line resampled to four samples per subcarrier period, phase from the averaged burst;
 *           NTSC: two-line comb filter, PAL: band-pass and the average of two lines
 *   fields  woven together where the picture stands still, interpolated where it moves
 */
#ifndef DVBT_FMRX_H
#define DVBT_FMRX_H
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON) && !defined(FMRX_PLAIN)         /* FMRX_PLAIN: without the loops written by hand, to compare */
#include <arm_neon.h>
#define FMRX_NEON 1
#endif

/* The compiler uses the NEON unit for floats only when it may ignore denormals and the order of sums. Here alone. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC push_options
#pragma GCC optimize ("O3", "fast-math")
#endif

#define FMRX_RING     (1u << 16)          /* samples: 4.3 ms, 66 lines */
#define FMRX_PAD      1200                /* the start of the ring again behind its end */
#define FMRX_MAX4     1140                /* samples of one line at 4 x subcarrier, PAL: 1135 */
#define FMRX_AUD      8192
#define FMRX_BUF      (FMRX_MAX4 + 48)     /* the loops may read and write some samples beyond the end */
#define FMRX_WHITE    8192                /* the lines are 16 bit integers with this for blanking to white: the board is slow with floats */

typedef struct {
    double fh, fsc, active, width;        /* line rate, subcarrier, start and length of the picture in s after the sync edge */
    int    lines, rows, first[2], hl;     /* per frame, per field, picture lines after the one with the vertical sync, half lines per field */
    float  sync, setup;                   /* sync depth and black level over blanking, white = 1 */
    int    fpn, fpd;
} FmrxStd;
static const FmrxStd fmrx_std[2] = {
    { 4500000.0 / 286, 315e6 / 88, 123 / 13.5e6, 720 / 13.5e6, 525, 240, { 19, 20 }, 525, 0.4f, 0.075f, 30000, 1001 },
    { 15625.0, 4433618.75, 133 / 13.5e6, 720 / 13.5e6, 625, 288, { 22, 23 }, 625, 3.0f / 7, 0.0f, 25, 1 },
};

typedef struct FmRx FmRx;

/* Work after the line lock, in order: a line at 4 x subcarrier with what is known of its burst, or an order. With
   fmrx_threads() a second thread does it, so that the receiver runs on both cores; the pictures are the same */
#define FMRX_JOBS     64
#define FMRX_KEEP     8                   /* done, but not to be overwritten yet: the line before is still needed */
enum { FMRX_J_LINE, FMRX_J_WEAVE, FMRX_J_CLEAR, FMRX_J_PICTURE };
typedef struct {
    int     kind, pal, row, fld, colour, comb, vs, n;     /* comb: the job before is the line before; n: samples of sound */
    float   ure, uim, bamp;
    int16_t x[FMRX_BUF > 2048 ? FMRX_BUF : 2048];          /* the line, or the sound of the picture */
} FmrxJob;
struct FmRx {
    double   fs;                          /* rate of the packed words */
    int      w, h, want;                  /* picture; want: 0 NTSC, 1 PAL, -1 find out */
    int      pal, opal;                   /* standard being tried, and that of the pictures given out */
    int16_t *ring;
    uint64_t wr, frame_due;               /* words taken; pictures given out */
    double   clock0;
    /* lines */
    int      locked, good, bad;           /* line lock; lines with / without a clear pulse */
    double   pos, T, err;                 /* sync edge of the next line, samples per line */
    float    tip, blank, noise;
    /* fields */
    int      vlock, field, line, since, low, vmiss;       /* line: after the one with the vertical sync */
    /* colour */
    float    bre, bim, bamp, wre, wim;    /* averaged burst, and its turn from line to line */
    int      colour;
    int16_t *lines4, *pu, *pv;            /* second thread: U and V of the line before */
    const int16_t *prev;                  /* second thread: the line before */
    int      prev_ok, valt;
    float    vsum;
    /* where the pixels of a line lie: sample, and the part of the next one in 1/32768; the same in every line */
    int      tab;                         /* made for: 1 NTSC, 2 PAL */
    int16_t  yk[720], yw[720], ck[360], cw[360];
    uint8_t  yi[720 * 2], ci[360 * 2];    /* the same as byte numbers behind the first of each four pixels */
    /* pictures */
    int      ph, ppal;                    /* second thread: height and standard of last[] */
    uint8_t *fld[2], *out, *last;         /* fields: rows * (w luma + w/2 cb + w/2 cr) */
    int      have, fresh;
    uint64_t n_frames, n_fields, n_lost;
    /* sound */
    int16_t  aud[FMRX_AUD];
    unsigned aw, ar;
    float    de, dg, slip[16];            /* slip: the last samples before the de-emphasis */
    unsigned sw, n_slips;
    int      a_gain_q;                    /* sound: output per LSB, 1/256 */
    void   (*picture)(void *arg, const uint8_t *yuv, const int16_t *aud, int n_aud);
    void    *arg;
    /* the second thread */
    FmrxJob *job;
    unsigned jw, jr, jseen;               /* made, done; jseen: what the second thread was told of */
    int      threads, jstop;
    pthread_mutex_t jm; pthread_cond_t jc, jd;
    pthread_t jt;
};

static inline double fmrx_nom(const FmRx *r, int pal) { return r->fs / fmrx_std[pal].fh; }

static void fmrx_free(FmRx *r) {
    if (!r) return;
    if (r->threads) {
        pthread_mutex_lock(&r->jm); r->jstop = 1; pthread_cond_signal(&r->jc); pthread_mutex_unlock(&r->jm);
        pthread_join(r->jt, NULL);
        pthread_mutex_destroy(&r->jm); pthread_cond_destroy(&r->jc); pthread_cond_destroy(&r->jd);
    }
    free(r->job); free(r->ring); free(r->lines4); free(r->fld[0]); free(r->out); free(r);
}

static void fmrx_unlock(FmRx *r) {
    r->locked = r->vlock = r->have = r->colour = r->prev_ok = r->good = r->bad = r->low = 0;
    r->since = 0; r->bre = r->bim = r->bamp = 0;
}

/* fs: radio rate; w: 720, 480 or 352; sound_dev: deviation for full scale */
static FmRx *fmrx_new(double fs, int w, int want, double sound_dev,
                      void (*picture)(void *, const uint8_t *, const int16_t *, int), void *arg) {
    FmRx *r = (FmRx *)calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->fs = fs / 2; r->w = w; r->want = want; r->pal = r->opal = want == 1; r->picture = picture; r->arg = arg;
    r->ring = (int16_t *)calloc(FMRX_RING + FMRX_PAD, sizeof(int16_t));
    r->pu = r->lines4 = (int16_t *)calloc(2 * FMRX_BUF, sizeof(int16_t));
    r->job = (FmrxJob *)calloc(FMRX_JOBS, sizeof(FmrxJob));
    r->fld[0] = (uint8_t *)malloc((size_t)w * 2 * 288 * 2);
    r->out = (uint8_t *)malloc((size_t)w * 576 * 3);
    if (!r->ring || !r->job || !r->pu || !r->fld[0] || !r->out) { fmrx_free(r); return NULL; }
    r->pv = r->pu + FMRX_BUF; r->prev = r->job[0].x;
    r->fld[1] = r->fld[0] + (size_t)w * 2 * 288;
    r->last = r->out + (size_t)w * 576 * 3 / 2;
    r->h = r->ph = r->pal ? 576 : 480; r->ppal = r->pal;
    memset(r->last, 16, (size_t)w * 576); memset(r->last + (size_t)w * r->h, 128, (size_t)w * r->h / 2);
    /* the front end gives fs/80/2^20 x 2^10 / 16 Hz of deviation per LSB */
    r->a_gain_q = (int)lrint(256.0 * 32767.0 / (sound_dev / (fs / 80 / 1048576.0 * 1024 / 16)));
    fmrx_unlock(r);
    return r;
}

static inline float fmrx_sum(const FmRx *r, int64_t at, int n) {
    const int16_t *p = r->ring + ((uint64_t)at & (FMRX_RING - 1));
    int32_t s = 0;
    for (int i = 0; i < n; i++) s += p[i];
    return (float)s;
}
static inline float fmrx_mean(const FmRx *r, double at, double n) { const int k = (int)n; return fmrx_sum(r, (int64_t)at, k) / (float)k; }

/* Search: a window of 48 lines folded over the period, for each standard. The deepest dip as long as a line pulse. */
static int fmrx_acquire(FmRx *r) {
    enum { BINS = 256, LINES = 48 };
    float best = 0; int bp = 0, bs = 0; double bT = 0;
    const int64_t t0 = (int64_t)(r->wr - (uint64_t)(fmrx_nom(r, 1) * (LINES + 1)));
    for (int pal = 0; pal < 2; pal++) {
        if (r->want >= 0 && r->want != pal) continue;
        const double T = fmrx_nom(r, pal);
        float b[2 * BINS], tot = 0, var = 0;
        memset(b, 0, sizeof(b));
        int32_t a[BINS] = { 0 };
        const uint32_t s = (uint32_t)(T / BINS * 65536);
        for (int l = 0; l < LINES; l++) {
            const int16_t *q = r->ring + ((uint64_t)(t0 + (int64_t)(l * T)) & (FMRX_RING - 1));
            uint32_t f = 0;
            for (int i = 0; i < BINS; i++, f += s) { const int16_t *p = q + (f >> 16); a[i] += p[0] + p[1] + p[2]; }
        }
        for (int i = 0; i < BINS; i++) b[i] = (float)a[i];
        for (int i = 0; i < BINS; i++) { b[i] /= 3 * LINES; tot += b[i]; }
        tot /= BINS;
        for (int i = 0; i < BINS; i++) { var += (b[i] - tot) * (b[i] - tot); b[i + BINS] = b[i]; }
        const int n = (int)(4.7e-6 * r->fs / T * BINS);           /* 18 bins */
        float lo = 1e9f; int at = 0;
        for (int i = 0; i < BINS; i++) { float s = 0; for (int k = 0; k < n; k++) s += b[i + k]; if (s < lo) { lo = s; at = i; } }
        const float dip = (tot - lo / (float)n);
        /* against both sides of the pulse: a dark part of the picture is no pulse */
        float side = 0; for (int k = 1; k <= 4; k++) side += b[(at + n + 1 + k) % BINS] + b[(at - 1 - k + BINS) % BINS];
        const float edge = side / 8 - lo / (float)n, score = edge > 0.35f * dip ? edge / sqrtf(var / BINS + 1.0f) * edge : 0;
        if (score > best && edge > 250) { best = score; bp = at; bs = pal; bT = T; r->tip = lo / (float)n; r->blank = r->tip + edge; }
    }
    if (best <= 0) return 0;
    r->pal = bs;
    r->T = bT; r->pos = (double)t0 + bp * bT / BINS; r->err = 0;
    return 1;
}

/* Saturating 16 bit arithmetic, with the rounding of the NEON instructions of the same names */
static inline int16_t fmrx_sat(int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
static inline int16_t fmrx_mulh(int16_t a, int16_t b) { return fmrx_sat((2 * (int32_t)a * b + 0x8000) >> 16); }

static void fmrx_index(int16_t *k, int16_t *w, uint8_t *ix, int n, double at, double step) {
    for (int i = 0; i < n; i++) {
        const double p = at + i * step > 0 ? at + i * step : 0;
        k[i] = (int16_t)p; w[i] = (int16_t)((p - (int)p) * 32767);
        ix[2 * i] = (uint8_t)(2 * (k[i] - k[i & ~3])); ix[2 * i + 1] = (uint8_t)(ix[2 * i] + 1);
    }
}
static void fmrx_tables(FmRx *r, int pal) {
    const FmrxStd *s = &fmrx_std[pal];
    const int n0 = (int)(4 * s->fsc * s->active), na = (int)(4 * s->fsc * s->width);
    const double dy = (double)na / r->w, dc = dy / 2;             /* chroma: groups of four samples */
    fmrx_index(r->yk, r->yw, r->yi, r->w, n0 + 0.5 * dy - 0.5, dy);
    fmrx_index(r->ck, r->cw, r->ci, r->w / 2, (n0 & 3) / 4.0 + 0.5 * dc - 1.0, dc);
    r->tab = pal + 1;
}

/* The samples i to n of a line at 4 x subcarrier into o[]; at: position of sample 0. Cubic between four samples (Catmull
   and Rom), eight at a time: their positions run at most one sample ahead of or behind i + j */
static void fmrx_resample(FmRx *r, int16_t *restrict o, double at, double step, int i, int n, float gain) {
    int16_t in[FMRX_BUF + 128];
    const int64_t base = (int64_t)at;
    const uint32_t s = (uint32_t)lrint(step * 65536.0);
    uint32_t f = (uint32_t)((at - (double)base) * 65536.0) + (uint32_t)i * s;
    const int slow = s < 65536, k0 = (int)(f >> 16) - 2, len = (int)(((uint64_t)(n - i + 8) * s) >> 16) + 16;
    const int16_t *p = r->ring + ((uint64_t)(base + k0) & (FMRX_RING - 1));
    /* first to the level: (sample - blanking) / 2 x g x 2^sh */
    int sh = 0; gain *= 2;
    while (gain >= 0.99f && sh < 10) { gain *= 0.5f; sh++; }
    const int16_t g = (int16_t)((gain > 0.99f ? 0.99f : gain) * 32768), bl = (int16_t)lrintf(r->blank);
    const uint16_t ds = (uint16_t)s;
    int k = 0;
#ifdef FMRX_NEON
    const int16x8_t vb = vdupq_n_s16(bl), vs = vdupq_n_s16((int16_t)sh);
    for (; k < len; k += 8) vst1q_s16(in + k, vqshlq_s16(vqrdmulhq_n_s16(vhsubq_s16(vld1q_s16(p + k), vb), g), vs));
#else
    for (; k < len; k++) in[k] = fmrx_sat((int32_t)fmrx_mulh((int16_t)((p[k] - bl) >> 1), g) * (1 << sh));
#endif
    const int16_t *q = in - k0 - 1 - slow;                        /* the first of the four, for eight samples at f */
#ifdef FMRX_NEON
    uint16_t ramp[8]; for (int j = 0; j < 8; j++) ramp[j] = (uint16_t)(j * ds);
    const uint16x8_t vr = vld1q_u16(ramp);
    for (; i < n; i += 8, f += 8 * s) {
        const int16_t *u = q + (f >> 16);
        const uint16x8_t f0 = vdupq_n_u16((uint16_t)f), fr = vaddq_u16(f0, vr);
        const uint16x8_t m = slow ? vcleq_u16(fr, f0) : vcltq_u16(fr, f0);
        const int16x8_t t = vreinterpretq_s16_u16(vshrq_n_u16(fr, 1));
        const int16x8_t l1 = vld1q_s16(u + 1), l2 = vld1q_s16(u + 2), l3 = vld1q_s16(u + 3);
        const int16x8_t a = vbslq_s16(m, l1, vld1q_s16(u)), b = vbslq_s16(m, l2, l1), c = vbslq_s16(m, l3, l2), d = vbslq_s16(m, vld1q_s16(u + 4), l3);
        const int16x8_t bc = vqsubq_s16(b, c), h = vhsubq_s16(d, a);
        /* b + t (c1 + t (c2 + t c3)), c3 = 3/2 (b - c) + (d - a) / 2, c2 = (a - b) - 2 (b - c) - (d - b) / 2, c1 = (c - a) / 2 */
        const int16x8_t c3 = vqaddq_s16(vqaddq_s16(bc, vshrq_n_s16(bc, 1)), h);
        const int16x8_t c2 = vqsubq_s16(vqsubq_s16(vqsubq_s16(a, b), vqaddq_s16(bc, bc)), vhsubq_s16(d, b));
        const int16x8_t y = vqaddq_s16(vhsubq_s16(c, a), vqrdmulhq_s16(vqaddq_s16(c2, vqrdmulhq_s16(c3, t)), t));
        vst1q_s16(o + i, vqaddq_s16(b, vqrdmulhq_s16(y, t)));
    }
#else
    for (; i < n; i += 8, f += 8 * s) for (int j = 0; j < 8; j++) {
        const uint16_t f0 = (uint16_t)f, fr = (uint16_t)(f0 + j * ds);
        const int16_t *u = q + (f >> 16) + j + (slow ? fr <= f0 : fr < f0), t = (int16_t)(fr >> 1);
        const int16_t a = u[0], b = u[1], c = u[2], d = u[3], bc = fmrx_sat(b - c), h = (int16_t)((d - a) >> 1);
        const int16_t c3 = fmrx_sat(fmrx_sat(bc + (bc >> 1)) + h);
        const int16_t c2 = fmrx_sat(fmrx_sat(fmrx_sat(a - b) - fmrx_sat(2 * bc)) - ((d - b) >> 1));
        const int16_t y = fmrx_sat(((c - a) >> 1) + fmrx_mulh(fmrx_sat(c2 + fmrx_mulh(c3, t)), t));
        o[i + j] = fmrx_sat(b + fmrx_mulh(y, t));
    }
#endif
}

/* n pixels out of z: between two samples, times m, plus off, by 2^-5 or 2^-4 to 8 bit */
static inline void fmrx_pixels(uint8_t *restrict d, const int16_t *restrict z, const int16_t *k, const int16_t *w, const uint8_t *ix,
                               int n, int16_t m, int off, const int sh) {
    int i = 0;
#ifdef FMRX_NEON
    const uint8x8_t two = vdup_n_u8(2); const int16x8_t vo = vdupq_n_s16((int16_t)off);
    for (; i + 8 <= n; i += 8) {
        int16x4_t h[2];
        for (int j = 0; j < 2; j++) {
            const int16_t *q = z + k[i + 4 * j];
            const uint8x16_t q0 = vreinterpretq_u8_s16(vld1q_s16(q)), q1 = vreinterpretq_u8_s16(vld1q_s16(q + 8));
            const uint8x8x4_t tb = { { vget_low_u8(q0), vget_high_u8(q0), vget_low_u8(q1), vget_high_u8(q1) } };
            const uint8x8_t ia = vld1_u8(ix + 2 * (i + 4 * j));
            const int16x4_t a = vreinterpret_s16_u8(vtbl4_u8(tb, ia)), b = vreinterpret_s16_u8(vtbl4_u8(tb, vadd_u8(ia, two)));
            h[j] = vqadd_s16(a, vqrdmulh_s16(vqsub_s16(b, a), vld1_s16(w + i + 4 * j)));
        }
        int16x8_t v = vcombine_s16(h[0], h[1]);
        if (m) v = vqrdmulhq_n_s16(v, m);
        v = vqaddq_s16(v, vo);
        vst1_u8(d + i, sh == 5 ? vqrshrun_n_s16(v, 5) : vqrshrun_n_s16(v, 4));
    }
#endif
    (void)ix;
    for (; i < n; i++) {
        const int16_t a = z[k[i]], b = z[k[i] + 1];
        int16_t v = fmrx_sat(a + fmrx_mulh(fmrx_sat(b - a), w[i]));
        if (m) v = fmrx_mulh(v, m);
        const int u = (fmrx_sat(v + off) + (1 << (sh - 1))) >> sh;
        d[i] = (uint8_t)(u < 0 ? 0 : u > 255 ? 255 : u);
    }
}

/* The second half, second thread: pixels of a line */
static void fmrx_pixel_line(FmRx *r, const FmrxJob *jb) {
    const FmrxStd *s = &fmrx_std[jb->pal];
    const int n0 = (int)(4 * s->fsc * s->active), na = (int)(4 * s->fsc * s->width), n = n0 + na + 12;
    const float nom = jb->pal ? 0.5f * 3.0f / 14 * 0.7071f * 2 : 0.2f;
    const int16_t *restrict x = jb->x;
    if (r->tab != jb->pal + 1) fmrx_tables(r, jb->pal);
    /* colour out of the line: c = chroma, x - c = luma. NTSC: from the line less the one before */
    int16_t c[FMRX_BUF], z[FMRX_BUF], e[FMRX_BUF];
    const int16_t *restrict q = r->prev;
    const int comb = !jb->pal && jb->comb;
    if (jb->colour) {
        int i = n0 - 2;
#ifdef FMRX_NEON
        const int16x8_t sh = vdupq_n_s16(comb ? -2 : -1), all = vdupq_n_s16(comb ? -1 : 0);
        int16x8_t x0 = vld1q_s16(x + i - 2), e0 = vqsubq_s16(x0, vandq_s16(vld1q_s16(q + i - 2), all));
        for (; i < n - 2; i += 8) {
            const int16x8_t x1 = vld1q_s16(x + i + 6), e1 = vqsubq_s16(x1, vandq_s16(vld1q_s16(q + i + 6), all));
            const int16x8_t v = vrshlq_s16(vqsubq_s16(vextq_s16(e0, e1, 2), vhaddq_s16(e0, vextq_s16(e0, e1, 4))), sh);
            vst1q_s16(c + i, v); vst1q_s16(z + i, vqsubq_s16(vextq_s16(x0, x1, 2), v));
            x0 = x1; e0 = e1;
        }
#else
        for (int k = i - 2; k < n + 8; k++) e[k] = comb ? fmrx_sat(x[k] - q[k]) : x[k];
        for (; i < n - 2; i++) {
            const int v = fmrx_sat(e[i] - ((e[i - 2] + e[i + 2]) >> 1));
            c[i] = (int16_t)(comb ? (v + 2) >> 2 : (v + 1) >> 1); z[i] = fmrx_sat(x[i] - c[i]);
        }
#endif
    }
    const int16_t *l = jb->colour ? z : x;
    if (r->w < 600) {                                             /* fewer pixels than samples: smooth them first */
        for (int i = n0 - 1; i < n - 3; i++) e[i] = (int16_t)((l[i - 1] + 2 * l[i] + l[i + 1] + 2) >> 2);
        l = e;
    }
    uint8_t *y = r->fld[jb->fld] + (size_t)jb->row * (size_t)r->w * 2, *cb = y + r->w, *cr = cb + r->w / 2;
    const float black = jb->pal ? 0 : s->setup, ky = 219 / (1 - black), y0 = 16 - black * ky;
    fmrx_pixels(y, l, r->yk, r->yw, r->yi, r->w, (int16_t)lrintf(ky * 32 * 32768 / FMRX_WHITE), (int)lrintf(y0 * 32), 5);
    const int nc = r->w / 2;
    if (!jb->colour) { memset(cb, 128, (size_t)nc); memset(cr, 128, (size_t)nc); }
    else {
        /* demodulate: running sums over eight samples (two periods) of c x (1, -j, -1, j) */
        int16_t sr[FMRX_BUF / 4 + 16], si[FMRX_BUF / 4 + 16], un[FMRX_BUF / 4 + 32], vn[FMRX_BUF / 4 + 32];
        const int g0 = n0 & ~3, ng = (n - 4 - g0) / 4;
        float am = 1 / jb->bamp, acc = nom * am;                   /* the burst is the reference for the colour level */
        acc = acc > 2.5f ? 2.5f : acc < 0.4f ? 0.4f : acc;
        /* U = -Re, V = -Im of chroma over burst; sums of two groups = 4 x amplitude; 16 steps per level */
        const float k = 16.0f * 32768 / FMRX_WHITE * am * acc / (1 - black), ku = -0.25f * 256.9f * k, kv = -0.25f * 182.2f * k * (float)jb->vs;
        const int16_t ur = (int16_t)(ku * jb->ure), ui = (int16_t)(ku * jb->uim), vr = (int16_t)(kv * jb->ure), vi = (int16_t)(kv * jb->uim);
        int16_t *restrict u1 = r->pu, *restrict v1 = r->pv;
        int g = 0;
        c[n0 - 3] = c[n0 - 4] = c[n0 - 2];
#ifdef FMRX_NEON
        for (; g < ng; g += 8) {
            const int16x8x4_t w = vld4q_s16(c + g0 + 4 * g);
            vst1q_s16(sr + g, vqsubq_s16(w.val[0], w.val[2])); vst1q_s16(si + g, vqsubq_s16(w.val[3], w.val[1]));
        }
        const int av = jb->pal && jb->comb;
        for (g = 0; g + 1 < ng; g += 8) {
            const int16x8_t a = vqaddq_s16(vld1q_s16(sr + g), vld1q_s16(sr + g + 1)), b = vqaddq_s16(vld1q_s16(si + g), vld1q_s16(si + g + 1));
            int16x8_t u = vqaddq_s16(vqrdmulhq_n_s16(a, ur), vqrdmulhq_n_s16(b, ui)), v = vqsubq_s16(vqrdmulhq_n_s16(b, vr), vqrdmulhq_n_s16(a, vi));
            if (jb->pal) {
                const int16x8_t pu = vld1q_s16(u1 + g), pv = vld1q_s16(v1 + g);
                vst1q_s16(u1 + g, u); vst1q_s16(v1 + g, v);
                if (av) { u = vrhaddq_s16(u, pu); v = vrhaddq_s16(v, pv); }
            }
            vst1q_s16(un + g, u); vst1q_s16(vn + g, v);
        }
#else
        for (; g < ng; g++) { const int16_t *w = c + g0 + 4 * g; sr[g] = fmrx_sat(w[0] - w[2]); si[g] = fmrx_sat(w[3] - w[1]); }
        for (g = 0; g + 1 < ng; g++) {
            const int16_t a = fmrx_sat(sr[g] + sr[g + 1]), b = fmrx_sat(si[g] + si[g + 1]);
            int16_t u = fmrx_sat(fmrx_mulh(a, ur) + fmrx_mulh(b, ui)), v = fmrx_sat(fmrx_mulh(b, vr) - fmrx_mulh(a, vi));
            if (jb->pal) {
                const int16_t pu = u1[g], pv = v1[g];
                u1[g] = u; v1[g] = v;
                if (jb->comb) { u = (int16_t)((u + pu + 1) >> 1); v = (int16_t)((v + pv + 1) >> 1); }
            }
            un[g] = u; vn[g] = v;
        }
#endif
        fmrx_pixels(cb, un, r->ck, r->cw, r->ci, nc, 0, 128 * 16, 4);
        fmrx_pixels(cr, vn, r->ck, r->cw, r->ci, nc, 0, 128 * 16, 4);
    }
}

/* Both fields to one progressive picture: rows of the other field stay where they lie between their neighbours */
static void fmrx_weave(FmRx *r, int newest, int pal) {
    const int w = r->w, rows = fmrx_std[pal].rows; const size_t ln = (size_t)w * 2;
    const uint8_t *a = r->fld[0], *b = r->fld[1];
    uint8_t *y = r->last, *cb = y + (size_t)w * r->ph, *cr = cb + (size_t)w * r->ph / 4;
    const uint8_t *keep = r->fld[newest], *old = r->fld[!newest];
    for (int i = 0; i < rows; i++) {
        memcpy(y + (size_t)(2 * i + newest) * (size_t)w, keep + (size_t)i * ln, (size_t)w);
        const int j = newest ? i - 1 : i + 1;
        const uint8_t *restrict p = keep + (size_t)i * ln, *restrict q = keep + (size_t)(j < 0 ? 0 : j >= rows ? rows - 1 : j) * ln, *restrict o = old + (size_t)i * ln;
        uint8_t *restrict d = y + (size_t)(2 * i + !newest) * (size_t)w;
        int x = 0;
#ifdef FMRX_NEON
        const uint8x16_t m = vdupq_n_u8(20);
        for (; x + 16 <= w; x += 16) {
            const uint8x16_t a1 = vld1q_u8(p + x), b1 = vld1q_u8(q + x);
            vst1q_u8(d + x, vminq_u8(vmaxq_u8(vld1q_u8(o + x), vqsubq_u8(vminq_u8(a1, b1), m)), vqaddq_u8(vmaxq_u8(a1, b1), m)));
        }
#endif
        for (; x < w; x++) {
            const uint8_t lo = p[x] < q[x] ? p[x] : q[x], hi = p[x] < q[x] ? q[x] : p[x];
            const uint8_t l2 = lo > 20 ? (uint8_t)(lo - 20) : 0, h2 = hi < 235 ? (uint8_t)(hi + 20) : 255;
            uint8_t v = o[x]; v = v < l2 ? l2 : v; v = v > h2 ? h2 : v; d[x] = v;
        }
        const uint8_t *restrict ca = a + (size_t)i * ln + w, *restrict cc = b + (size_t)i * ln + w;
        uint8_t *restrict e = cb + (size_t)i * (size_t)(w / 2), *restrict g = cr + (size_t)i * (size_t)(w / 2);
        for (int x = 0; x < w / 2; x++) e[x] = (uint8_t)((ca[x] + cc[x] + 1) >> 1);
        for (int x = 0; x < w / 2; x++) g[x] = (uint8_t)((ca[x + w / 2] + cc[x + w / 2] + 1) >> 1);
    }
}

static void fmrx_do(FmRx *r, const FmrxJob *jb) {
    const size_t n = (size_t)r->w * (jb->pal ? 576 : 480);
    switch (jb->kind) {
    case FMRX_J_LINE: if (jb->row >= 0) fmrx_pixel_line(r, jb); r->prev = jb->x; break;
    case FMRX_J_WEAVE: if (jb->pal == r->ppal) fmrx_weave(r, 1, jb->pal); break;
    case FMRX_J_CLEAR: r->ppal = jb->pal; r->ph = jb->pal ? 576 : 480; memset(r->last, 16, n); memset(r->last + n, 128, n / 2); break;
    default: r->picture(r->arg, r->last, jb->x, jb->n);
    }
}
static void *fmrx_second(void *arg) {
    FmRx *r = (FmRx *)arg;
    pthread_mutex_lock(&r->jm);
    for (;;) {
        while (r->jr == r->jseen && !r->jstop) pthread_cond_wait(&r->jc, &r->jm);
        if (r->jstop) break;
        const unsigned a = r->jr, b = r->jseen;
        pthread_mutex_unlock(&r->jm);
        for (unsigned k = a; k != b; k++) fmrx_do(r, &r->job[k % FMRX_JOBS]);
        pthread_mutex_lock(&r->jm);
        r->jr = b;
        pthread_cond_signal(&r->jd);
    }
    pthread_mutex_unlock(&r->jm);
    return NULL;
}
/* From now on with a second thread; call before the first fmrx_feed */
static int fmrx_threads(FmRx *r) {
    pthread_mutex_init(&r->jm, NULL); pthread_cond_init(&r->jc, NULL); pthread_cond_init(&r->jd, NULL);
    r->threads = pthread_create(&r->jt, NULL, fmrx_second, r) == 0;
    return r->threads ? 0 : -1;
}
/* All work done, for tests */
static inline void fmrx_wait(FmRx *r) {
    if (!r->threads) return;
    pthread_mutex_lock(&r->jm);
    r->jseen = r->jw; pthread_cond_signal(&r->jc);
    while (r->jr != r->jw) pthread_cond_wait(&r->jd, &r->jm);
    pthread_mutex_unlock(&r->jm);
}
static FmrxJob *fmrx_job(FmRx *r, int kind) {
    if (r->threads && r->jw - r->jseen >= FMRX_JOBS / 4) {       /* in groups: waking a thread costs as much as a line */
        pthread_mutex_lock(&r->jm);
        r->jseen = r->jw; pthread_cond_signal(&r->jc);
        while (r->jw - r->jr >= FMRX_JOBS - FMRX_KEEP - FMRX_JOBS / 4) pthread_cond_wait(&r->jd, &r->jm);
        pthread_mutex_unlock(&r->jm);
    }
    FmrxJob *jb = &r->job[r->jw % FMRX_JOBS];
    jb->kind = kind; jb->pal = r->pal;
    return jb;
}
static void fmrx_job_ready(FmRx *r) {
    const FmrxJob *jb = &r->job[r->jw++ % FMRX_JOBS];
    if (!r->threads) { fmrx_do(r, jb); r->jr = r->jseen = r->jw; }
    else if (jb->kind == FMRX_J_PICTURE) {                       /* do not hold a picture back */
        pthread_mutex_lock(&r->jm); r->jseen = r->jw; pthread_cond_signal(&r->jc); pthread_mutex_unlock(&r->jm);
    }
}

static void fmrx_line(FmRx *r, double at, int row, int fld) {
    const FmrxStd *s = &fmrx_std[r->pal];
    const double step = r->fs / (4 * s->fsc);
    const float gain = s->sync / (r->blank - r->tip) * FMRX_WHITE;
    FmrxJob *jb = fmrx_job(r, FMRX_J_LINE);
    const int n0 = (int)(4 * s->fsc * s->active), na = (int)(4 * s->fsc * s->width), n = n0 + na + 12;
    const int b0 = (int)(4 * s->fsc * 5.7e-6) & ~3;
    fmrx_resample(r, jb->x, at, step, b0, b0 + 32, gain);         /* only what is needed: the burst, the picture */
    if (row >= -1) fmrx_resample(r, jb->x, at, step, (n0 - 4) & ~7, n, gain);
    const int16_t *restrict x = jb->x;
    /* burst: nine periods from 5.6 us */
    int bs = 0, bc = 0;
    for (int i = b0; i < b0 + 32; i += 4) { bs += x[i] - x[i + 2]; bc += x[i + 3] - x[i + 1]; }
    const float re = (float)bs / (16 * FMRX_WHITE), im = (float)bc / (16 * FMRX_WHITE);
    /* The average is kept against the sample clock, not against the line: the lines jitter with the noise, and 0.1 sample
       is 8 degrees of colour. th: phase of the nominal subcarrier at sample 0 */
    const double cyc = at * (s->fsc / r->fs), th = 6.283185307179586 * (cyc - floor(cyc));
    const float cth = (float)cos(th), sth = (float)sin(th);
    const float br = re * cth + im * sth, bi = im * cth - re * sth;
    const float pre = r->bre * r->wre - r->bim * r->wim, pim = r->bre * r->wim + r->bim * r->wre;   /* a subcarrier off frequency turns */
    const float ci = bi * pre - br * pim, co = br * pre + bi * pim, m = pre * pre + pim * pim;
    int vs = 1;
    if (r->pal) {                                                 /* +-45 degrees around -U: which way it swings is the sign of V */
        r->vsum = 0.95f * r->vsum + (ci < 0 ? 0.05f : -0.05f) * (float)r->valt;
        if (r->vsum < -0.3f) { r->valt = -r->valt; r->vsum = -r->vsum; }
        vs = r->valt;
    }
    if (m > 1e-6f) {
        float a = ci / (m + fabsf(co)) * 0.0003f;
        a = a > 0.002f ? 0.002f : a < -0.002f ? -0.002f : a;
        const float wr = r->wre - a * r->wim, wi = r->wim + a * r->wre, k = 1.5f - 0.5f * (wr * wr + wi * wi);
        r->wre = wr * k; r->wim = wi * k;
    } else { r->wre = 1; r->wim = 0; }
    r->bre = pre + 0.035f * (br - pre); r->bim = pim + 0.035f * (bi - pim);
    const float ure = r->bre * cth - r->bim * sth, uim = r->bim * cth + r->bre * sth;
    r->bamp = sqrtf(ure * ure + uim * uim);
    const float nom = r->pal ? 0.5f * 3.0f / 14 * 0.7071f * 2 : 0.2f;             /* burst amplitude, white = 1 */
    if (r->colour ? r->bamp < 0.12f * nom : r->bamp > 0.25f * nom) r->colour = !r->colour;
    jb->row = row; jb->fld = fld; jb->colour = r->colour; jb->comb = r->prev_ok; jb->vs = vs;
    jb->ure = ure; jb->uim = uim; jb->bamp = r->bamp;
    r->prev_ok = 1;
    fmrx_job_ready(r);
}

static void fmrx_next_line(FmRx *r) {
    const FmrxStd *s = &fmrx_std[r->pal];
    const double us = r->fs * 1e-6;
    const int n = (int)(4.7 * us), span = r->good > 200 ? (int)(0.8 * us) : (int)(2.0 * us);
    /* matched filter around the expected pulse */
    const int64_t c = (int64_t)llrint(r->pos);
    const int16_t *p = r->ring + ((uint64_t)(c - span) & (FMRX_RING - 1));
    int32_t v = 0; for (int i = 0; i < n; i++) v += p[i];
    int32_t lo = v, before = v, after = v, was = v; int at = 0;
    for (int i = 1; i <= 2 * span; i++) {
        const int32_t old = v; v += p[i + n - 1] - p[i - 1];
        if (at == i - 1) after = v;
        if (v < lo) { lo = v; at = i; before = old; after = v; }
        was = old;
    }
    (void)was;
    const double den = (double)before - 2.0 * lo + after;
    double e = (double)(c - span + at) - r->pos + (at > 0 && at < 2 * span && den > 0 ? 0.5 * ((double)before - after) / den : 0);
    const float tip = (float)lo / (float)n, back = fmrx_mean(r, r->pos + 7.6 * us, 1.3 * us);
    const float fp = fmrx_mean(r, r->pos - 1.2 * us, 0.9 * us);
    const int quiet = r->vlock && (r->line < 0 || r->line > s->rows + s->first[r->field]);     /* near the vertical sync */
    /* half lines: is this one low all along (broad pulse)? */
    const float mid = 0.5f * (r->tip + r->blank);
    const int l1 = fmrx_mean(r, r->pos + 6 * us, 20 * us) < mid, l2 = fmrx_mean(r, r->pos + 38 * us, 20 * us) < mid;
    const int depth_ok = back - tip > 0.4f * (r->blank - r->tip) && back - tip > 150;
    if (!l1 && !l2 && !quiet) {
        const int ok = depth_ok && fabs(e) < 0.75 * span;
        if (ok) {
            r->pos += 0.12 * e; r->T += 0.0012 * e;
            const double t = fmrx_nom(r, r->pal); if (fabs(r->T - t) > 0.004 * t) r->T = t;
            r->tip += 0.03f * (tip - r->tip); r->blank += 0.03f * (0.5f * (back + (fp < back ? fp : back)) - r->blank);
            if (!(r->line & 7)) {                                 /* how much the bottom of the pulse moves: the noise */
                const int m = (int)(3 * us), a = at - span + (int)(0.9 * us); float q = 0, u = 0;
                const int16_t *z = r->ring + ((uint64_t)(c + a) & (FMRX_RING - 1));
                for (int i = 0; i < m; i++) { const float d = (float)z[i] - tip; q += d * d; u += d; }
                r->noise += 0.03f * ((q - u * u / (float)m) / (float)m - r->noise);
            }
            r->good++; if (r->bad) r->bad--;
        } else if (++r->bad > 60) { if (r->vlock) r->n_lost++; fmrx_unlock(r); return; }
        r->err += 0.02 * (fabs(e) - r->err);
    }
    /* vertical sync: half lines low after many that were not */
    if (l1 || l2) {
        if (!r->low && r->since > 150) {
            const int fld = !l1;                                  /* field 2 starts in the middle of a line */
            const int hs = r->since;                              /* lines since the last one */
            const int fits = hs == s->lines / 2 || hs == s->lines / 2 + 1;
            if (!r->vlock || fits) {
                if (fits) {
                    r->vlock = 1; r->vmiss = 0;
                    if (r->opal != r->pal) {                      /* only now is the standard sure */
                        r->opal = r->pal; r->h = r->pal ? 576 : 480; r->have = 0; r->frame_due = 0; r->clock0 = (double)r->wr;
                        (void)fmrx_job(r, FMRX_J_CLEAR); fmrx_job_ready(r);
                    }
                }
                r->field = fld; r->line = 0; r->since = 0; r->fresh = 1;
            }
        }
        if (++r->low > 8) { if (r->vlock) r->n_lost++; fmrx_unlock(r); return; }
    } else r->low = 0;
    if (r->vlock && r->since > s->lines / 2 + 2) {                /* missed: go on as expected */
        r->field ^= 1; r->since -= s->lines / 2 + (r->field == 0); r->line = r->since;
        if (++r->vmiss > 12) r->vlock = 0;
    }
    const int row = r->line - s->first[r->field];
    if (r->vlock && row >= -9 && row < s->rows) fmrx_line(r, r->pos, row, r->field);
    else r->prev_ok = 0;
    if (r->vlock && row == s->rows - 1) {
        r->have |= 1 << r->field; r->n_fields++;
        if (r->field == 1 && r->have == 3) { (void)fmrx_job(r, FMRX_J_WEAVE); fmrx_job_ready(r); }
    }
    r->line++; r->since++;
    r->valt = r->valt == 1 ? -1 : 1;                              /* PAL: V changes its sign on every line, also on those without a burst */
    r->pos += r->T;
}

/* The pictures leave at the pace of the sample clock, with or without a signal */
static void fmrx_emit(FmRx *r) {
    const FmrxStd *s = &fmrx_std[r->opal];
    const double per = r->fs * s->fpd / s->fpn;
    while ((double)r->wr - r->clock0 >= (double)(r->frame_due + 1) * per) {
        const uint64_t k = r->frame_due++;
        const int na = (int)((k + 1) * 48000ull * (uint64_t)s->fpd / (uint64_t)s->fpn - k * 48000ull * (uint64_t)s->fpd / (uint64_t)s->fpn);
        FmrxJob *jb = fmrx_job(r, FMRX_J_PICTURE);
        int16_t *a = jb->x;
        jb->n = na;
        const int have = (int)(r->aw - r->ar);
        for (int i = 0; i < na; i++) a[i] = i < have && r->vlock ? r->aud[(r->ar + (unsigned)i) % FMRX_AUD] : 0;
        r->ar += (unsigned)(have < na ? have : na);
        if (r->aw - r->ar > 2400) r->ar = r->aw - 480;            /* another rate than 48 kHz: do not fall behind */
        r->n_frames++;
        fmrx_job_ready(r);
    }
}

/* Picture energy next to the sound carrier can carry its phase round by one turn too many or too few. That is a click of a
 * known size, 2048 in the sum of two samples (one turn at any radio rate), and is taken out again. */
#define FMRX_SUM(x, i) ((x)[i] + (x)[(i) + 1] - 1.5f * ((x)[(i) - 1] + (x)[(i) + 2]) + 0.5f * ((x)[(i) - 2] + (x)[(i) + 3]))
/* takes a turn of sign g out of x[i], x[i + 1], compared with a curve through their neighbours; what stays uneven, or -1 */
static float fmrx_unslip(float *x, int i, float g) {
    const float a = x[i - 2], b = x[i - 1], c = x[i + 2], d = x[i + 3];
    const float p = g * (x[i] - (-0.3f * a + b + 0.5f * c - 0.2f * d)), q = g * (x[i + 1] - (-0.2f * a + 0.5f * b + c - 0.3f * d));
    if (p < -300 || q < -300) return -1;
    const float e = (2048 - p - q) / 2; float s = 0;
    x[i] -= g * (p + e); x[i + 1] -= g * (q + e);
    for (int k = 4; k < 13; k++) { const float v = FMRX_SUM(x, k); if (k > 4 && k < 10 && fabsf(v) > 700) return -1; s += v * v; }
    return s;
}
static float fmrx_slip(FmRx *r, float in) {
    float x[16];
    r->slip[r->sw++ & 15] = in;
    for (int i = 5; i < 11; i++) x[i] = r->slip[(r->sw + (unsigned)i) & 15];           /* 15 is the newest */
    const float s = FMRX_SUM(x, 7), g = s < 0 ? -1.0f : 1.0f;
    if (fabsf(s * g - 2048) < 450) {                                                  /* rare */
        for (int i = 0; i < 16; i++) x[i] = r->slip[(r->sw + (unsigned)i) & 15];
        if (s * g >= FMRX_SUM(x, 6) * g && s * g > FMRX_SUM(x, 8) * g && fabsf(FMRX_SUM(x, 3)) < 600 &&
            fabsf(FMRX_SUM(x, 11)) < 600 && fabsf(FMRX_SUM(x, 2)) < 600 && fabsf(FMRX_SUM(x, 12)) < 600) {
            float y[16]; memcpy(y, x, sizeof(y));
            const float u = fmrx_unslip(x, 7, g), v = fmrx_unslip(y, 9, -g);          /* or is it the opposite one, two samples on? */
            if (u >= 0 && !(v >= 0 && v < u)) {
                r->slip[(r->sw + 7) & 15] = x[7]; r->slip[(r->sw + 8) & 15] = x[8];
                r->n_slips++;
            }
        }
    }
    return r->slip[r->sw & 15];
}

/* n packed words: low half video, high half sound */
static void fmrx_feed(FmRx *r, const int16_t *iq, int n) {
    while (n > 0) {
        int m = n < 4096 ? n : 4096;
        const unsigned k0 = (unsigned)r->wr & (FMRX_RING - 1);
        if (m > (int)(FMRX_RING - k0)) m = (int)(FMRX_RING - k0);
        int16_t *restrict d = r->ring + k0;
        /* The words may lie in memory without a cache, which is slow to read: once, and in large pieces */
        for (int b = 0; b < m; b += 64) {                         /* a sound sample comes once in 320 words */
            const int e = b + 64 < m ? 64 : m - b; uint32_t any = 0;
            union { int16_t s[64]; uint64_t q[16]; } u; int16_t *restrict snd = u.s, *restrict v = d + b; const int16_t *restrict q = iq + 2 * b;
#ifdef FMRX_NEON
            if (e == 64) {                                        /* vldm: twice as fast as vld2 there */
                int16_t *o = snd; int k = 4; uint32_t hi;
                __asm__ volatile("vmov.i16 q8, #0\n"
                    "1: vldmia %0!, {d0-d7}\n vuzp.16 q0, q1\n vuzp.16 q2, q3\n vorr q8, q8, q1\n vorr q8, q8, q3\n"
                    "vst1.16 {d0-d1}, [%1]!\n vst1.16 {d4-d5}, [%1]!\n vst1.16 {d2-d3}, [%2]!\n vst1.16 {d6-d7}, [%2]!\n"
                    "subs %3, %3, #1\n bne 1b\n vorr d16, d16, d17\n vmov %4, %5, d16\n"
                    : "+r"(q), "+r"(v), "+r"(o), "+r"(k), "=r"(any), "=r"(hi) : : "q0", "q1", "q2", "q3", "q8", "cc", "memory");
                any |= hi; any |= any >> 16;
            } else
#endif
            for (int i = 0; i < e; i++) { v[i] = q[2 * i]; snd[i] = q[2 * i + 1]; any |= (uint16_t)snd[i]; }
            if (any & 0x4000) for (int i = 0; i < e; i++) {
                if (!(i & 3) && i + 4 <= e && !(u.q[i / 4] & 0x4000400040004000ULL)) { i += 3; continue; }
                if (!(snd[i] & 0x4000)) continue;
                const uint16_t w = (uint16_t)snd[i];
                const float f = fmrx_slip(r, (float)((int16_t)(w << 2) >> 2)) * (float)r->a_gain_q * (1.0f / 256);
                const float a = r->pal ? 0.3411f : 0.2425f;       /* 50 / 75 us at 48 kHz */
                r->de += a * (f - r->de);
                r->dg += 0.0005f * (r->de - r->dg);               /* the mean: a wrong subcarrier frequency */
                const float o = r->de - r->dg;
                r->aud[r->aw++ % FMRX_AUD] = (int16_t)(o > 32767 ? 32767 : o < -32767 ? -32767 : o);
            }
        }
        if (k0 < FMRX_PAD) memcpy(r->ring + FMRX_RING, r->ring, FMRX_PAD * sizeof(int16_t));
        r->wr += (uint64_t)m; iq += 2 * m; n -= m;
        if (!r->locked && r->wr > (uint64_t)(fmrx_nom(r, 1) * 60)) {
            if ((r->wr >> 17) != ((r->wr - (uint64_t)m) >> 17)) r->locked = fmrx_acquire(r);
        }
        while (r->locked && r->pos + 1.4 * r->T + 8 < (double)r->wr) fmrx_next_line(r);
        fmrx_emit(r);
    }
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options
#endif
#endif
