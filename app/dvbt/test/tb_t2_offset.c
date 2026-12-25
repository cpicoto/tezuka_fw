// dvbt2_offset.h: the offset of a narrow DVB-T2 channel from the edge of the signal, on records made here the way
// rtl/dvbt2_eq.v makes them (sum of the P2 pilots, linear interpolation, 12 bit saturating division, CSI in quarter
// octaves), and the places of the LO. With arguments, on DMA words of a simulation (sim/run_t2_narrow.sh leaves
// them): tb_t2_offset WORDS OFFSET. Build and run: make test
#include "../src/dvbt2_offset.h"
#include "../src/dvbt2_rxword.h"

#include <complex.h>
#include <stdio.h>
#include <stdlib.h>

static int g_fail = 0;
#define CHECK(c, ...) do { const int ok_ = (c) ? 1 : 0; printf("%s  ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!ok_) g_fail = 1; } while (0)

static uint32_t g_rnd = 1;
static double uni(void) { g_rnd = g_rnd * 1664525u + 1013904223u; return ((double)(g_rnd >> 8) + 0.5) / 16777216.0; }
static double complex gauss(void) { return sqrt(-log(uni())) * cexp(2.0 * M_PI * I * uni()); }     // unit power
static int s12(double v) { return v > 2047 ? 2047 : v < -2047 ? -2047 : (int)lround(v); }

// `n` symbols of a signal d carriers too high at `snr` dB, frames of 32 symbols
static void feed(t2_offs_t* o, int d, double snr, int n, int signal) {
    static double complex h[T2_OFFS_K], y[T2_OFFS_K + 3];
    static uint32_t rec[1 + T2_OFFS_K];
    const double nl = pow(10.0, -snr / 20.0);
    for (int s = 0; s < n; s++) {
        const int sym = s % 32;
        if (sym == 0) memset(h, 0, sizeof h);
        for (int k = 0; k < T2_OFFS_K; k++) {
            const int c = k - d;    // the carrier of the signal that is here
            const int pilot = d == 0 && sym < 8 && k % 3 == 0;      // on frequency the pilots are where they should be
            const double x = (double)(k - 852) / 852.0;
            y[k] = nl * gauss();
            if (signal && c >= 0 && c < T2_OFFS_K) y[k] += cexp(2.0 * M_PI * I * ((pilot ? 0.0 : floor(uni() * 4.0) / 4.0) + 0.001 * c));
            y[k] *= 1.0 - 0.21 * x * x;     // the filters: 2 dB down at the ends of the channel
        }
        if (sym < 8) for (int k = 0; k < T2_OFFS_K; k += 3) h[k] += y[k] * (d == 0 || uni() < 0.5 ? 1.0 : -1.0);
        rec[0] = 0xD2E00000u | (uint32_t)sym;
        for (int k = 0; k < T2_OFFS_K; k++) {
            const int a = k - k % 3, b = a + 3 < T2_OFFS_K ? a + 3 : a;
            const double complex e = (h[a] * (3 - k % 3) + h[b] * (k % 3)) / 3.0 + 1e-3;
            const double complex q = 613.0 * (sym < 8 ? sym + 1 : 8) * y[k] / e;      // the mean of the P2 symbols
            const int csi = (int)floor(4.0 * log2(creal(e * conj(e)) * 4096.0));
            rec[1 + k] = (uint32_t)(csi < 0 ? 0 : csi) << 24 | ((uint32_t)s12(cimag(q)) & 0xfffu) << 12 | ((uint32_t)s12(creal(q)) & 0xfffu);
        }
        t2_offs_record(o, rec);
    }
}

int main(int argc, char** argv) {
    static t2_offs_t o;
    double sure = 0;
    if (argc == 3) {
        static uint32_t rec[1 + T2_OFFS_K];
        FILE* f = fopen(argv[1], "rb");
        const int want = atoi(argv[2]);
        int looks = 0, right = 0, last = 0;
        if (!f) return 2;
        t2_offs_reset(&o);
        while (fread(rec, sizeof rec, 1, f) == 1) {
            if (!dvbt2_rxword_is_header(rec[0])) { printf("FAIL  not a record\n"); return 1; }
            t2_offs_record(&o, rec);
            if (o.n < T2_OFFS_MIN_N) continue;
            last = t2_offs_find(&o, &sure);
            looks++;
            right += abs(last - want) <= (want ? 3 : 0);
            t2_offs_reset(&o);
        }
        CHECK(looks > 0 && right == looks, "%s: offset %d within 3 carriers in %d of %d looks (last %d, %.0f)", argv[1], want, right, looks, last, sure);
        return g_fail;
    }
    static const int ds[] = {1, -1, 2, -3, 17, -64, 71, 350, -600, 899, -900};
    static const double snrs[] = {20, 10, 4};
    for (size_t j = 0; j < sizeof snrs / sizeof *snrs; j++) {
        // as the receiver does it: a look, the LO goes there, another look from there. T2_NARROW_MAX = 3 carriers
        // to each side are then tried anyway
        int bad = 0, worst = 0, first = 0;
        for (size_t i = 0; i < sizeof ds / sizeof *ds; i++)
            for (int r = 0; r < 10; r++) {
                int left = ds[i];
                for (int look = 0; look < 2; look++) {
                    t2_offs_reset(&o);
                    feed(&o, left, snrs[j], T2_OFFS_MIN_N, 1);
                    left -= t2_offs_find(&o, &sure);
                    if (!look && abs(left) > first) first = abs(left);
                }
                bad += left != 0;
                if (abs(left) > worst) worst = abs(left);
            }
        CHECK(worst <= 3, "%2.0f dB: %zu offsets of up to 900 carriers, two looks of %d symbols: %d of %zu not exact, the worst %d off (%d after one look)",
              snrs[j], sizeof ds / sizeof *ds, T2_OFFS_MIN_N, bad, 10 * sizeof ds / sizeof *ds, worst, first);
    }
    int wrong = 0;
    for (int r = 0; r < 20; r++) { t2_offs_reset(&o); feed(&o, 0, r & 1 ? 20 : 3, T2_OFFS_MAX_N, 1); wrong += t2_offs_find(&o, &sure) != 0; }
    CHECK(wrong == 0, "a signal on frequency: %d of 20 looks say otherwise", wrong);
    wrong = 0;
    for (int r = 0; r < 20; r++) { t2_offs_reset(&o); feed(&o, 0, 0, T2_OFFS_MAX_N, 0); wrong += t2_offs_find(&o, &sure) != 0; }
    CHECK(wrong == 0, "noise alone: %d of 20 looks find a signal", wrong);

    // the places of the LO at 32 kHz and 1265 MHz, from +5 ppm
    int n = 0, count = 0, inside = 1;
    double hz = 6325.0, lo = hz, hi = hz;
    while (t2_offs_next(&n, 6325.0, 17857.0, 31625.0, &hz) && n) { count++; inside &= fabs(hz) <= 31625.0; if (hz < lo) lo = hz; if (hz > hi) hi = hz; }
    CHECK(inside && count == 3 && hz == 6325.0 && lo - 16071.0 <= -31625.0 && hi + 16071.0 >= 31625.0,
          "places of the LO at 32 kHz: %d others, %.0f to %.0f Hz, then back to the first", count, lo, hi);
    n = 0; hz = 500.0;
    CHECK(!t2_offs_next(&n, 500.0, 186000.0, 31625.0, &hz) && hz == 500.0 && n == 0, "at 333 kHz one place sees everything");
    if (!g_fail) printf("ALL OFFSET CHECKS PASSED\n");
    return g_fail;
}
