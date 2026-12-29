// tb_afc.c - host check of the offset search for narrow channels (dvbt_afc.h), issue 99.
//
// Models the receiver's 50 ms tick: gi_sync locks 10 symbols after each start of the core, the equalizer 40
// symbols after it if the signal is within 31 carriers of the LO. Checks that every offset up to 25 ppm is
// found, from any start, that a round without a match ends back where it began, and that nothing moves
// without gi_sync lock. Build and run: make -C app/dvbt test
#include <stdio.h>
#include "../src/dvbt_afc.h"

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static double find(double f, double bw, double known, double sig, int gi_ok, int* tries, double* end_hz) {
    RxAfc a;
    rx_afc_begin(&a, f, bw, known);
    const double fs = bw * 8e6 / 7.0, sym = 2112.0 / fs, car = fs / 2048.0;
    double t0 = 1.0, hz = 0.0;
    *tries = 1;
    for (double t = 1.0; t < 1000.0; t += 0.05) {
        const int gi = gi_ok && t - t0 >= 10.0 * sym;
        if (gi && t - t0 >= 40.0 * sym && fabs(sig - a.cur_hz) <= 31.0 * car) { *end_hz = a.cur_hz; return t - 1.0; }
        if (rx_afc_step(&a, gi, t, &hz)) { t0 = t; ++*tries; }
        if (a.done) break;
    }
    *end_hz = a.cur_hz;
    return -1.0;
}

// The same with a spot beside the signal where the equalizer locks too, but brings no TPS. slip: the core takes
// the signal for one carrier beside where it is the first time, and brings no TPS then
static double find_fake(double f, double bw, double sig, double fake, int slip) {
    RxAfc a;
    rx_afc_begin(&a, f, bw, 0.0);
    const double fs = bw * 8e6 / 7.0, sym = 2112.0 / fs, car = fs / 2048.0;
    double t0 = 1.0, hz = 0.0;
    for (double t = 1.0; t < 1000.0; t += 0.05) {
        const int gi = t - t0 >= 10.0 * sym, up = t - t0 >= 40.0 * sym;
        const int real = up && fabs(sig - a.cur_hz) <= 31.0 * car, eq = real || (up && fabs(fake - a.cur_hz) <= 31.0 * car);
        const int proof = real && !slip && t - t0 >= (40.0 + 136.0) * sym;
        const double off = (real ? sig : fake) - a.cur_hz + (real && slip ? car : 0.0);
        const int lock = rx_afc_lock(&a, eq, proof, off, t);
        if (lock == RX_AFC_AGAIN) { t0 = t; if (real) slip = 0; continue; }
        if (a.proven) return real ? t - 1.0 : -2.0;
        if (!lock && rx_afc_step(&a, gi, t, &hz)) t0 = t;
        if (a.done) return -1.0;
    }
    return -3.0;
}

int main(void) {
    const double bws[] = { 0.0625, 0.125, 0.25, 1.0 / 3.0, 0.5, 2.0 / 3.0 }, fs[] = { 435.25e6, 1265e6, 2400e6 };
    int tries;
    double end;
    for (int b = 0; b < 6; ++b)
        for (int k = 0; k < 3; ++k) {
            const double m = fs[k] * RX_AFC_PPM * 1e-6;
            double worst = 0.0;
            for (int i = -200; i <= 200; ++i)
                for (int s = -1; s <= 1; ++s) {
                    const double sig = m * i / 200.0, t = find(fs[k], bws[b], s * 0.6 * m, sig, 1, &tries, &end);
                    CHECK(t >= 0.0, "%.3f MHz wide at %.2f MHz: offset %.0f Hz not found from %.0f", bws[b], fs[k] / 1e6, sig, s * 0.6 * m);
                    if (t > worst) worst = t;
                }
            printf("%.3f MHz wide at %7.2f MHz: all of +/- %.1f kHz found, at most %.1f s\n", bws[b], fs[k] / 1e6, m / 1e3, worst);
            const double car = bws[b] * 8e6 / 7.0 / 2048.0;
            for (int i = -20; i <= 20; ++i)
                for (int d = -1404; d <= 1404; d += 156) {
                    for (int slip = 0; slip <= 1; ++slip) {
                        const double t = find_fake(fs[k], bws[b], m * i / 20.0, m * i / 20.0 + d * car, slip);
                        CHECK(t >= 0.0, "%.3f MHz wide at %.2f MHz: a false lock %d carriers beside %.0f Hz, slip %d: %.0f", bws[b], fs[k] / 1e6, d, m * i / 20.0, slip, t);
                    }
                }
            // on a known offset a slip costs one start, not a round
            const double ts = find_fake(fs[k], bws[b], 0.0, 9.0 * m, 1), sy = 2112.0 / (bws[b] * 8e6 / 7.0);
            CHECK(ts > 0.0 && ts < fmax(1.5, 200.0 * sy) + 230.0 * sy + 0.5, "%.3f MHz wide: a slip costs %.1f s", bws[b], ts);
            const double t = find(fs[k], bws[b], 0.3 * m, 0.3 * m + 3.0, 1, &tries, &end);
            CHECK(t > 0.0 && tries == 1, "a known offset takes %d tries", tries);
            CHECK(find(fs[k], bws[b], 0.3 * m, 9.0 * m, 1, &tries, &end) < 0.0 && fabs(end - 0.3 * m) < 1e-6, "no match: ends at %.1f", end);
            CHECK(find(fs[k], bws[b], 0.0, 0.0, 0, &tries, &end) < 0.0 && tries == 1, "moved without gi_sync lock");
        }
    printf(g_fail ? "tb_afc: %d FAILED\n" : "tb_afc: all checks passed\n", g_fail);
    return g_fail != 0;
}
