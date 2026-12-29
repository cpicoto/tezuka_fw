/* fmfront.h -- bit-exact C model of the FM ATV FPGA receive front end (rtl/fmatv_rx_front.v).
 *
 * In:  raw AD936x IQ, 12-bit values in int16, at the interface rate (30.72 MS/s).
 * Out: one packed int16 pair per two input samples (15.36 MS/s), which the DMA delivers in place of IQ:
 *        I  video: FM discriminator, 47-tap low-pass (pass 4.6 MHz, 6.5 MHz sound -65 dB), decimated by 2.
 *           Signed, 1 LSB = 2^-17 turn per input sample (234.4 Hz at 30.72 MS/s), saturated.
 *        Q  bit 15: reserved (0).  bit 14: an audio sample is in bits 13..0.
 *           Audio: the sound subcarrier mixed to 0 Hz by an NCO, CIC (order 3, /80), CORDIC FM demodulator
 *           at rate/80, triangular 15-tap decimation to rate/640 (48 kHz at 30.72 MS/s).
 *           Signed 14 bits, 1 LSB = FMFRONT_AUDIO_HZ(rate) of subcarrier deviation (23.4 Hz at 30.72 MS/s).
 * AM ATV (am): the radio runs at 15.36 MS/s, 2.75 MHz above the picture carrier, with a Nyquist slope in the filter of
 * the radio chip (am_chip). One word per input sample, so the same number of words. A PLL holds the carrier phase; the part
 * of the signal in phase with it takes the place of the discriminator. 23-tap low-pass, sound 4.5 MHz, CIC /40.
 * Every operation is integer and matches the HDL bit for bit; sim/tb_fmatv_front.cpp checks that.
 */
#ifndef FMFRONT_H
#define FMFRONT_H
#include <stdint.h>
#include "fmfront_coef.h"
#include "fmfront_am.h"

#define FMFRONT_CIC_R 80
#define FMFRONT_AUDIO_SUM 8
#define FMFRONT_AUDIO_SHIFT 10
/* audio LSB in Hz of deviation: (phase LSB 2^-20 turn) x (rate/80) x 2^shift / (2 x 8 summed diffs) */
#define FMFRONT_AUDIO_HZ(rate) ((rate)/FMFRONT_CIC_R/1048576.0*(1 << FMFRONT_AUDIO_SHIFT)/(2.0*FMFRONT_AUDIO_SUM))
/* video LSB in turns per input sample */
#define FMFRONT_VIDEO_TURN (1.0/131072.0)

#define AM_CARRIER ((uint32_t)-768955733)  /* -2.75 / 15.36 turn */
#define AM_LAG 4                           /* samples from the phase to its correction, one less than it takes */
#define AM_PFI 0x3FFFFFFF

typedef struct {
    uint32_t nco_inc;          /* sound subcarrier / rate * 2^32 */
    int polarity;              /* +1 or -1 */
    uint32_t prev_phase;       /* 20-bit */
    int32_t hist[VLPF_TAPS];   /* discriminator, 18-bit, newest at index 0 */
    int odd;
    uint32_t nco;
    int64_t integ[3][2], comb[3][2];
    int cic_count;
    uint32_t a_prev_phase;
    int32_t a_sum, a_last_sum;
    int a_count;
    int am;                     /* 1: 4.5 MHz sound, 2: 5.5 MHz (PAL) */
    uint32_t pth, pinc; int32_t pfi;  /* AM: carrier phase; its frequency beside -2.75 MHz, 1/16 step */
    int32_t pq[AM_LAG]; unsigned pn;
    int audio_pending;         /* -1 = none, else the 14-bit sample */
} FmFront;

static inline void fmfront_init(FmFront *f, double rate, double subcarrier, int polarity) {
    for (unsigned k = 0; k < sizeof *f; k++) ((unsigned char *)f)[k] = 0;
    f->nco_inc = (uint32_t)(subcarrier/rate*4294967296.0+0.5);
    f->pinc = AM_CARRIER;
    f->polarity = polarity < 0 ? -1 : 1;
    f->audio_pending = -1;
}

static inline int32_t fmfront_sat(int64_t v, int bits) {
    int64_t hi = ((int64_t)1 << (bits-1))-1, lo = -hi-1;
    return (int32_t)(v > hi ? hi : v < lo ? lo : v);
}

/* sign-extend the low `bits` bits */
static inline int32_t fmfront_sx(uint32_t v, int bits) {
    uint32_t m = 1u << (bits-1);
    v &= (1u << bits)-1;
    return (int32_t)((v ^ m)-m);
}

/* CORDIC vectoring: phase of (x, y) as a 20-bit fraction of a turn. Inputs are 18-bit signed at most;
   the HDL keeps x and y in 21-bit registers (growth 1.647 x sqrt 2 < 2^2.3). */
static inline uint32_t fmfront_cordic_m(int32_t x, int32_t y, int32_t *mag) {
    uint32_t ph = 0;
    if (x < 0) { x = -x; y = -y; ph = 1u << (PHASE_BITS-1); }
    for (int i = 0; i < CORDIC_STAGES; i++) {
        int32_t dx = y >> i, dy = x >> i;
        if (y >= 0) { x += dx; y -= dy; ph += (uint32_t)cordic_atan[i]; }
        else        { x -= dx; y += dy; ph -= (uint32_t)cordic_atan[i]; }
    }
    *mag = x;                           /* 1.647 times the amplitude */
    return ph & ((1u << PHASE_BITS)-1);
}
static inline uint32_t fmfront_cordic(int32_t x, int32_t y) { int32_t m; return fmfront_cordic_m(x, y, &m); }

/* One input sample. Returns 1 and fills *vi, *vq on every second sample (the decimated output). */
static inline int fmfront_step(FmFront *f, int16_t i_in, int16_t q_in, int16_t *vi, int16_t *vq) {
    /* 1. clamp to 12 bits, scale up 4 bits for CORDIC resolution (16-bit), FM discriminator */
    int32_t x = fmfront_sat(i_in, 12) * 16, y = fmfront_sat(q_in, 12) * 16;
    int32_t mag;
    uint32_t ph = fmfront_cordic_m(x, y, &mag);
    int32_t d20 = fmfront_sx(ph-f->prev_phase, PHASE_BITS);
    f->prev_phase = ph;
    int32_t d = (d20 >> 2) * f->polarity;                       /* 18-bit, 2^-18 turn */
    if (f->am) {
        const uint32_t e = ((ph-(f->pth >> 12)) >> 10) & 1023u;
        d = (int32_t)(((int64_t)mag*front_sine[(e+256) & 1023]) >> 15) * f->polarity;
        const int32_t q = f->pq[f->pn % AM_LAG];
        f->pq[f->pn++ % AM_LAG] = (int32_t)(((int64_t)mag*front_sine[e]) >> 15);
        f->pth += f->pinc;
        f->pinc = AM_CARRIER + (uint32_t)(f->pfi >> 4) + ((uint32_t)q << 8);
        f->pfi += q*4;
        if (f->pfi > AM_PFI) f->pfi = AM_PFI; else if (f->pfi < -AM_PFI) f->pfi = -AM_PFI;
    }
    if (d > 131071) d = 131071;                                 /* -(-2^17) overflows 18 bits */
    /* 2. video: shift into the history; on odd samples compute the symmetric FIR */
    for (int k = VLPF_TAPS-1; k > 0; k--) f->hist[k] = f->hist[k-1];
    f->hist[0] = d;
    int out = 0;
    if (f->am) {
        const int32_t *h = f->am == 2 ? am_vlpf_pal : am_vlpf;
        int64_t acc = (int64_t)f->hist[11]*h[11];
        for (int k = 0; k < 11; k++) acc += (int64_t)(f->hist[k]+f->hist[22-k])*h[k];
        *vi = (int16_t)fmfront_sat((acc + (1 << 17)) >> 18, 16);
        out = 1;
    } else if (f->odd) {
        int64_t acc = 0;
        for (int k = 0; k < VLPF_TAPS/2; k++)
            acc += (int64_t)(f->hist[k]+f->hist[VLPF_TAPS-1-k]) * vlpf_coef[k];
        acc += (int64_t)f->hist[VLPF_TAPS/2] * vlpf_coef[VLPF_TAPS/2];
        /* 2^-18 turn x 2^17 coefficient scale -> 2^-17 turn: shift 18 with rounding */
        *vi = (int16_t)fmfront_sat((acc + (1 << 17)) >> 18, 16);
        out = 1;
    }
    f->odd ^= 1;
    /* 3. sound: mix the discriminator with the NCO (cos, -sin), 16-bit table, keep 19 bits */
    unsigned idx = f->nco >> (32-SINE_BITS);
    int32_t c = front_sine[(idx+(1u << (SINE_BITS-2))) & ((1u << SINE_BITS)-1)], s = front_sine[idx];
    f->nco += f->nco_inc;
    int64_t mix[2] = {((int64_t)d*c) >> 15, -(((int64_t)d*s) >> 15)};
    /* 4. CIC order 3, decimate by 80 */
    for (int q = 0; q < 2; q++) {
        f->integ[0][q] += mix[q];
        f->integ[1][q] += f->integ[0][q];
        f->integ[2][q] += f->integ[1][q];
    }
    if (++f->cic_count == (f->am ? FMFRONT_CIC_R/2 : FMFRONT_CIC_R)) {
        f->cic_count = 0;
        int32_t z[2];
        for (int q = 0; q < 2; q++) {
            int64_t v = f->integ[2][q];
            for (int st = 0; st < 3; st++) { int64_t prev = f->comb[st][q]; f->comb[st][q] = v; v -= prev; }
            z[q] = fmfront_sat(v >> (f->am ? 16 : 19), 16);                    /* CIC gain 80^3 ~ 2^19 */
        }
        /* 5. FM demodulator on the subcarrier, sum 8 phase steps, triangular pair -> 48 kHz */
        uint32_t ap = fmfront_cordic(z[0], z[1]);
        f->a_sum += fmfront_sx(ap-f->a_prev_phase, PHASE_BITS);
        f->a_prev_phase = ap;
        if (++f->a_count == FMFRONT_AUDIO_SUM) {
            f->a_count = 0;
            f->audio_pending = fmfront_sat((int64_t)(f->a_sum+f->a_last_sum) >> FMFRONT_AUDIO_SHIFT, 14) & 0x3FFF;
            f->a_last_sum = f->a_sum;
            f->a_sum = 0;
        }
    }
    if (out) {
        if (f->audio_pending >= 0) { *vq = (int16_t)(0x4000 | f->audio_pending); f->audio_pending = -1; }
        else *vq = 0;
    }
    return out;
}

#endif
