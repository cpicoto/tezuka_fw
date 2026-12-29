// dvbt2_search.h by itself: every offset is tried once before the next guard interval, how long that
// takes, and when the core is restarted. The closed loop with the receiver RTL is
// fpga/dvbt/sim/tb_t2_rx_lock.cpp. Build and run: make test
#include "../src/dvbt2_search.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(c, ...) do { const int ok_ = (c) ? 1 : 0; printf("%s  ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!ok_) g_fail = 1; } while (0)

// From offset `good`, a signal at offset `real`: seconds until the search stands on it (a failed L1 per
// 64 ms frame, 3x decimator). Counts the offsets tried twice or outside the range.
static double find(int good, int real, int max, int* dup) {
    t2_search_t s;
    int seen[64] = {0}, k;
    uint32_t fail = 100;
    memset(&s, 0, sizeof(s));
    s.good = good;
    t2_search_start(&s, fail, 0.0);
    *dup = 0;
    seen[s.icfo + 32]++;
    for (k = 1; k < 4000; ++k) {
        const double now = k * 0.05;
        if (s.icfo == real) return now;
        fail = 100 + (uint32_t)(now / 0.064);
        switch (t2_search_poll(&s, 1, fail, max, 3.0, now)) {
        case T2_SEARCH_GI: return -1.0;
        case T2_SEARCH_ICFO:
            if (((s.icfo < -max || s.icfo > max) && (abs(good) <= max || s.icfo < good - max || s.icfo > good + max)) || seen[s.icfo + 32]++) ++*dup;
            break;
        default: break;
        }
    }
    return -1.0;
}

// The same with results that arrive `lag` frames after the offset they were received with: the daemon's
// loop, 8 frames without L1 drop the mode. Seconds until the last wrong frame, -1 = not on `real` after 60 s.
static double settle(int good, int real, int lag, int ring, int phase) {
    t2_search_t s;
    int hist[8], locked = 0, was = 0, miss = 0, k, frame = 0;
    uint32_t ok = 0, fail = 0, ok_was = 0;
    double last = 0;
    memset(&s, 0, sizeof(s));
    s.good = good;
    s.ring = ring;
    t2_search_start(&s, 0, 0.0);
    for (k = 0; k < 8; ++k) hist[k] = 99;
    for (k = 1; k < 60 * 200; ++k) {                // steps of 5 ms
        const double now = k * 0.005;
        if ((k + phase) % 13 == 0) {                // a frame, every 65 ms
            hist[frame & 7] = s.icfo;
            if (frame >= lag) {
                if (hist[(frame - lag) & 7] == real) { ++ok; miss = 0; locked = 1; }
                else { ++fail; last = now; if (locked && ++miss >= 8) locked = miss = 0; }
            }
            ++frame;
            t2_search_block(&s, lag == 0);          // about a block per frame
        }
        if (k % 10) continue;                       // the loop, every 50 ms
        if (ok != ok_was) { ok_was = ok; if (locked) t2_search_good(&s); }
        if (locked && !was) t2_search_locked(&s, ok, fail);
        else if (locked) t2_search_confirm(&s, ok, fail);
        if (was && !locked) t2_search_start(&s, fail, now);
        was = locked;
        if (locked) t2_search_try(&s, fail, now);
        else if (t2_search_poll(&s, 1, fail, 8, 3.0, now) == T2_SEARCH_GI) { /* one guard interval here */ }
    }
    return s.icfo == real && s.good == real && last < 59.0 ? last : -1.0;
}

int main(void) {
    int good, real, dup, bad = 0, dups = 0, n = 0, k;
    double worst = 0, worst_wide = 0, t;
    for (good = -8; good <= 8; ++good)
        for (real = -8; real <= 8; ++real) {
            t = find(good, real, 8, &dup);
            if (t < 0) ++bad;
            if (t > worst) worst = t;
            dups += dup;
        }
    CHECK(bad == 0 && dups == 0, "every offset of -8..8 is found from every other, none tried twice (%d missed, %d twice)", bad, dups);
    CHECK(worst < 5.0, "the farthest one takes %.2f s", worst);

    for (int lag = 0; lag <= 7; ++lag) {
        const int ring = lag > 3 ? 8 : 0;           // up to 3 frames also without being told of the blocks
        worst = 0;
        for (bad = 0, good = -8; good <= 8; ++good)
            for (real = -8; real <= 8; ++real)
                for (k = 0; k < 130; k += 7) {
                    t = settle(good, real, lag, ring, k);
                    if (t < 0) ++bad;
                    if (t > worst) worst = t;
                }
        CHECK(bad == 0 && worst < 13.0, "results %d frames late: the right offset is kept (%d wrong), after %.2f s at most", lag, bad, worst);
    }

    // the offset known of this transmitter is outside the usual range
    for (k = 0, n = 0; k <= 16; ++k) {
        int dup;
        if (find(15, 7 + k, 8, &dup) < 0.0 || dup) ++n;
        if (find(15, k - 8, 8, &dup) < 0.0 || dup) ++n;
    }
    CHECK(n == 0, "starting at 15 carriers: all from -8 to 8 and from 7 to 23 are tried, each once (%d wrong)", n);
    n = 0;

    // not known, and further off than the usual range: the second round is a wide one
    t2_search_t s;
    for (int real = -33; real <= 33; ++real) {
        uint32_t fail = 0;
        memset(&s, 0, sizeof(s));
        t2_search_start(&s, 0, 0.0);
        for (t = 0.0; t < 60.0 && s.icfo != real; t += 0.05) {
            fail = (uint32_t)(t / 0.192);
            (void)t2_search_poll(&s, 1, fail, t2_search_max(&s, 8, 33), 3.0, t);
        }
        if (t > worst_wide) worst_wide = t;
    }
    CHECK(worst_wide < 60.0, "33 carriers off either way at 1.7 or 2 MHz: found after %.1f s at most", worst_wide);

    memset(&s, 0, sizeof(s));
    t2_search_start(&s, 0, 0.0);
    CHECK(t2_search_poll(&s, 0, 0, 8, 1.0, 0.1) == T2_SEARCH_STAY && t2_search_poll(&s, 0, 0, 8, 1.0, 0.25) == T2_SEARCH_GI,
          "no guard interval lock: next guard interval after %.1f s", T2_GI_TRY_S);
    CHECK(t2_search_poll(&s, 1, 0, 8, 1.0, 1.0) == T2_SEARCH_STAY && t2_search_poll(&s, 1, 0, 8, 1.0, 2.1) == T2_SEARCH_STAY &&
          t2_search_poll(&s, 1, 0, 8, 1.0, 2.25) == T2_SEARCH_AGAIN && s.icfo == 0, "locked without any L1: a restart after %.1f s", T2_L1_TRY_S);
    CHECK(t2_search_poll(&s, 1, 0, 8, 1.0, 3.4) == T2_SEARCH_STAY && t2_search_poll(&s, 1, 0, 8, 1.0, 3.5) == T2_SEARCH_ICFO && s.icfo == 1,
          "still without any L1: next offset after %.1f s more", T2_L1_TRY_S);

    // failed L1 of frames found in the noise before the signal, some of them still in the ring at the lock
    for (int ring = 0; ring <= 8; ring += 8) {
        uint32_t fail = 0;
        memset(&s, 0, sizeof(s));
        s.good = -5;
        s.ring = ring;
        t2_search_start(&s, 0, 0.0);
        for (t = 0.05; t < 3.0; t += 0.05) { ++fail; t2_search_block(&s, 1); (void)t2_search_poll(&s, 0, fail, 8, 1.0, t); }
        n = t2_search_poll(&s, 1, fail, 8, 1.0, t);
        n += t2_search_poll(&s, 1, fail + (ring ? 5 : 2), 8, 1.0, t + 0.05);
        CHECK(n == 0 && s.icfo == -5, "failures on noise do not use up the first try (ring of %d)", ring);
    }
    n = 0;

    t2_align_t a;
    memset(&a, 0, sizeof(a));
    t2_align_restarted(&a, 100.0);
    CHECK(!t2_align_poll(&a, 1, 0, 0, 0, 100.05) && t2_align_poll(&a, 0, 0, 0, 0, 100.1), "guard interval lock lost: restart at once");
    t2_align_restarted(&a, 100.1);
    CHECK(!t2_align_poll(&a, 0, 0, 0, 0, 100.15), "still not locked: no second restart");

    // a lock lost and found between two polls: the MER falls from 25 to 15.5 dB, no frame broken
    for (t = 101; t < 103; t += 0.05) n += t2_align_poll(&a, 1, 1, 0, 25.0f, t);
    CHECK(n == 0, "a good signal: no restart");
    for (; t < 106 && !n; t += 0.05) n += t2_align_poll(&a, 1, 1, 0, 15.5f, t);
    CHECK(n == 1 && t < 103.0 + T2_ALIGN_SURE + 0.2, "the MER falls to 15.5 dB and stays there: restart after %.2f s", t - 103.0);
    t2_align_restarted(&a, t);

    // a signal of 14 to 21 dB is in step: no restart in 300 s, also when a frame breaks now and then
    memset(&a, 0, sizeof(a));
    t2_align_restarted(&a, 200.0);
    srand(7);
    float mer = 18.0f;
    for (n = 0, k = 0; k < 20 * 300; ++k) {
        t = 200.0 + k * 0.05;
        if (k % 4) mer = 14.0f + 7.0f * (float)rand() / (float)RAND_MAX;
        if (t2_align_poll(&a, 1, 1, (uint32_t)(k / 300), mer, t)) { ++n; t2_align_restarted(&a, t); }
    }
    CHECK(n == 0, "a signal of 14 to 21 dB for 300 s: %d restarts", n);

    // a weak signal that loses a frame every second must not be restarted every second
    memset(&a, 0, sizeof(a));
    t2_align_restarted(&a, 200.0);
    for (n = 0, k = 0; k < 20 * 300; ++k) {
        t = 200.0 + k * 0.05;
        if (t2_align_poll(&a, 1, 1, (uint32_t)(k / 20), 8.0f, t)) { ++n; t2_align_restarted(&a, t); }
    }
    CHECK(n >= 1 && n <= 16, "a weak signal with broken frames for 300 s: %d restarts", n);

    // the same without broken frames: none at all
    memset(&a, 0, sizeof(a));
    t2_align_restarted(&a, 200.0);
    for (n = 0, k = 0; k < 20 * 300; ++k) n += t2_align_poll(&a, 1, 1, 0, 8.0f, 200.0 + k * 0.05);
    CHECK(n == 0, "a weak signal without broken frames: no restart");

    // near half a carrier: after a new lock the FPGA may take the fraction from the other side
    {
        int wrong = 0, idle = 0, late = 0;
        for (k = -2400; k <= 2400; k += 7) {
            const double total = k / 100.0 + 0.003, frac = total - floor(total + 0.5);      // -0.5 .. 0.5
            const double other = frac > 0 ? frac - 1.0 : frac + 1.0;
            t2_search_t s;
            memset(&s, 0, sizeof(s));
            s.good = s.icfo = (int)lround(total - frac);
            s.ring = 6;
            t2_search_start(&s, 0, 0.0);
            idle += t2_search_side(&s, other);                  // nothing known yet
            wrong += !t2_search_total(&s, frac);
            idle += t2_search_side(&s, frac + 0.1) + t2_search_side(&s, frac - 0.1);        // same side, a little drift
            wrong += !t2_search_side(&s, other) || fabs(s.icfo + other - total) > 1e-9 || s.good != s.icfo || s.doubt;
            wrong += t2_search_total(&s, frac);                 // frames of before, the fraction of after
            wrong += !t2_search_side(&s, frac) || s.icfo != (int)lround(total - frac);      // and back
            t2_search_expect(&s, 0, 0.0);                       // the LO was moved
            idle += t2_search_side(&s, other);
            t2_search_expect(&s, 1, total);
            while (t2_search_poll(&s, 1, 1000, 8, 1.0, 100.0 + 10.0 * late++) != T2_SEARCH_ICFO) {}
            idle += t2_search_side(&s, other);                  // the search is trying offsets of its own
            late = 0;
        }
        CHECK(!wrong, "the fraction from the other side: whole carriers put right at once (%d wrong)", wrong);
        CHECK(!idle, "left alone when nothing is known, on the same side and in a search (%d times not)", idle);
    }

    // the guard interval of a channel received before
    {
        t2_gi_mem_t m;
        int bad = 0;
        memset(&m, 0, sizeof(m));
        CHECK(t2_gi_mem_get(&m, 1255000000LL, 6.0) == -1, "a channel not received yet: no guard interval");
        CHECK(t2_gi_mem_note(&m, 1255000000LL, 6.0, 2) && !t2_gi_mem_note(&m, 1255000000LL, 6.0, 2) &&
              t2_gi_mem_get(&m, 1255000000LL, 6.0) == 2 && t2_gi_mem_get(&m, 1255050000LL, 6.0) == 2, "it is found again, noted once");
        CHECK(t2_gi_mem_get(&m, 1255200000LL, 6.0) == -1 && t2_gi_mem_get(&m, 1255000000LL, 2.0) == -1, "not on another frequency or width");
        CHECK(t2_gi_mem_note(&m, 437000000LL, 0.0625, 3) && t2_gi_mem_get(&m, 437010000LL, 0.0625) == 3 &&
              t2_gi_mem_get(&m, 437062500LL, 0.0625) == -1, "narrow: the channel beside it is another one");
        CHECK(t2_gi_mem_note(&m, 1255000000LL, 6.0, 0) && t2_gi_mem_get(&m, 1255000000LL, 6.0) == 0 && m.n == 2, "the transmitter changed it");
        for (k = 0; k < 20; ++k) (void)t2_gi_mem_note(&m, 1300000000LL + k * 10000000LL, 6.0, k & 3);
        for (k = 12; k < 20; ++k) bad += t2_gi_mem_get(&m, 1300000000LL + k * 10000000LL, 6.0) != (k & 3);
        CHECK(!bad && m.n == T2_GI_MEM_N && t2_gi_mem_get(&m, 1255000000LL, 6.0) == -1, "20 channels: the last %d are kept", T2_GI_MEM_N);
        CHECK(!t2_gi_mem_note(&m, 0, 6.0, 1), "no frequency: not noted");
    }

    printf("%s\n", g_fail ? "FAIL" : "ALL PASS");
    return g_fail;
}
