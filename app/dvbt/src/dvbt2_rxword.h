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

typedef struct {
    int sym;            // index of the symbol in its T2 frame
    int is_p2;          // 1 = P2 symbol
    int p2_used;        // P2 symbols in the channel estimate the FPGA used for this symbol
} dvbt2_rxword_info_t;

static inline int dvbt2_rxword_is_header(uint32_t w) {
    return (w >> 20) == DVBT2_RXWORD_MAGIC && ((w >> 17) & 7u) == 0;
}

static inline int dvbt2_rxword_s12(uint32_t v) {
    v &= 0xfffu;
    return (v & 0x800u) ? (int)v - 4096 : (int)v;
}

// Unpack one record (DVBT2_RXWORD_RECORD words). `car` receives the 1705 carriers as sent
// (scale 1/1024, not yet corrected), `csi` their CSI bytes. Returns 0, or -1 when rec[0] is
// not a record header.
static inline int dvbt2_rxword_unpack(const uint32_t* rec, dvbt2_cf* car, uint8_t* csi, dvbt2_rxword_info_t* info) {
    int k;
    if (!dvbt2_rxword_is_header(rec[0])) return -1;
    for (k = 0; k < DVBT2_K_TOTAL; k++) {
        uint32_t w = rec[1 + k];
        car[k].re = (float)dvbt2_rxword_s12(w) * (1.0f / 1024.0f);
        car[k].im = (float)dvbt2_rxword_s12(w >> 12) * (1.0f / 1024.0f);
        csi[k] = (uint8_t)(w >> 24);
    }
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
    return ldexpf(frac[csi & 3], csi >> 2);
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
    double s[2][2] = {{0, 0}, {0, 0}}, wk[2] = {0, 0}, ww[2] = {0, 0};
    double pr, pi_, sr, si, d, cr, ci, den, t, ir, ii;
    int k, n = 0, pn = f->pn[sym];
    if (sym < DVBT2_N_P2)
        map = f->map_p2;
    else if (f->n_fc && sym == f->symbols - 1)
        map = f->map_fc;
    else
        map = f->map_data[sym % f->dy];
    // pass 1: take out the slope of the previous symbol, sum the pilots of each half of the band
    pr = cos((double)*theta * 852.0);
    pi_ = sin((double)*theta * 852.0);
    sr = cos((double)*theta);
    si = -sin((double)*theta);
    for (k = 0; k < DVBT2_K_TOTAL; k++) {
        double a, w, vr = car[k].re * pr - car[k].im * pi_, vi = car[k].re * pi_ + car[k].im * pr;
        car[k].re = (float)vr;
        car[k].im = (float)vi;
        t = pr * sr - pi_ * si;
        pi_ = pr * si + pi_ * sr;
        pr = t;
        switch (map[k]) {
        case DVBT2_CAR_P2: a = f->p2_amp; break;
        case DVBT2_CAR_SCATTERED: a = f->sp_amp; break;
        case DVBT2_CAR_CONTINUAL: a = f->cp_amp; break;
        default: continue;
        }
        if (f->prbs[k] ^ pn) a = -a;
        w = dvbt2_rxword_csi(csi[k]);
        s[k >= 852][0] += w * a * vr;
        s[k >= 852][1] += w * a * vi;
        ww[k >= 852] += w * a * a;
        wk[k >= 852] += w * a * a * (k - 852);
    }
    if (ww[0] > 0 && ww[1] > 0) {
        wk[0] /= ww[0];
        wk[1] /= ww[1];
        d = atan2(s[1][1] * s[0][0] - s[1][0] * s[0][1], s[1][0] * s[0][0] + s[1][1] * s[0][1]) / (wk[1] - wk[0]);
    } else {
        d = 0;
    }
    cr = s[0][0] * cos(d * wk[0]) + s[0][1] * sin(d * wk[0]) + s[1][0] * cos(d * wk[1]) + s[1][1] * sin(d * wk[1]);
    ci = s[0][1] * cos(d * wk[0]) - s[0][0] * sin(d * wk[0]) + s[1][1] * cos(d * wk[1]) - s[1][0] * sin(d * wk[1]);
    den = ww[0] + ww[1];
    if (den > 0) { cr /= den; ci /= den; }
    den = cr * cr + ci * ci;
    if (den <= 0) { cr = 1; ci = 0; den = 1; }
    ir = cr / den;                 // 1 / c
    ii = -ci / den;
    // pass 2: the rest of the slope and 1 / c; noise on the pilots
    pr = cos(d * 852.0);
    pi_ = sin(d * 852.0);
    sr = cos(d);
    si = -sin(d);
    *noise = 0;
    for (k = 0; k < DVBT2_K_TOTAL; k++) {
        double a, gr = pr * ir - pi_ * ii, gi = pr * ii + pi_ * ir;
        double vr = car[k].re * gr - car[k].im * gi, vi = car[k].re * gi + car[k].im * gr;
        car[k].re = (float)vr;
        car[k].im = (float)vi;
        t = pr * sr - pi_ * si;
        pi_ = pr * si + pi_ * sr;
        pr = t;
        switch (map[k]) {
        case DVBT2_CAR_P2: a = f->p2_amp; break;
        case DVBT2_CAR_SCATTERED: a = f->sp_amp; break;
        case DVBT2_CAR_CONTINUAL: a = f->cp_amp; break;
        default: continue;
        }
        if (f->prbs[k] ^ pn) a = -a;
        *noise += (vr - a) * (vr - a) + vi * vi;
        n++;
    }
    *theta += (float)d;
    if (cpe) *cpe = (float)atan2(ci, cr);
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
