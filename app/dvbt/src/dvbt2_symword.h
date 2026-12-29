// ============================================================================
// DVB-T2 "symbol mode" DMA words for rtl/dvbt_tx_core.v (C/C++)
// ============================================================================
// In symbol mode (TX CTRL bit 14, CAP_VER bit 6) the transmit core takes every
// OFDM symbol ready-made: software sends the carriers, the FPGA does the IFFT,
// the guard interval, the edge window, the gain and the x3 interpolator. This
// header is the word format of that DMA stream and the functions that pack
// the output of dvbt2_frame.h into it. Full description, registers and limits:
// fpga/dvbt/docs/t2_symbol_mode.md.
//
// The stream is a sequence of records. Every word is 32 bits, little endian,
// the same layout as an IQ sample of the DMA: I in bits 15:0, Q in bits 31:16.
//
//   Symbol record, 1706 words
//     word 0        header: [31:16] 0xD25A, [15:12] 0, [11:0] index of the
//                   symbol in its T2 frame (0 = first P2 symbol)
//     word 1 + k    carrier k = 0..1704, at frequency (k - 852) / T_U:
//                   [15:0] I, [31:16] Q, signed, carrier value 1.0 = 12000
//
//   P1 record, 2049 words
//     word 0        header: [31:16] 0xD2C3, [15:12] 0, [11:0] number of
//                   symbol records since the previous P1 record, i.e. the
//                   P2 + data symbols of one T2 frame
//     word 1 + n    bin n = 0..2047 of the 2048-point spectrum of the P1
//                   samples, [15:0] I, [31:16] Q, at half scale
//
// The core sends a P1 record through the same IFFT as the symbols, with every
// one of the 2048 bins used, no guard interval and the output doubled. So the
// P1 is carried as its spectrum, not as raw samples: dvbt2_symword_pack_p1()
// takes the 2048 time-domain samples and does the transform. (A raw sample
// path would have to hold 2048 samples while the symbols around it are in
// the IFFT, and the core has no memory for that at the 1x rate.) The largest
// bin of a unit-power P1 is 42223 at full scale, more than 16 bits, hence
// the half scale and the doubling in the core.
//
// Levels. A signal of unit mean power (what dvbt2_frame.h and gr-dtv make:
// data cells of unit power, P1 of unit power) leaves the core at
// DVBT2_SYMWORD_OUT_RMS = 2011.5 LSB RMS with FFT_CFG 0x0AB4 and TX_GAIN 4096,
// symbols and P1 alike. The DVB-T modes of the same core give 2022 LSB.
// ============================================================================

#ifndef DVBT2_SYMWORD_H
#define DVBT2_SYMWORD_H

#include <math.h>
#include <stdint.h>

#include "dvbt2_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DVBT2_SYMWORD_MAGIC_SYM    0xD25AU  // symbol record (DVB-T uses 0xD7BF / 0xD7B7)
#define DVBT2_SYMWORD_MAGIC_P1     0xD2C3U  // P1 record
#define DVBT2_SYMWORD_INDEX_MASK   0x0FFFU  // header bits 11:0
#define DVBT2_SYMWORD_SYM_WORDS    (1 + DVBT2_K_TOTAL)  // 1706
#define DVBT2_SYMWORD_P1_WORDS     (1 + DVBT2_P1_LEN)   // 2049

// carrier value 1.0 (a data cell of unit power): the RMS of the DVB-T constellations in this core
#define DVBT2_SYMWORD_CARRIER_ONE  12000.0
// LSB at the core output for a time-domain sample of 1.0, FFT_CFG 0x0AB4 (IFFT sum / 256), TX_GAIN 4096
#define DVBT2_SYMWORD_OUT_RMS      (DVBT2_SYMWORD_CARRIER_ONE / (256.0 * DVBT2_IFFT_SCALE))
// P1 spectrum bin = DVBT2_SYMWORD_P1_BIN_ONE * sum over k of p1[k] exp(-j 2 pi n k / 2048)
#define DVBT2_SYMWORD_P1_BIN_ONE   (DVBT2_SYMWORD_CARRIER_ONE / (2.0 * DVBT2_FFT * DVBT2_IFFT_SCALE))

static inline uint32_t dvbt2_symword_hdr_sym(int sym_idx) {
    return (DVBT2_SYMWORD_MAGIC_SYM << 16) | ((uint32_t)sym_idx & DVBT2_SYMWORD_INDEX_MASK);
}

// `frame_symbols`: symbol records between two P1 records (dvbt2_frame_t.symbols)
static inline uint32_t dvbt2_symword_hdr_p1(int frame_symbols) {
    return (DVBT2_SYMWORD_MAGIC_P1 << 16) | ((uint32_t)frame_symbols & DVBT2_SYMWORD_INDEX_MASK);
}

// DMA words of one T2 frame: the P1 record and `frame_symbols` symbol records
static inline uint32_t dvbt2_symword_frame_words(int frame_symbols) {
    return (uint32_t)DVBT2_SYMWORD_P1_WORDS + (uint32_t)frame_symbols * (uint32_t)DVBT2_SYMWORD_SYM_WORDS;
}

// One I/Q word from two values already scaled to LSB. `*clipped` counts the values that did not fit.
static inline uint32_t dvbt2_symword_iq(double i, double q, int* clipped) {
    long vi = lrint(i), vq = lrint(q);
    if (vi > 32767) { vi = 32767; (*clipped)++; }
    if (vi < -32768) { vi = -32768; (*clipped)++; }
    if (vq > 32767) { vq = 32767; (*clipped)++; }
    if (vq < -32768) { vq = -32768; (*clipped)++; }
    return ((uint32_t)(uint16_t)(int16_t)vq << 16) | (uint32_t)(uint16_t)(int16_t)vi;
}

// One cell, a carrier value with 1.0 = DVBT2_SYMWORD_CARRIER_ONE. Single precision and a plain
// cast: this runs for every carrier of every symbol (5.5 million a second at 6 MHz), and lrint()
// on doubles was the largest single cost of the transmit chain
static inline uint32_t dvbt2_symword_cell(dvbt2_cf c, int* clipped) {
    const float one = (float)DVBT2_SYMWORD_CARRIER_ONE;
    float fi = one * c.re, fq = one * c.im;
    int vi = (int)(fi + (fi >= 0.0f ? 0.5f : -0.5f)), vq = (int)(fq + (fq >= 0.0f ? 0.5f : -0.5f));
    if (vi > 32767) { vi = 32767; (*clipped)++; }
    if (vi < -32768) { vi = -32768; (*clipped)++; }
    if (vq > 32767) { vq = 32767; (*clipped)++; }
    if (vq < -32768) { vq = -32768; (*clipped)++; }
    return ((uint32_t)(uint16_t)(int16_t)vq << 16) | (uint32_t)(uint16_t)(int16_t)vi;
}

// Symbol record of OFDM symbol `sym_idx` (0 = first P2) from the carriers of
// dvbt2_symbol_carriers(). Writes DVBT2_SYMWORD_SYM_WORDS words; returns the number of I or Q
// values that had to be clipped (0 for any T2 constellation and pilot boost: the largest
// value is 7/3, 28000).
static inline int dvbt2_symword_pack_symbol(int sym_idx, const dvbt2_cf* car, uint32_t* out) {
    int clipped = 0;
    out[0] = dvbt2_symword_hdr_sym(sym_idx);
    for (int k = 0; k < DVBT2_K_TOTAL; k++) out[1 + k] = dvbt2_symword_cell(car[k], &clipped);
    return clipped;
}

// P1 record from the 2048 time-domain samples of dvbt2_frame_t.p1 (unit mean power).
// `frame_symbols` goes in the header. Writes DVBT2_SYMWORD_P1_WORDS words; returns the number
// of clipped values (0 for a P1 of unit power). The P1 of a configuration never changes:
// pack it once and send the same words at the start of every frame.
static inline int dvbt2_symword_pack_p1(int frame_symbols, const dvbt2_cf* p1, uint32_t* out) {
    double re[DVBT2_P1_LEN], im[DVBT2_P1_LEN];
    const double pi = 3.14159265358979323846;
    int clipped = 0;
    // forward FFT (exponent -j), radix 2, in place
    for (int i = 0; i < DVBT2_P1_LEN; i++) {
        int j = 0;
        for (int b = 0; b < 11; b++) j |= ((i >> b) & 1) << (10 - b);
        re[j] = (double)p1[i].re;
        im[j] = (double)p1[i].im;
    }
    for (int len = 2; len <= DVBT2_P1_LEN; len <<= 1) {
        double ang = -2.0 * pi / (double)len, wr = cos(ang), wi = sin(ang);
        for (int i = 0; i < DVBT2_P1_LEN; i += len) {
            double cr = 1.0, ci = 0.0;
            for (int k = 0; k < len / 2; k++) {
                int a = i + k, b = a + len / 2;
                double xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr, t;
                re[b] = re[a] - xr;
                im[b] = im[a] - xi;
                re[a] += xr;
                im[a] += xi;
                t = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = t;
            }
        }
    }
    out[0] = dvbt2_symword_hdr_p1(frame_symbols);
    for (int n = 0; n < DVBT2_P1_LEN; n++)
        out[1 + n] = dvbt2_symword_iq(DVBT2_SYMWORD_P1_BIN_ONE * re[n], DVBT2_SYMWORD_P1_BIN_ONE * im[n], &clipped);
    return clipped;
}

#ifdef __cplusplus
}
#endif

#endif // DVBT2_SYMWORD_H
