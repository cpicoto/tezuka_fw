// ============================================================================
// DVB-T2 receive DMA words of rtl/dvbt2_rx_core.v (C/C++)
// ============================================================================
// The T2 receive front end in the FPGA (P1 detection, guard interval sync,
// FFT, channel estimate from the P2 pilots, division by the channel) sends
// one record per OFDM symbol of a T2 frame. This header is the word format of
// that DMA stream, the functions that unpack it, and the small part of the
// equalizer that is left to software (dvbt2_rxword_equalize), after which the
// cells are what dvbt2_rx.h takes. It is the receive counterpart of
// dvbt2_symword.h. Full description, registers and limits:
// fpga/dvbt/docs/t2_rx_front_end.md.
//
// Every word is 32 bits, little endian (on the DMA: I = bits 15:0, Q = bits
// 31:16 of what was an IQ sample).
//
//   Symbol record, 1706 words
//     word 0        header: [31:20] 0xD2E, [19:17] 0, [16] P2 symbol,
//                   [15:12] number of P2 symbols in the channel estimate this
//                   symbol was divided by (1..8 in the P2 symbols, then 8),
//                   [11:0] index of the symbol in its T2 frame (0 = first P2)
//     word 1 + k    carrier k = 0..1704, at frequency (k - 852) / T_U:
//                   [11:0] I, [23:12] Q, signed: the carrier divided by the
//                   channel estimate, pilots included. The scale is roughly
//                   600 to 1000 per unit of cell amplitude (it depends on the
//                   number of P2 symbols in the estimate) and the phase is
//                   that of the estimate: dvbt2_rxword_equalize() removes both.
//                   [31:24] CSI: log2 of the channel power at this carrier in
//                   quarter octaves (0.75 dB steps), relative within the frame
//
// A frame is the records with index 0, 1, 2, ... after a P1 symbol. The FPGA
// does not know the frame length or anything else about the signal: it counts
// on until the next P1, software takes the symbols L1 says the frame has.
//
// Software's part, per record: dvbt2_rxword_unpack(), dvbt2_rxword_equalize()
// (one complex factor and one phase slope from the pilots of the symbol, and
// the noise on those pilots), dvbt2_symbol_cells(). Then dvbt2_rx_l1() on the
// 8 P2 symbols and dvbt2_rx_frame() on the frame, with dvbt2_rxword_n0().
// ============================================================================

#ifndef DVBT2_RXWORD_H
#define DVBT2_RXWORD_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "dvbt2_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DVBT2_RXWORD_MAGIC      0xD2Eu
#define DVBT2_RXWORD_RECORD     (1 + DVBT2_K_TOTAL)     // words per symbol record

// Single precision loops for the vector unit: 32-bit ARM compilers use NEON for floating point only
// where they may ignore denormals, which do not matter here
#if defined(__arm__) && defined(__GNUC__) && !defined(__clang__)
#define DVBT2_VEC_FN __attribute__((noinline, optimize("O3", "unsafe-math-optimizations")))
#else
#define DVBT2_VEC_FN
#endif

typedef struct {
    int sym;            // index of the symbol in its T2 frame
    int is_p2;          // 1 = P2 symbol
    int p2_used;        // P2 symbols in the channel estimate the FPGA used for this symbol
} dvbt2_rxword_info_t;

static inline int dvbt2_rxword_is_header(uint32_t w) {
    return (w >> 20) == DVBT2_RXWORD_MAGIC && ((w >> 17) & 7u) == 0;
}

// A header with all its fields as the core sets them, for finding one among the words of carriers
static inline int dvbt2_rxword_is_header_strict(uint32_t w) {
    const uint32_t sym = w & 0xfffu, used = (w >> 12) & 0xfu;
    if (!dvbt2_rxword_is_header(w) || ((w >> 16) & 1u) != (sym < DVBT2_N_P2)) return 0;
    return sym < DVBT2_N_P2 ? used >= 1 && used <= 8 : used == 8;
}

static inline int dvbt2_rxword_s12(uint32_t v) {
    v &= 0xfffu;
    return (v & 0x800u) ? (int)v - 4096 : (int)v;
}

// Unpack one record (DVBT2_RXWORD_RECORD words). `car` receives the 1705 carriers as sent
// (scale 1/1024, not yet corrected), `csi` their CSI bytes. Returns 0, or -1 when rec[0] is
// not a record header.
DVBT2_VEC_FN static void dvbt2_rxword_unpack_cells(const uint32_t* w, float* car, uint8_t* csi) {
    for (int k = 0; k < DVBT2_K_TOTAL; k++) {
        car[2 * k] = (float)((int32_t)(w[k] << 20) >> 20) * (1.0f / 1024.0f);
        car[2 * k + 1] = (float)((int32_t)(w[k] << 8) >> 20) * (1.0f / 1024.0f);
    }
    for (int k = 0; k < DVBT2_K_TOTAL; k++) csi[k] = (uint8_t)(w[k] >> 24);
}

static inline int dvbt2_rxword_unpack(const uint32_t* rec, dvbt2_cf* car, uint8_t* csi, dvbt2_rxword_info_t* info) {
    if (!dvbt2_rxword_is_header(rec[0])) return -1;
    dvbt2_rxword_unpack_cells(rec + 1, &car[0].re, csi);
    if (info) {
        info->sym = (int)(rec[0] & 0xfffu);
        info->is_p2 = (int)((rec[0] >> 16) & 1u);
        info->p2_used = (int)((rec[0] >> 12) & 0xfu);
    }
    return 0;
}

// Channel power of a carrier, linear, relative within the frame
static inline float dvbt2_rxword_csi(uint8_t csi) {
    static const float frac[4] = {1.0f, 1.1892071f, 1.4142136f, 1.6817928f};
    const uint32_t e = (uint32_t)(127 + (csi >> 2)) << 23; // 2^(csi >> 2)
    float p;
    memcpy(&p, &e, sizeof p);
    return frac[csi & 3] * p;
}

// A frame layout that will do until L1 is decoded: the P2 symbols, which carry L1, are the
// same for every 2K SISO signal. Returns 0.
static inline int dvbt2_rxword_probe(dvbt2_frame_t* f) {
    dvbt2_cfg_t c;
    memset(&c, 0, sizeof c);
    c.pp = 4;
    c.num_t2_frames = 2;
    c.data_symbols = 16;
    c.fec_blocks = 1;
    return dvbt2_frame_init(f, &c);
}

// gain * exp(-j theta (k - 852)) at every 16th carrier (re, im), for DVBT2_K_TOTAL carriers, and
// exp(-j theta i), i = 0..15: their product is the rotation of any carrier
#define DVBT2_ROT_N ((DVBT2_K_TOTAL + 15) / 16)
typedef struct { float far_[2 * DVBT2_ROT_N], near_[32]; } dvbt2_rot_t;

static inline void dvbt2_rot_set(dvbt2_rot_t* r, double theta, double gr, double gi) {
    double c = cos(theta), s = -sin(theta), re = 1, im = 0, t;
    int i;
    for (i = 0; i < 16; i++) {
        r->near_[2 * i] = (float)re;
        r->near_[2 * i + 1] = (float)im;
        t = re * c - im * s;
        im = re * s + im * c;
        re = t;
    }
    c = re; // 16 carriers on
    s = im;
    re = cos(theta * 852.0);
    im = sin(theta * 852.0);
    t = re * gr - im * gi;
    im = re * gi + im * gr;
    re = t;
    for (i = 0; i < DVBT2_ROT_N; i++) {
        r->far_[2 * i] = (float)re;
        r->far_[2 * i + 1] = (float)im;
        t = re * c - im * s;
        im = re * s + im * c;
        re = t;
    }
}

DVBT2_VEC_FN static void dvbt2_rot_apply(const dvbt2_rot_t* r, float* car) {
    int b, i;
    for (b = 0; b < DVBT2_ROT_N; b++) {
        const float fr = r->far_[2 * b], fi = r->far_[2 * b + 1];
        const int n = b == DVBT2_ROT_N - 1 ? DVBT2_K_TOTAL - 16 * b : 16;
        float* x = car + 32 * b;
        for (i = 0; i < n; i++) {
            const float nr = r->near_[2 * i], ni = r->near_[2 * i + 1];
            const float gr = fr * nr - fi * ni, gi = fr * ni + fi * nr;
            const float re = x[2 * i], im = x[2 * i + 1];
            x[2 * i] = re * gr - im * gi;
            x[2 * i + 1] = re * gi + im * gr;
        }
    }
}

// Software's part of the equalizer, for the carriers of symbol `sym` as unpacked: finds the
// complex factor c and the phase slope theta (radians per carrier, the drift of the FFT window
// against the P2 symbols: slope * 2048 / 2 pi samples) for which the pilots of the symbol are
// c * reference * exp(j theta (k - 852)), weighted by the channel power, and takes both out of
// all 1705 carriers. After it the data cells have unit mean power.
//   f       layout of the signal (dvbt2_rx_layout), or the probe layout for the P2 symbols
//   theta   in: the slope of the previous symbol of the frame (set to 0 before symbol 0), which
//           makes large drifts unambiguous; out: the slope of this symbol
//   cpe     out (may be 0): phase of c, the common phase of the symbol
//   noise   out: sum over the pilots of |cell - reference|^2
// Returns the number of pilots in that sum. For the P2 symbols the sum is biased low (their
// pilots are in the channel estimate); take the noise of the data symbols.
static inline int dvbt2_rxword_equalize(const dvbt2_frame_t* f, int sym, dvbt2_cf* car, const uint8_t* csi,
                                        float* theta, float* cpe, double* noise) {
    const uint8_t* map;
    uint16_t at[DVBT2_K_TOTAL]; // the pilots: carrier and reference
    float ref[DVBT2_K_TOTAL];
    dvbt2_rot_t rot;
    float s[2][2] = {{0, 0}, {0, 0}}, wk[2] = {0, 0}, ww[2] = {0, 0}, sum = 0;
    double d, c0, s0, c1, s1, cr, ci, den, m[2] = {0, 0};
    int i, k, n = 0, pn = f->pn[sym];
    if (sym < DVBT2_N_P2)
        map = f->map_p2;
    else if (f->n_fc && sym == f->symbols - 1)
        map = f->map_fc;
    else
        map = f->map_data[sym % f->dy];
    for (k = 0; k < DVBT2_K_TOTAL; k++) {
        float a;
        if (map[k] == DVBT2_CAR_DATA) continue;
        switch (map[k]) {
        case DVBT2_CAR_P2: a = f->p2_amp; break;
        case DVBT2_CAR_SCATTERED: a = f->sp_amp; break;
        case DVBT2_CAR_CONTINUAL: a = f->cp_amp; break;
        default: continue;
        }
        at[n] = (uint16_t)k;
        ref[n++] = (f->prbs[k] ^ pn) ? -a : a;
    }
    // the pilots of each half of the band, without the slope of the previous symbol
    dvbt2_rot_set(&rot, (double)*theta, 1, 0);
    for (i = 0; i < n; i++) {
        const int h = at[i] >= 852;
        const float *fa = &rot.far_[2 * (at[i] >> 4)], *ne = &rot.near_[2 * (at[i] & 15)];
        const float gr = fa[0] * ne[0] - fa[1] * ne[1], gi = fa[0] * ne[1] + fa[1] * ne[0];
        const float re = car[at[i]].re, im = car[at[i]].im;
        const float wa = dvbt2_rxword_csi(csi[at[i]]) * ref[i], wp = wa * ref[i];
        s[h][0] += wa * (re * gr - im * gi);
        s[h][1] += wa * (re * gi + im * gr);
        ww[h] += wp;
        wk[h] += wp * (float)((int)at[i] - 852);
    }
    if (ww[0] > 0 && ww[1] > 0) {
        m[0] = (double)wk[0] / ww[0];
        m[1] = (double)wk[1] / ww[1];
        d = atan2((double)s[1][1] * s[0][0] - (double)s[1][0] * s[0][1], (double)s[1][0] * s[0][0] + (double)s[1][1] * s[0][1]) /
            (m[1] - m[0]);
    } else {
        d = 0;
    }
    c0 = cos(d * m[0]);
    s0 = sin(d * m[0]);
    c1 = cos(d * m[1]);
    s1 = sin(d * m[1]);
    cr = s[0][0] * c0 + s[0][1] * s0 + s[1][0] * c1 + s[1][1] * s1;
    ci = s[0][1] * c0 - s[0][0] * s0 + s[1][1] * c1 - s[1][0] * s1;
    den = (double)ww[0] + ww[1];
    if (den > 0) { cr /= den; ci /= den; }
    den = cr * cr + ci * ci;
    if (!(den > 0)) { cr = 1; ci = 0; den = 1; }
    // the whole slope and 1 / c out of every carrier; noise on the pilots
    dvbt2_rot_set(&rot, (double)*theta + d, cr / den, -ci / den);
    dvbt2_rot_apply(&rot, &car[0].re);
    for (i = 0; i < n; i++) {
        const float er = car[at[i]].re - ref[i], ei = car[at[i]].im;
        sum += er * er + ei * ei;
    }
    *noise = sum;
    *theta += (float)d;
    if (cpe) *cpe = (float)atan2(ci, cr);
    return n;
}

// ---- The same equalizer for the receive daemon: from the words of a record straight to integer
// cells (re in bits 15:0, im in bits 31:16, DVBT2_EQ_ONE = 1.0), with the lists of pilots and data
// carriers made once. The estimate is the arithmetic of dvbt2_rxword_equalize(). ----
#define DVBT2_EQ_ONE 4096

typedef struct {
    int n, nd;                      // pilots, data carriers
    uint16_t at[DVBT2_K_TOTAL];     // the pilots: carrier and reference (for pn = 0)
    uint16_t data[DVBT2_K_TOTAL];   // the data carriers
    float ref[DVBT2_K_TOTAL];
} dvbt2_carriers_t;

typedef struct { dvbt2_carriers_t p2, fc, data[4]; } dvbt2_carrier_lists_t;

static inline void dvbt2_carriers_set(const dvbt2_frame_t* f, const uint8_t* map, dvbt2_carriers_t* c) {
    c->n = c->nd = 0;
    for (int k = 0; k < DVBT2_K_TOTAL; k++) {
        float a;
        switch (map[k]) {
        case DVBT2_CAR_DATA: c->data[c->nd++] = (uint16_t)k; continue;
        case DVBT2_CAR_P2: a = f->p2_amp; break;
        case DVBT2_CAR_SCATTERED: a = f->sp_amp; break;
        case DVBT2_CAR_CONTINUAL: a = f->cp_amp; break;
        default: continue;
        }
        c->at[c->n] = (uint16_t)k;
        c->ref[c->n++] = f->prbs[k] ? -a : a;
    }
}

static inline void dvbt2_carrier_lists_set(const dvbt2_frame_t* f, dvbt2_carrier_lists_t* c) {
    dvbt2_carriers_set(f, f->map_p2, &c->p2);
    if (f->n_fc) dvbt2_carriers_set(f, f->map_fc, &c->fc);
    for (int i = 0; i < f->dy && i < 4; i++) dvbt2_carriers_set(f, f->map_data[i], &c->data[i]);
}

static inline const dvbt2_carriers_t* dvbt2_carriers_of(const dvbt2_frame_t* f, const dvbt2_carrier_lists_t* c, int sym) {
    if (sym < DVBT2_N_P2) return &c->p2;
    return f->n_fc && sym == f->symbols - 1 ? &c->fc : &c->data[sym % f->dy];
}

// Every carrier times its factor of `r`, which holds the gain times 2^shift
DVBT2_VEC_FN static void dvbt2_rot_words(const dvbt2_rot_t* r, int shift, const uint32_t* w, int16_t* out) {
    const int32_t half = 1 << (shift - 1);
    for (int b = 0; b < DVBT2_ROT_N; b++) {
        const float fr = r->far_[2 * b], fi = r->far_[2 * b + 1];
        const uint32_t* x = w + 16 * b;
        int16_t* o = out + 32 * b;
        int32_t gr[16], gi[16];
        for (int i = 0; i < 16; i++) {
            const float nr = r->near_[2 * i], ni = r->near_[2 * i + 1];
            gr[i] = (int32_t)(fr * nr - fi * ni + 65536.5f) - 65536;
            gi[i] = (int32_t)(fr * ni + fi * nr + 65536.5f) - 65536;
        }
        for (int i = 0; i < 16; i++) {  // the last block has 9 carriers: both buffers have room for 16
            const int32_t re = (int32_t)(x[i] << 20) >> 20, im = (int32_t)(x[i] << 8) >> 20;
            int32_t a = (re * gr[i] - im * gi[i] + half) >> shift, c = (re * gi[i] + im * gr[i] + half) >> shift;
            a = a > 32767 ? 32767 : a; a = a < -32767 ? -32767 : a;
            c = c > 32767 ? 32767 : c; c = c < -32767 ? -32767 : c;
            o[2 * i] = (int16_t)a;
            o[2 * i + 1] = (int16_t)c;
        }
    }
}

#define DVBT2_EQ_CARRIERS (16 * DVBT2_ROT_N)    // size of the buffers: the carriers, and up to the next 16

// Carriers w[0..DVBT2_K_TOTAL) of a record (its words from 1 on; readable up to DVBT2_EQ_CARRIERS) to
// out[0..DVBT2_EQ_CARRIERS). `c`: the carriers of the symbol, `pn` its f->pn. theta, noise and the
// result as dvbt2_rxword_equalize().
static inline int dvbt2_rxword_equalize_words(const dvbt2_carriers_t* c, int pn, const uint32_t* w, float* theta, uint32_t* out, double* noise) {
    const int n = c->n;
    const float flip = pn ? -1.0f : 1.0f, scale = 1.0f / 1024.0f;
    int16_t* o = (int16_t*)(void*)out;
    dvbt2_rot_t rot;
    float s[2][2] = {{0, 0}, {0, 0}}, wk[2] = {0, 0}, ww[2] = {0, 0}, sum = 0;
    double d = 0, c0, s0, c1, s1, cr, ci, den, big, m[2] = {0, 0};
    int i, shift;
    dvbt2_rot_set(&rot, (double)*theta, 1, 0);
    for (i = 0; i < n; i++) {
        const int at = c->at[i], h = at >= 852;
        const uint32_t v = w[at];
        const float *fa = &rot.far_[2 * (at >> 4)], *ne = &rot.near_[2 * (at & 15)];
        const float gr = fa[0] * ne[0] - fa[1] * ne[1], gi = fa[0] * ne[1] + fa[1] * ne[0];
        const float re = (float)((int32_t)(v << 20) >> 20) * scale, im = (float)((int32_t)(v << 8) >> 20) * scale;
        const float ref = c->ref[i] * flip, wa = dvbt2_rxword_csi((uint8_t)(v >> 24)) * ref, wp = wa * ref;
        s[h][0] += wa * (re * gr - im * gi);
        s[h][1] += wa * (re * gi + im * gr);
        ww[h] += wp;
        wk[h] += wp * (float)(at - 852);
    }
    if (ww[0] > 0 && ww[1] > 0) {
        m[0] = (double)wk[0] / ww[0];
        m[1] = (double)wk[1] / ww[1];
        d = atan2((double)s[1][1] * s[0][0] - (double)s[1][0] * s[0][1], (double)s[1][0] * s[0][0] + (double)s[1][1] * s[0][1]) /
            (m[1] - m[0]);
    }
    c0 = cos(d * m[0]);
    s0 = sin(d * m[0]);
    c1 = cos(d * m[1]);
    s1 = sin(d * m[1]);
    cr = s[0][0] * c0 + s[0][1] * s0 + s[1][0] * c1 + s[1][1] * s1;
    ci = s[0][1] * c0 - s[0][0] * s0 + s[1][1] * c1 - s[1][0] * s1;
    den = (double)ww[0] + ww[1];
    if (den > 0) { cr /= den; ci /= den; }
    den = cr * cr + ci * ci;
    if (!(den > 0)) { cr = 1; ci = 0; den = 1; }
    // the whole slope and 1 / c out of every carrier. The factors have 15 bits: the carriers have 12
    cr *= (double)DVBT2_EQ_ONE / 1024.0 / den;
    ci *= (double)DVBT2_EQ_ONE / 1024.0 / den;
    big = fabs(cr) + fabs(ci);
    for (shift = 13; shift > 1 && big * (double)(1 << shift) > 32000.0; shift--) {}
    if (big * 2.0 > 32000.0) { cr *= 16000.0 / big; ci *= 16000.0 / big; } // no signal
    dvbt2_rot_set(&rot, (double)*theta + d, cr * (double)(1 << shift), -ci * (double)(1 << shift));
    dvbt2_rot_words(&rot, shift, w, o);
    for (i = 0; i < n; i++) {
        const int at = c->at[i];
        const float er = (float)o[2 * at] * (1.0f / DVBT2_EQ_ONE) - c->ref[i] * flip, ei = (float)o[2 * at + 1] * (1.0f / DVBT2_EQ_ONE);
        sum += er * er + ei * ei;
    }
    *noise = sum;
    *theta += (float)d;
    return n;
}

// Noise variance per real dimension of the equalized cells (the n0 of dvbt2_rx_frame) from the
// noise sums and pilot counts of the data and frame closing symbols of one frame. Returns
// `fallback` when there is nothing to go by.
static inline float dvbt2_rxword_n0(double noise_sum, long pilots, float fallback) {
    if (pilots <= 0) return fallback;
    return (float)(noise_sum / (double)pilots / 2.0);
}

#ifdef __cplusplus
}
#endif

#endif // DVBT2_RXWORD_H
