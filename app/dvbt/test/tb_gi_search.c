// tb_gi_search.c - host check of the fast guard-interval round (dvbt_gi_search.h), issue 11.
//
// Models the receiver's 50 ms acquisition tick: gi_sync locks 10 ms after the configured GI equals the
// signal's GI and never otherwise (what the Verilator runs of gi_sync.v show). Checks, for every pair of
// starting GI and signal GI, that the round reaches the signal's GI within 3 steps; that with no GI
// fitting it ends back on the starting GI after exactly four changes and then stays idle; that it stops
// when the signal goes; and that it never moves while gi_sync is locked.
// Build and run: make -C app/dvbt test
#include <stdio.h>
#include "../src/dvbt_gi_search.h"

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define TICK 0.05

// Run a round from start_gi against a signal with sig_gi (-1: a signal no GI fits). Returns the time at
// which gi_sync locked (-1 if never); *changes = GI changes made, *end_gi = GI at the end of t_max.
static double run_round(int start_gi, int sig_gi, double t_signal_off, double t_max, int* changes, int* end_gi) {
    GiFast f;
    gi_fast_arm(&f, start_gi);
    int cur = start_gi, n = 0;
    double t_set = 0.0, t_lock = -1.0;
    for (double t = TICK; t <= t_max + 1e-9; t += TICK) {
        int signal = (t_signal_off < 0.0) || (t < t_signal_off);
        int locked = signal && cur == sig_gi && (t - t_set) >= 0.01;
        if (locked && t_lock < 0.0) t_lock = t;
        int ng = gi_fast_step(&f, cur, locked, signal, t);
        if (ng >= 0) {
            CHECK(!locked, "start %d sig %d: moved off a locked GI at t=%.2f", start_gi, sig_gi, t);
            CHECK(ng != cur && ng >= 0 && ng <= 3, "start %d sig %d: bad step %d -> %d", start_gi, sig_gi, cur, ng);
            cur = ng; t_set = t; n++;
        }
    }
    *changes = n; *end_gi = cur;
    return t_lock;
}

int main(void) {
    double worst = 0.0;
    for (int s = 0; s < 4; ++s) {
        for (int x = 0; x < 4; ++x) {
            int n, e;
            double tl = run_round(s, x, -1.0, 10.0, &n, &e);
            int want = (x - s) & 3;                       // steps from the starting GI to the signal's
            CHECK(tl >= 0.0 && e == x, "start %d sig %d: not found (lock %.2f, ended on %d)", s, x, tl, e);
            CHECK(n == want, "start %d sig %d: %d changes, expected %d", s, x, n, want);
            // each wrong GI costs GI_FAST_S plus at most two ticks (start of timing, expiry)
            CHECK(tl <= want * (GI_FAST_S + 2 * TICK) + 2 * TICK, "start %d sig %d: found after %.2f s", s, x, tl);
            if (tl > worst) worst = tl;
        }
        // nothing fits: three others, back to the start, then idle
        int n, e;
        double tl = run_round(s, -1, -1.0, 10.0, &n, &e);
        CHECK(tl < 0.0 && n == 4 && e == s, "start %d, no GI fits: %d changes, ended on %d", s, n, e);
        // the signal goes after the first change: back to the start at once, no further change
        tl = run_round(s, -1, 0.5, 10.0, &n, &e);
        CHECK(n == 2 && e == s, "start %d, signal lost at 0.5 s: %d changes, ended on %d", s, n, e);
        // no signal at all: nothing happens
        tl = run_round(s, -1, 0.0, 10.0, &n, &e);
        CHECK(n == 0 && e == s, "start %d, no signal: %d changes", s, n);
    }
    for (int s = 0; s < 4; ++s) {   // after a retune: the round runs without knowing of a signal
        for (int x = -1; x < 4; ++x) {
            GiFast f;
            gi_fast_arm_blind(&f, s);
            int cur = s, n = 0;
            double t_set = 0.0, t_last = 0.0;
            for (double t = TICK; t < 10.0; t += TICK) {
                int ng = gi_fast_step(&f, cur, cur == x && (t - t_set) >= 0.01, 0, t);
                if (ng >= 0) { cur = ng; t_set = t_last = t; n++; }
            }
            if (x >= 0) CHECK(cur == x && n == ((x - s) & 3), "retune, start %d sig %d: %d changes, ended on %d", s, x, n, cur);
            else CHECK(cur == s && n == 4 && !gi_fast_active(&f), "retune, start %d, no GI fits: %d changes, ended on %d", s, n, cur);
            CHECK(t_last <= 4 * (GI_FAST_S + 2 * TICK) + 2 * TICK, "retune, start %d sig %d: round took %.2f s", s, x, t_last);
        }
        GiFast f;                   // a round armed by a signal afterwards ends with that signal again
        gi_fast_arm_blind(&f, s);
        gi_fast_arm(&f, s);
        CHECK(gi_fast_step(&f, s, 0, 0, 1.0) < 0 && !gi_fast_active(&f), "start %d: signal round went on without one", s);
    }
    {   // an idle state never steps
        GiFast f = {0, 0, 0.0, 0};
        for (double t = TICK; t < 5.0; t += TICK) CHECK(gi_fast_step(&f, 1, 0, 1, t) < 0, "idle round stepped");
    }
    {   // the log: 24 h without a signal, one step every 1.5 s
        GiLog l = {0, 0.0, 0.0};
        int step = 0, note = 0;
        double t_last = 0.0;
        for (double t = 100.0; t < 100.0 + 86400.0; t += 1.5) {
            int r = gi_log_step(&l, t);
            if (r == GI_LOG_STEP) { step++; CHECK(note == 0, "single step logged after a note"); }
            if (r == GI_LOG_NOTE) { note++; CHECK(t - t_last >= GI_LOG_NOTE_S, "notes %.0f s apart", t - t_last); }
            if (r != GI_LOG_NONE) t_last = t;
        }
        CHECK(step == GI_LOG_STEPS, "%d single steps logged", step);
        CHECK(note >= 140 && note <= 144, "%d notes in 24 h", note);
        CHECK(l.steps == 57600 && l.t_start == 100.0, "counted %u steps from t=%.1f", l.steps, l.t_start);
        CHECK(gi_log_end(&l) == 57600, "end of a long search not reported");
        CHECK(gi_log_end(&l) == 0, "end reported twice");
        // the next search is logged from its first step again; a short one has no end line
        for (int i = 0; i < GI_LOG_STEPS; ++i)
            CHECK(gi_log_step(&l, 90000.0 + i) == GI_LOG_STEP, "new search: step %d not logged", i);
        CHECK(l.t_start == 90000.0, "new search: start time kept from the old one");
        CHECK(gi_log_end(&l) == 0, "short search: end reported");
    }
    printf("worst case from arming to GI sync lock: %.2f s (old slow search: 13.5 s to the first other GI at 2 MHz)\n", worst);
    printf(g_fail ? "tb_gi_search: %d FAILED\n" : "tb_gi_search: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
