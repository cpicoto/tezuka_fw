/*
 * Bit-exact model of the FM ATV transmitter (fpga/dvbt/rtl/fmatv_tx_core.v): line records in, IQ out.
 *
 *   raster and colour encoder at 13.5 MS/s -> pre-emphasis -> resampler to 30.72 MS/s -> sound, FM
 * All shifts of negative numbers are arithmetic (floor), as in the RTL.
 */
#ifndef FMTX_MODEL_H
#define FMTX_MODEL_H
#include "../src/dvbt_fmtx.h"
#include "fmtx_tab.h"
#include "fmtx_am_tab.h"

typedef struct {
    int total, half, act, eq, broad, bs, be;            /* 13.5 MHz samples */
    int hl, vs, veq, pre;                               /* half lines: per field, broad from, eq from, eq again from */
    int first1, first2, rows;                           /* first picture lines of the fields (0 = line 1), rows per field */
    int sync, black, ky, ku, kv, bu, bv;
    uint32_t scinc;
    int32_t emb, emlo, emhi;
} FmtxStd;
static const FmtxStd fmtx_std[2] = {
    /* 525: half lines 0-5 eq, 6-11 broad, 12-17 eq. 625: 0-4 broad, 5-9 eq, 620-624 eq */
    { 858, 429, 123, 31, 366, 72, 106, 525, 6, 12, 525, 22, 285, 240, -5120, 960, 13840, 11822, 16638, -2560, 0, 1138817086u, 22433, 20724, 76224 },
    { 864, 432, 133, 32, 368, 76, 106, 625, 0, 5, 620, 22, 335, 288, -5376, 0, 14663, 12524, 17627, -1901, 1901, 1410536854u, 36174, 18471, 73894 },
};

typedef int (*FmtxNext)(void *arg, uint32_t *rec);      /* one record; 0 = none now */

typedef struct {
    FmtxParams p;
    FmtxNext next; void *arg;
    int n, h;                                           /* sample in the half line, half line of the frame */
    int vsw;
    uint32_t sc;
    uint32_t rec[FMTX_REC_WORDS]; int have, show;       /* the record at the head, shown on this line */
    int32_t emx, emlp;
    int16_t hist[12];
    int16_t dl[128], histq[12]; unsigned dw;            /* AM: the last composite samples, and the quadrature part */
    int rpos;
    int gate;                                           /* the sound runs: from line 41 of the first picture on */
    int16_t aud[4096]; unsigned aw, ar;
    int a0, a1, atick; int32_t aacc;
    uint32_t sph, ph;
    uint32_t lines, missed;
} FmtxModel;

static inline int fmtx_ramp(int full, int p, int w) {   /* pulse of w samples with edges of 3 samples: 1/8 1/2 7/8 */
    int e = p < 3 ? p : p >= w ? w + 2 - p : 3;
    return p < 0 || p > w + 2 ? 0 : e == 0 ? full >> 3 : e == 1 ? full >> 1 : e == 2 ? full - (full >> 3) : full;
}

static inline void fmtx_fetch(FmtxModel *m) {
    while (!m->have && m->next(m->arg, m->rec)) {
        if (m->rec[0] >> 16 != FMTX_REC_SYNC) continue;
        const int16_t *a = (const int16_t *)(m->rec + 1);
        int k = (m->rec[0] >> 12) & 7;
        for (int i = 0; i < k && i < 4; i++) m->aud[m->aw++ & 4095] = a[i];
        m->have = 1;
    }
}

static inline int fmtx_encode(FmtxModel *m) {           /* one composite sample at 13.5 MS/s */
    const FmtxStd *s = &fmtx_std[m->p.pal];
    int hm = m->h >= s->hl ? m->h - s->hl : m->h;       /* half line of the field */
    int second = m->h & 1, line = m->h >> 1, n = m->n + (second ? s->half : 0);
    int eq = hm < s->vs || (hm >= s->veq && hm < s->veq + (m->p.pal ? 5 : 6)) || hm >= s->pre;
    int broad = hm >= s->vs && hm < s->veq;
    int fld = m->h >= s->hl;
    int row = 2 * (line - (fld ? s->first2 : s->first1)) + fld;
    int active = row >= fld && row < 2 * s->rows;

    if (n == 0) {
        m->vsw ^= 1;
        m->show = 0;
        if (m->h == 80) m->gate = 1;
        fmtx_fetch(m);
        if (active) {
            int r = m->rec[0] & 0xFFF;
            m->show = m->have && r == row;
            if (m->show) m->lines++; else m->missed++;
            /* wrong row: drop it, unless it is the start of a field or a later row of this one: that waits for its line */
            if (m->have && !m->show && r > 1 && !((r & 1) == fld && r > row)) m->have = 0;
        }
    }

    int v = 0, u = 0, w = 0;
    if (broad) v = fmtx_ramp(s->sync, m->n, s->broad);
    else if (eq) v = fmtx_ramp(s->sync, m->n, s->eq);
    else if (!second) v = fmtx_ramp(s->sync, m->n, 63);

    if (!eq && !broad && n >= s->bs && n < s->be) {     /* burst */
        int e = n - s->bs, f = s->be - 1 - n;
        if (f < e) e = f;
        u = e == 0 ? s->bu >> 2 : e == 1 ? s->bu >> 1 : s->bu;
        w = e == 0 ? s->bv >> 2 : e == 1 ? s->bv >> 1 : s->bv;
    }
    int x = n - s->act;
    if (m->show && !eq && x >= 0 && x < FMTX_WIDTH) {   /* 625: the last picture line ends in an equalizing pulse */
        const uint8_t *Y = (const uint8_t *)(m->rec + 3), *B = Y + 720, *R = Y + 1080;
        int c[2];
        for (int q = 0; q < 2; q++) {
            const uint8_t *C = q ? R : B;
            int k = x >> 1, g[4];
            for (int i = 0; i < 4; i++) { int j = k - 1 + i; g[i] = j < 0 || j >= 360 ? 128 : C[j]; }
            int f0 = g[0] + 2 * g[1] + g[2], f1 = g[1] + 2 * g[2] + g[3];
            c[q] = ((x & 1) ? f0 + f1 : 2 * f0) - 1024;
        }
        v = (((Y[x] - 16) * s->ky) >> 8) + s->black;
        u = (c[0] * s->ku) >> 11;
        w = (c[1] * s->kv) >> 11;
        int e = x < 720 - 1 - x ? x : 720 - 1 - x;      /* edges of the picture over 4 pixels */
        if (e == 0) { v >>= 2; u >>= 2; w >>= 2; }
        else if (e == 1) { v >>= 1; u >>= 1; w >>= 1; }
        else if (e == 2) { v -= v >> 2; u -= u >> 2; w -= w >> 2; }
    }
    if (m->show && x == 719) m->have = 0;
    if (m->p.pal && m->vsw) w = -w;
    int sn = fmtx_sine[m->sc >> 22], cs = fmtx_sine[((m->sc >> 22) + 256) & 1023];
    m->sc += s->scinc;
    int out = v + ((u * sn + w * cs) >> 15);
    if (++m->n == s->half) { m->n = 0; if (++m->h == 2 * s->hl) m->h = 0; }
    return out;
}

static inline int fmtx_sat16(int64_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int)v; }

static inline int fmtx_emph(FmtxModel *m, int x) {      /* low part 1 + high part of a first-order shelf */
    const FmtxStd *s = &fmtx_std[m->p.pal];
    int32_t d = ((x + m->emx) << 6) - 2 * m->emlp;      /* Q6 */
    m->emlp += (int32_t)(((int64_t)d * s->emb) >> 17);
    m->emx = x;
    if (!m->p.emphasis) return fmtx_sat16(x);
    int32_t hp = (x << 6) - m->emlp;
    return fmtx_sat16(((int64_t)(x << 6) * s->emlo + (int64_t)hp * s->emhi) >> 22);
}

static inline void fmtx_model_init(FmtxModel *m, const FmtxParams *p, FmtxNext next, void *arg) {
    memset(m, 0, sizeof *m);
    m->p = *p; m->next = next; m->arg = arg;
}

/* AM, 23 samples late: the part in phase (1 up to 0.75 MHz, 1/2 from 1.25 MHz on) and the part a quarter turn away that
 * cancels the lower sideband there */
static inline void fmtx_vsb(FmtxModel *m, int x, int16_t *i, int16_t *q) {
    const unsigned c = m->dw - 23u;
    int64_t si = 65536 + ((int64_t)m->dl[c & 127] << 16), sq = 65536;
    m->dl[m->dw++ & 127] = (int16_t)x;
    for (int k = 0; k < 12; k++) {
        const int a = m->dl[(c - (unsigned)(2 * k + 1)) & 127], b = m->dl[(c + (unsigned)(2 * k + 1)) & 127];
        si += (int64_t)fmtx_am_i[k] * (a + b); sq += (int64_t)fmtx_am_q[k] * (a - b);
    }
    *i = m->p.dsb ? m->dl[c & 127] : (int16_t)fmtx_sat16(si >> 17); *q = m->p.dsb ? 0 : (int16_t)fmtx_sat16(sq >> 17);
}
static inline int fmtx_sat12(uint32_t u) { const int32_t v = (int32_t)u >> 18; return v > 2047 ? 2047 : v < -2048 ? -2048 : v; }

/* one sample at 30.72 MS/s (AM: 15.36); comp (may be 0) gets the composite signal */
static inline void fmtx_model_step(FmtxModel *m, int16_t *i, int16_t *q, int *comp) {
    const int gate = m->gate;
    const int16_t *c = fmtx_coef + 12 * m->rpos;
    int64_t acc = 16384;
    for (int k = 0; k < 12; k++) acc += (int32_t)c[k] * m->hist[k];
    int v = fmtx_sat16(acc >> 15), vq = 0;
    if (m->p.am) {
        acc = 16384;
        for (int k = 0; k < 12; k++) acc += (int32_t)c[k] * m->histq[k];
        vq = fmtx_sat16(acc >> 15);
    }
    m->rpos += m->p.am ? 450 : 225;
    if (m->rpos >= 512) {
        m->rpos -= 512;
        memmove(m->hist, m->hist + 1, 11 * sizeof m->hist[0]);
        m->hist[11] = (int16_t)fmtx_emph(m, fmtx_encode(m));
        if (m->p.am) { memmove(m->histq, m->histq + 1, 11 * sizeof m->histq[0]); fmtx_vsb(m, m->hist[11], &m->hist[11], &m->histq[11]); }
    }
    if (comp) *comp = v;

    uint32_t vinc = (uint32_t)((int64_t)v * m->p.vgain);
    int32_t ainc = (int32_t)(((int64_t)(m->aacc >> 8) * m->p.again) >> (m->p.am ? 8 : 10));
    uint32_t sinc = (uint32_t)((int64_t)fmtx_sine[m->sph >> 22] * m->p.slevel);
    if (m->p.am) {
        const int32_t ss = fmtx_sine[m->sph >> 22] * m->p.slevel, sc = fmtx_sine[((m->sph >> 22) + 256) & 1023] * m->p.slevel;
        *i = (int16_t)(fmtx_sat12(m->p.center + ~vinc + (uint32_t)sc) * 16);
        *q = (int16_t)(fmtx_sat12((uint32_t)ss + 131073u + ~(uint32_t)((int64_t)vq * m->p.vgain)) * 16);
    }
    m->sph += m->p.sinc + (uint32_t)ainc;
    if (m->p.am) goto sound;
    *i = (int16_t)(fmtx_iq[((m->ph >> 20) + 1024) & 4095] * 16);
    *q = (int16_t)(fmtx_iq[m->ph >> 20] * 16);
    m->ph += m->p.center + vinc + sinc;
sound:
    if (!gate) return;
    m->aacc += m->a1 - m->a0;                           /* linear interpolation, 640 steps */
    if (++m->atick == (m->p.am ? 320 : 640)) {
        m->atick = 0;
        m->a0 = m->a1;
        if (m->ar != m->aw) m->a1 = m->aud[m->ar++ & 4095];
    }
}
#endif
