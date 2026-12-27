// dvbt_gain_hold.h by itself: when the gain is fixed and when the AGC gets it back. Build and run: make test
#include "../src/dvbt_gain_hold.h"

#include <stdio.h>
#include <stdlib.h>

static int g_fail = 0;
#define CHECK(c, ...) do { const int ok_ = (c) ? 1 : 0; printf("%s  ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!ok_) g_fail = 1; } while (0)

static double now = 100.0;
static double noise(double a) { return a * (2.0 * (double)rand() / (double)RAND_MAX - 1.0); }

// `s` seconds of polls every 50 ms: the first answer that is not STAY, and when it came in *t
static int run(gain_hold_t* h, double s, int eq, int ts, double gain, double gain_pp, double rssi, double* t) {
    const double from = now;
    for (; now < from + s; now += 0.05) {
        const int r = gain_hold_poll(h, eq, ts, 0, h->held ? h->gain_db : gain + noise(gain_pp / 2), rssi + noise(1.5), now);
        if (r != GAIN_HOLD_STAY) { *t = now - from; now += 0.05; return r; }
    }
    *t = s;
    return GAIN_HOLD_STAY;
}
static double t;
static void fix(gain_hold_t* h) { gain_hold_reset(h); (void)run(h, 3, 1, 1, 33, 4, 54, &t); }

int main(void) {
    gain_hold_t h;
    int k, bad = 0, r;
    srand(3);
    gain_hold_reset(&h);
    CHECK(run(&h, 20, 0, 0, 73, 0, 100, &t) == GAIN_HOLD_STAY, "no lock: the AGC keeps the gain");
    r = run(&h, 3, 1, 1, 33, 4, 54, &t);
    CHECK(r == GAIN_HOLD_FIX && t < 1.3 && fabs(h.gain_db - 32) <= 1, "a lock: fixed at %.0f dB after %.2f s (the AGC between 31 and 35)", h.gain_db, t);
    CHECK(run(&h, 600, 1, 1, 33, 4, 54, &t) == GAIN_HOLD_STAY, "ten minutes of a steady signal: stays fixed");
    CHECK(run(&h, 0.8, 0, 0, 33, 4, 54, &t) == GAIN_HOLD_STAY, "0.8 s without lock: stays fixed");
    (void)run(&h, 2, 1, 1, 33, 4, 54, &t);
    r = run(&h, 5, 0, 0, 33, 4, 54, &t);
    CHECK(r == GAIN_HOLD_FREE && t < 1.2 && !h.held, "lock lost: the AGC has it back after %.2f s", t);
    fix(&h);
    r = run(&h, 40, 1, 0, 33, 4, 54, &t);
    CHECK(r == GAIN_HOLD_FREE && t > 19 && t < 21, "a lock without packets: back after %.2f s", t);
    fix(&h); (void)run(&h, 3, 1, 1, 33, 4, 54, &t);
    r = run(&h, 20, 1, 1, 33, 4, 44, &t);
    CHECK(r == GAIN_HOLD_FREE && t < 1.0, "10 dB stronger: back after %.2f s", t);
    fix(&h); (void)run(&h, 3, 1, 1, 33, 4, 54, &t);
    r = run(&h, 20, 1, 1, 33, 4, 64, &t);
    CHECK(r == GAIN_HOLD_FREE && t < 2.0, "10 dB weaker: back after %.2f s", t);
    for (k = 0; k < 20; ++k) {      // slow fading of 2 dB either way is no reason
        fix(&h);
        const double from = now;
        for (; now < from + 60; now += 0.05)
            bad += gain_hold_poll(&h, 1, 1, 0, h.gain_db, 54 + 2.0 * sin((now - from) * 0.5) + noise(1.5), now) != GAIN_HOLD_STAY;
    }
    CHECK(!bad, "fading of 2 dB either way: stays fixed (%d times not)", bad);
    gain_hold_reset(&h);
    CHECK(run(&h, 10, 1, 0, 72, 2, 100, &t) == GAIN_HOLD_STAY, "a lock on noise, no packets: the AGC keeps the gain");
    gain_hold_reset(&h);
    for (k = 0; k < 40 && !h.held; ++k, now += 0.05) (void)gain_hold_poll(&h, 1, 0, 1, 33 + noise(2), 54, now);
    CHECK(h.held, "TPS but no packets yet: fixed after %.2f s", k * 0.05);
    gain_hold_reset(&h);
    for (k = 0; k < 24; ++k, now += 0.05) (void)gain_hold_poll(&h, 1, 1, 0, 73 - 2 * k, 54, now);
    CHECK(!h.held, "the gain on its way from 73 to 27 dB: not fixed yet");
    r = run(&h, 3, 1, 1, 27, 2, 54, &t);
    CHECK(r == GAIN_HOLD_FIX && fabs(h.gain_db - 26) <= 1, "and then at %.0f dB", h.gain_db);
    printf("%s\n", g_fail ? "FAIL" : "ALL PASS");
    return g_fail;
}
