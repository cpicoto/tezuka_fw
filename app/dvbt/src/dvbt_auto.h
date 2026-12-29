// dvbt_auto.h - automatic reception: which channel width and standard to try, and when to look again.
//   SCAN  the daemon looks at the spectrum around the tuned frequency (dvbt_detect.h). Two looks in a row must agree.
//   TRY   each width that fits, in DVB-T and in DVB-T2, until packets arrive
//   LOCK  packets arrive. Without them for auto_hold_s the search starts again.
// Only the frequency is the user's. Pure logic: the daemon tunes and looks.
#ifndef DVBT_AUTO_H
#define DVBT_AUTO_H

#include <math.h>
#include <string.h>

enum { AUTO_OFF = 0, AUTO_SCAN, AUTO_TRY, AUTO_LOCK };
enum { AUTO_STAY = 0, AUTO_TUNE, AUTO_LOOK };      // what the daemon does now: nothing, tune to auto_cur(), look

typedef struct { double bw_mhz; int t2; } auto_try_t;
typedef struct {
    int        state;
    auto_try_t list[4];
    int        n, i;
    auto_try_t last;             // the last one that worked; bw_mhz 0 = none
    double     seen_mhz;         // what the look before this one found, 0 = nothing
    double     seen_hz;
    double     t0, t_ok;         // start of this try, last packets
    unsigned   looks, tries, locks;
} auto_rx_t;

// Time for a try. A narrow channel needs longer: its symbols last up to 30 ms and a DVB-T2 frame up to 2 s.
static inline double auto_try_s(double bw_mhz) { return 3.0 + 0.7 / bw_mhz; }
// Time without packets before the search starts again: a fade is not the end of a transmission
static inline double auto_hold_s(double bw_mhz) { return 2.0 + 0.2 / bw_mhz; }

// Do packets arrive? n: what was decoded so far (packets or their blocks). within: s, the longest time between two frames of them
typedef struct { unsigned long long n; double t; } auto_pkts_t;
static inline int auto_pkts(auto_pkts_t* p, unsigned long long n, double within, double now) {
    if (n != p->n) { p->n = n; p->t = now; }
    return p->t > 0.0 && now - p->t <= within;
}

static inline void auto_start(auto_rx_t* a) {      // on, or another frequency
    const auto_try_t last = a->last;
    memset(a, 0, sizeof(*a));
    a->last = last;
    a->state = AUTO_SCAN;
}
// After a restart of the board: the channel it had is tried before anything is looked at
static inline void auto_resume(auto_rx_t* a, double bw, int t2, double now) {
    a->last = a->list[0] = (auto_try_t){bw, t2};
    a->n = 1;
    a->i = 0;
    a->state = AUTO_TRY;
    a->t0 = now;
}
static inline void auto_stop(auto_rx_t* a) { a->state = AUTO_OFF; }
static inline auto_try_t auto_cur(const auto_rx_t* a) { return a->list[a->i < a->n ? a->i : 0]; }

static inline void auto_add(auto_rx_t* a, double bw, int t2, double t2_max) {
    if (a->n < 4 && !(t2 && bw > t2_max) && (t2 || fabs(bw - 1.7) > 0.05 || t2_max <= 0.0))
        a->list[a->n++] = (auto_try_t){bw, t2};
}
// The result of a look: the channels that fit (bw[1] may be 0), none with bw[0] = 0.
// t2_max: the widest channel for DVB-T2, 0 = the receiver has none. Returns AUTO_TUNE or AUTO_LOOK.
static inline int auto_found(auto_rx_t* a, const double* bw, double centre_hz, double t2_max, double now) {
    if (a->state != AUTO_SCAN) return AUTO_STAY;
    a->looks++;
    const int same = bw[0] > 0.0 && fabs(bw[0] - a->seen_mhz) < 0.001 && fabs(centre_hz - a->seen_hz) < 2e3 + 0.02e6 * bw[0];
    a->seen_mhz = bw[0];
    a->seen_hz = centre_hz;
    if (!same) return AUTO_LOOK;
    a->seen_mhz = 0.0;
    a->n = a->i = 0;
    for (int k = 0; k < 2; ++k) {
        if (bw[k] <= 0.0) continue;
        const int first = fabs(bw[k] - a->last.bw_mhz) < 0.001 ? a->last.t2 : 0;   // what worked here before
        auto_add(a, bw[k], first, t2_max);
        auto_add(a, bw[k], !first, t2_max);
    }
    if (a->n == 0) return AUTO_LOOK;
    a->state = AUTO_TRY;
    a->t0 = now;
    a->tries++;
    return AUTO_TUNE;
}
// ts: packets arrive. sure: the standard is right (DVB-T: TPS read, DVB-T2: frames found), it only needs more time
static inline int auto_poll(auto_rx_t* a, int ts, int sure, double now) {
    if (a->state == AUTO_SCAN) return AUTO_LOOK;
    if (a->state != AUTO_TRY && a->state != AUTO_LOCK) return AUTO_STAY;
    const auto_try_t c = auto_cur(a);
    if (ts) {
        if (a->state == AUTO_TRY) { a->locks++; a->last = c; }
        a->state = AUTO_LOCK;
        a->t_ok = now;
        return AUTO_STAY;
    }
    if (a->state == AUTO_LOCK) {
        if (now - a->t_ok < auto_hold_s(c.bw_mhz)) return AUTO_STAY;
        a->state = AUTO_SCAN;
        return AUTO_LOOK;
    }
    if (now - a->t0 < auto_try_s(c.bw_mhz) * (sure ? 2.5 : 1.0)) return AUTO_STAY;
    if (++a->i >= a->n) {
        a->state = AUTO_SCAN;
        return AUTO_LOOK;
    }
    a->t0 = now;
    a->tries++;
    return AUTO_TUNE;
}
#endif
