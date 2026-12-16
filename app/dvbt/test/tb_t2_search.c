// dvbt2_search.h by itself: every offset is tried once before the next guard interval, how long that
// takes, and when the core is restarted. The closed loop with the receiver RTL is
// fpga/dvbt/sim/tb_t2_rx_lock.cpp. Build and run: make test
#include "../src/dvbt2_search.h"

#include <stdio.h>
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
            if (s.icfo < -max || s.icfo > max || seen[s.icfo + 32]++) ++*dup;
            break;
        default: break;
        }
    }
    return -1.0;
}

int main(void) {
    int good, real, dup, bad = 0, dups = 0, n = 0, k;
    double worst = 0, t;
    for (good = -8; good <= 8; ++good)
        for (real = -8; real <= 8; ++real) {
            t = find(good, real, 8, &dup);
            if (t < 0) ++bad;
            if (t > worst) worst = t;
            dups += dup;
        }
    CHECK(bad == 0 && dups == 0, "every offset of -8..8 is found from every other, none tried twice (%d missed, %d twice)", bad, dups);
    CHECK(worst < 5.0, "the farthest one takes %.2f s", worst);

    t2_search_t s;
    memset(&s, 0, sizeof(s));
    t2_search_start(&s, 0, 0.0);
    CHECK(t2_search_poll(&s, 0, 0, 8, 1.0, 0.1) == T2_SEARCH_STAY && t2_search_poll(&s, 0, 0, 8, 1.0, 0.25) == T2_SEARCH_GI,
          "no guard interval lock: next guard interval after %.1f s", T2_GI_TRY_S);
    CHECK(t2_search_poll(&s, 1, 0, 8, 1.0, 1.0) == T2_SEARCH_STAY && t2_search_poll(&s, 1, 0, 8, 1.0, 1.5) == T2_SEARCH_ICFO && s.icfo == 1,
          "locked without any L1: next offset after %.1f s", T2_L1_TRY_S);

    t2_align_t a;
    memset(&a, 0, sizeof(a));
    t2_align_restarted(&a, 100.0);
    CHECK(!t2_align_poll(&a, 1, 0, 0, 0, 100.05) && t2_align_poll(&a, 0, 0, 0, 0, 100.1), "guard interval lock lost: restart at once");
    t2_align_restarted(&a, 100.1);
    CHECK(!t2_align_poll(&a, 0, 0, 0, 0, 100.15), "still not locked: no second restart");

    // a lock lost and found between two polls: the MER falls from 25 to 15.5 dB, no frame broken
    for (t = 101; t < 103; t += 0.05) n += t2_align_poll(&a, 1, 1, 0, 25.0f, t);
    CHECK(n == 0, "a good signal: no restart");
    for (; t < 104 && !n; t += 0.05) n += t2_align_poll(&a, 1, 1, 0, 15.5f, t);
    CHECK(n == 1 && t < 103.6, "the MER falls to 15.5 dB and stays there: restart");
    t2_align_restarted(&a, t);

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

    printf("%s\n", g_fail ? "FAIL" : "ALL PASS");
    return g_fail;
}
