// dvbt_afc.h - finding a narrow channel that is off frequency (issue 99)
//
// The FPGA looks for the carrier offset over 32 carriers to each side. In a narrow channel that is little:
// 5.9 kHz at 333 kHz, 1.1 kHz at 62.5 kHz. Two boards differ by more (measured: 13 ppm, 16.6 kHz at 1265 MHz).
// gi_sync locks at any offset, since the cyclic prefix is correlated with itself, but the equalizer does not.
// So with gi_sync locked and no equalizer lock for RX_AFC_SYMS symbols, the receive LO moves by RX_AFC_STEP
// carriers and the core starts again. The tries begin at the offset of the last lock and go outwards to both
// sides of it, up to RX_AFC_PPM from the nominal frequency; then the round ends and the guard interval
// search has its turn.
//
// An equalizer lock is not yet the signal: beside a signal, at an offset where only a part of it is in the
// channel, the equalizer can lock on what looks like pilots (seen at 32 kHz, an older width, 1404 carriers off, MER 6 dB, for
// ever). So a lock must bring TPS or packets within RX_AFC_SURE symbols, or the search goes on. But first the
// core starts once more on the same offset: now and then it takes the right signal for one carrier beside where
// it is (MER 3 dB, no TPS), and does not the next time. A second lock on the same carrier is no signal.
//
// Header-only, no hardware access: host-tested by test/tb_afc.c.
#ifndef DVBT_AFC_H
#define DVBT_AFC_H

#include <math.h>

#define RX_AFC_PPM    25.0   // furthest offset tried, either way
#define RX_AFC_STEP   50.0   // carriers per step: neighbouring tries overlap by 14 of 64 carriers
#define RX_AFC_SYMS   55.0   // symbols a try gets
#define RX_AFC_MIN_S  0.4    // and at least this long (the receiver looks every 50 ms)
#define RX_AFC_SURE   200.0  // symbols a lock gets to bring a TPS frame (68 symbols, up to two to have a whole one)
#define RX_AFC_SURE_S 1.5    // and at least this long

typedef struct {
    double start_hz;   // offset the round began on
    double step_hz;
    double max_hz;
    double cur_hz;     // offset in use
    int    n;          // tries behind the current one
    int    done;       // the round is over
    double t_try;      // since when gi_sync is locked in this try (0 = not timing)
    double try_s;
    double t_eq;       // since when the equalizer is locked (0 = it is not)
    double sure_s;
    int    proven;     // this lock has brought TPS or packets
    int    again;      // the core has been started once more on this offset, after a lock on bad_hz
    double bad_hz;
} RxAfc;

static inline double rx_afc_clamp(double hz, double max_hz) {
    return hz > max_hz ? max_hz : hz < -max_hz ? -max_hz : hz;
}

// A new round for a channel of this width, from an offset known from before (0 if none)
static inline void rx_afc_begin(RxAfc* a, double freq_hz, double bw_mhz, double known_hz) {
    const double fs = bw_mhz * (8e6 / 7.0);
    a->max_hz = freq_hz * RX_AFC_PPM * 1e-6;
    a->step_hz = RX_AFC_STEP * fs / 2048.0;
    a->start_hz = a->cur_hz = rx_afc_clamp(known_hz, a->max_hz);
    a->n = 0;
    a->done = 0;
    a->t_try = 0.0;
    a->try_s = fmax(RX_AFC_MIN_S, RX_AFC_SYMS * 2112.0 / fs);
    a->t_eq = 0.0;
    a->sure_s = fmax(RX_AFC_SURE_S, RX_AFC_SURE * 2112.0 / fs);
    a->proven = a->again = 0;
}

// Every tick, before rx_afc_step(). proof: TPS or packets came since t_eq. off_hz: the signal's offset from the
// LO by the core. Returns RX_AFC_LOCK while the equalizer lock counts as one, RX_AFC_AGAIN when the core must be
// started again where it is, RX_AFC_NONE without lock and for a false one: rx_afc_step() then steps at once.
enum { RX_AFC_NONE = 0, RX_AFC_LOCK = 1, RX_AFC_AGAIN = 2 };
static inline int rx_afc_lock(RxAfc* a, int eq_locked, int proof, double off_hz, double now) {
    int same;
    if (!eq_locked) { a->t_eq = 0.0; a->proven = 0; return RX_AFC_NONE; }
    if (a->t_eq == 0.0) a->t_eq = now;
    else if (proof) a->proven = 1;
    a->t_try = 0.0;
    if (a->proven) return RX_AFC_LOCK;
    same = a->again && now - a->t_eq >= 0.1 && fabs(off_hz - a->bad_hz) < 0.5 * a->step_hz / RX_AFC_STEP;
    if (!same && now - a->t_eq < a->sure_s) return RX_AFC_LOCK;
    if (!a->again) {
        a->again = 1;
        a->bad_hz = off_hz;
        a->t_eq = 0.0;
        return RX_AFC_AGAIN;
    }
    a->t_try = now - 2.0 * a->try_s;   // time is up
    return RX_AFC_NONE;
}

// One tick without equalizer lock (rx_afc_lock() returned 0). Returns 1 when *hz is the next offset to tune to, else 0.
// Without gi_sync lock there is no signal on this guard interval to find: the time does not run.
static inline int rx_afc_step(RxAfc* a, int gi_locked, double now, double* hz) {
    if (a->done) return 0;
    if (!gi_locked) { a->t_try = 0.0; return 0; }
    if (a->t_try == 0.0) { a->t_try = now; return 0; }
    if (now - a->t_try < a->try_s) return 0;
    a->t_try = 0.0;
    a->again = 0;
    for (;;) {
        const int k = ++a->n;                                 // +1, -1, +2, -2, ... steps from the start
        const double d = a->step_hz * (double)((k + 1) / 2);
        const double o = a->start_hz + ((k & 1) ? d : -d);
        if (fabs(o) <= a->max_hz + 0.5 * a->step_hz) { a->cur_hz = *hz = o; return 1; }
        if (a->start_hz + d > a->max_hz + 0.5 * a->step_hz && a->start_hz - d < -a->max_hz - 0.5 * a->step_hz) {
            a->done = 1;                                      // both sides done: back to the start
            const int moved = a->cur_hz != a->start_hz;
            a->cur_hz = *hz = a->start_hz;
            return moved;
        }
    }
}

#endif
