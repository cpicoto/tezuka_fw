// dvbt_gi_search.h - fast guard-interval search for the DVB-T receiver (issue 11)
//
// The FPGA's gi_sync correlates the cyclic prefix for the configured guard interval (GI) only. With the
// right GI it locks within about 8 symbols (2 to 9 ms); with a wrong one it never locks, because the
// correlation peak moves by 64 samples or more every symbol (Verilator: all 16 combinations of signal GI
// and configured GI, at 20 dB and 6 dB SNR; 12 mismatches, none locked in over 500 symbols).
// So while a signal is present, gi_sync still unlocked after GI_FAST_S means the GI is wrong, and the
// receiver can try the next one at once rather than waiting out the slow blind search (which holds the
// last good GI for 10 s and then spends two 4.5 s steps per candidate at 2 MHz).
//
// One round visits the three other GIs in turn and comes back to the one it started on, then stops:
// a signal that is not DVB-T (or no signal after all) costs four core restarts and no more, and the slow
// search carries on as before. A round is armed when a signal appears or the equalizer loses lock with
// the signal still there. Header-only, no hardware access: host-tested by test/tb_gi_search.c.
#ifndef DVBT_GI_SEARCH_H
#define DVBT_GI_SEARCH_H

#define GI_FAST_S       0.3   // gi_sync unlocked this long with a signal present: wrong guard interval
#define GI_FAST_SIG_DB  3.0   // signal still present: AGC gain within this of its value at the last lock

typedef struct {
    int    left;       // GI changes left in this round (0 = idle)
    int    start_gi;   // GI the round started on; the round ends back on it
    double t_unl;      // since when gi_sync has been unlocked on the current GI (0 = not timing)
} GiFast;

static inline void gi_fast_arm(GiFast* f, int cur_gi) {
    f->left = 4;
    f->start_gi = cur_gi & 3;
    f->t_unl = 0.0;
}

static inline void gi_fast_stop(GiFast* f) {
    f->left = 0;
    f->t_unl = 0.0;
}

static inline int gi_fast_active(const GiFast* f) { return f->left > 0; }

// One poll tick while the equalizer is not locked. cur_gi: the configured GI; gi_locked: gi_sync's lock
// bit; signal: a signal is present. Returns the GI to switch to now, or -1 to stay.
static inline int gi_fast_step(GiFast* f, int cur_gi, int gi_locked, int signal, double now) {
    if (f->left <= 0) return -1;
    if (!signal) {                                   // the signal went: back to where the round began
        int back = (cur_gi != f->start_gi) ? f->start_gi : -1;
        gi_fast_stop(f);
        return back;
    }
    if (gi_locked) { f->t_unl = 0.0; return -1; }    // this GI fits: wait for the equalizer (slow search times it)
    if (f->t_unl == 0.0) { f->t_unl = now; return -1; }
    if (now - f->t_unl < GI_FAST_S) return -1;
    f->t_unl = 0.0;
    f->left--;
    if (f->left == 0) return (cur_gi != f->start_gi) ? f->start_gi : -1;
    return (cur_gi + 1) & 3;
}

#endif // DVBT_GI_SEARCH_H
