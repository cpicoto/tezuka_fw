// dvbt2_offset.h - how far a narrow DVB-T2 channel is off frequency (issue 100)
//
// The FPGA finds the fraction of a carrier; the whole carriers are software's (dvbt2_search.h), which tries
// one after the other and waits for L1 each time, a T2 frame or two. In a channel of 32 kHz (no longer offered) a carrier is 18 Hz
// and a frame up to 2 s: 1 ppm at 1265 MHz is 71 carriers, and trying them would take minutes.
//
// But the records of the front end show the offset at once. They hold the 1705 carriers where the signal should
// be. With the signal d carriers too high the lowest d of them are empty, too low the highest. The equalizer
// divided by a channel estimate that means nothing at a wrong offset, but it also gives the power of that
// estimate (CSI): the product is the received power. Averaged over some symbols, the edge is where the power
// steps from the noise to the signal: the most likely place for two levels of exponentially distributed power.
//
// At a wrong offset the channel estimate is small, and four in ten carriers are more than the 12 bits of the record
// can hold. Such a value says that the power is at least that much. So the mean of a group of carriers is the sum of
// all of them, over the number of those that fitted (censored samples of an exponential distribution).
//
// One estimate reaches T2_OFFS_REACH carriers to each side, as far as enough of the signal is left in the
// receiver's filter. Farther offsets need the LO on another place first: t2_offs_next().
//
// Header-only, no hardware access: host-tested by test/tb_t2_offset.c.
#ifndef DVBT2_OFFSET_H
#define DVBT2_OFFSET_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#define T2_OFFS_K      1705
#define T2_OFFS_MIN_N  24       // symbols for an estimate
#define T2_OFFS_MAX_N  48       // then a new one begins
#define T2_OFFS_REACH  900      // carriers
#define T2_OFFS_NEAR   64       // carriers compared on each side of an edge
#define T2_OFFS_EMPTY  0.55     // power beside the signal, as a part of that in it, at most (2.6 dB: SNR -0.9 dB)
#define T2_OFFS_SURE   20.0     // log likelihood by which an offset must beat none at all
#define T2_OFFS_STEP   1000.0   // carriers between two places of the LO

typedef struct {
    float p[T2_OFFS_K];     // sum of the power
    float u[T2_OFFS_K];     // values in it that fitted into 12 bits
    int n;                  // symbols
} t2_offs_t;

static inline void t2_offs_reset(t2_offs_t* o) { memset(o, 0, sizeof(*o)); }

// One symbol record of the front end (dvbt2_rxword.h), header included
static inline void t2_offs_record(t2_offs_t* o, const uint32_t* rec) {
    static const float frac[4] = {1.0f, 1.1892071f, 1.4142136f, 1.6817928f};
    float p[T2_OFFS_K], sum = 0.0f;
    uint8_t fits[T2_OFFS_K];
    int nf = 0;
    if (o->n >= T2_OFFS_MAX_N) t2_offs_reset(o);
    for (int k = 0; k < T2_OFFS_K; k++) {
        const uint32_t w = rec[1 + k], csi = w >> 24;
        const int i = (int32_t)(w << 20) >> 20, q = (int32_t)(w << 8) >> 20;
        p[k] = ldexpf((float)(i * i + q * q) * frac[csi & 3], (int)(csi >> 2) - 20);
        fits[k] = i > -2047 && i < 2047 && q > -2047 && q < 2047;
        nf += fits[k];
        sum += p[k];
    }
    if (!(sum > 0.0f) || nf < T2_OFFS_K / 8) return;
    const float g = (float)nf / sum;            // every symbol counts the same
    for (int k = 0; k < T2_OFFS_K; k++) {
        o->p[k] += p[k] * g;
        o->u[k] += (float)fits[k];
    }
    o->n++;
}

// The offset in carriers, positive: the signal is too high. 0 with less than T2_OFFS_SURE to say otherwise.
// Only the T2_OFFS_NEAR carriers on each side of a supposed edge are compared: over the whole channel the power
// changes too, by 2 dB from the middle to the ends (the droop of the CIC filters), which is not an edge.
static inline int t2_offs_find(const t2_offs_t* o, double* sure) {
    double c[T2_OFFS_K + 1], u[T2_OFFS_K + 1], best = 0.0;
    int d = 0;
    if (sure) *sure = 0.0;
    if (o->n < 1) return 0;
    c[0] = u[0] = 0.0;
    for (int k = 0; k < T2_OFFS_K; k++) {
        c[k + 1] = c[k] + (double)o->p[k] + 1e-9;
        u[k + 1] = u[k] + (double)o->u[k];
    }
    for (int e = 1; e <= T2_OFFS_REACH; e++) {
        const int m = e < T2_OFFS_NEAR ? e : T2_OFFS_NEAR, r = T2_OFFS_K - e;
        for (int side = 0; side < 2; side++) {
            const int o0 = side ? r : e - m, i0 = side ? r - T2_OFFS_NEAR : e;
            const double out = c[o0 + m] - c[o0], in = c[i0 + T2_OFFS_NEAR] - c[i0];
            const double uo = u[o0 + m] - u[o0], ui = u[i0 + T2_OFFS_NEAR] - u[i0];
            if (uo < 1.0 || ui < 1.0 || out * ui > T2_OFFS_EMPTY * in * uo) continue;
            // and everything outside against everything inside: a weak or a strong spot of the channel estimate can
            // look like an edge, but only near by
            const double all = side ? c[T2_OFFS_K] - c[r] : c[e], ua = side ? u[T2_OFFS_K] - u[r] : u[e];
            if (all * (u[T2_OFFS_K] - ua) > T2_OFFS_EMPTY * (c[T2_OFFS_K] - all) * ua) continue;
            const double l = (uo + ui) * log((out + in) / (uo + ui)) - uo * log(out / uo) - ui * log(in / ui);
            if (l > best) { best = l; d = side ? -e : e; }
        }
    }
    if (sure) *sure = best;
    return best >= T2_OFFS_SURE ? d : 0;
}

// The places of the LO, as offsets in Hz from the tuned frequency: start, then outwards to both sides of it up
// to max_hz, then start again. n counts them and begins at 0. Returns 1 when *hz is another place than before.
static inline int t2_offs_next(int* n, double start_hz, double step_hz, double max_hz, double* hz) {
    const double was = *hz;
    for (;;) {
        const int k = ++*n;
        const double d = step_hz * (double)((k + 1) / 2), o = start_hz + ((k & 1) ? d : -d);
        if (fabs(o) <= max_hz) { *hz = o; break; }
        if (start_hz + d > max_hz && start_hz - d < -max_hz) { *n = 0; *hz = start_hz; break; }
    }
    return *hz != was;
}

// Factor for the times of dvbt2_search.h in a narrow channel of `fs` samples/s: 40 symbols for the guard
// interval (it locks in about 10), six times that for a frame whose L1 can be tried (the longest is about 35 symbols)
static inline double t2_offs_slow(double fs) { return fs > 0.0 ? 40.0 * 2112.0 / (0.2 * fs) : 1.0; }

#endif // DVBT2_OFFSET_H
