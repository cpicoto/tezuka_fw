// Automatic reception: dvbt_detect.h with made signals (and recordings, as arguments) and dvbt_auto.h
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include "../src/dvbt_auto.h"
#include "../src/dvbt_detect.h"

static int g_fail = 0;
#define CHECK(c, ...) do { int ok_ = (c); printf("%s  ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); puts(""); g_fail |= !ok_; } while (0)
static const double BW[] = { 0.0625, 0.125, 0.25, 1.0 / 3.0, 0.5, 2.0 / 3.0, 1.0, 1.7, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0 };
#define NBW ((int)(sizeof(BW) / sizeof(BW[0])))
static det_work_t W;
static det_fft_t F;
static float P[DET_N];
static uint32_t g_rng = 1;
static double uni(void) { g_rng = g_rng * 1664525u + 1013904223u; return (g_rng >> 8) / 16777216.0 + 1e-9; }
static double chi(int k) { double s = 0; for (int i = 0; i < k; ++i) s -= log(uni()); return s / k; }

static void noise(double fs, double curve) {
    for (int i = 0; i < DET_N; ++i) {
        double x = (i - DET_N / 2) / (DET_N / 2.0);
        P[i] = (float)(pow(10, -curve * x * x / 10) * chi(48));
    }
    (void)fs;
}
static void add(double fs, double c, double width, double db, double slope) {
    for (int i = 0; i < DET_N; ++i) {
        double f = (i - DET_N / 2) * fs / DET_N - c;
        if (fabs(f) < width / 2) P[i] += (float)(pow(10, (db + slope * f / width) / 10) * chi(48));
    }
}
static int file(const char* name, double fs, det_signal_t* s) {
    static short iq[2 * DET_N];
    FILE* f = fopen(name, "rb");
    if (!f) return -1;
    det_fft_begin(&F);
    while (F.frames < 48 && fread(iq, 4, DET_N, f) == DET_N) det_fft_add(&F, iq);
    fclose(f);
    return det_find(&W, F.pw, fs, fs * 0.98, 40e3, BW, NBW, s);
}

int main(int argc, char** argv) {
    det_signal_t s;
    if (argc > 2) {                 // tb_auto FILE FS [FILE FS ...]: what is in recordings of 16-bit I/Q
        for (int i = 1; i + 1 < argc; i += 2) {
            int r = file(argv[i], atof(argv[i + 1]), &s);
            if (r > 0) printf("%s: %.4g or %.4g MHz, width %.4f MHz, centre %+.0f Hz, %.1f dB\n", argv[i], s.bw_mhz[0], s.bw_mhz[1], s.width_hz / 1e6, s.centre_hz, s.level_db);
            else printf("%s: nothing (%d)\n", argv[i], r);
        }
        return 0;
    }
    // the transform: a tone
    static short iq[2 * DET_N];
    for (int i = 0; i < DET_N; ++i) { iq[2 * i] = (short)lround(9000 * cos(2 * M_PI * 1234 * i / DET_N)); iq[2 * i + 1] = (short)lround(9000 * sin(2 * M_PI * 1234 * i / DET_N)); }
    det_fft_begin(&F);
    det_fft_add(&F, iq);
    int pk = 0;
    for (int i = 0; i < DET_N; ++i) if (F.pw[i] > F.pw[pk]) pk = i;
    CHECK(pk == DET_N / 2 + 1234, "a tone is in its bin (%d)", pk - DET_N / 2);

    const double rate[2] = { 6857143, 9142857 };
    for (int r = 0; r < 2; ++r) {
        for (int i = 0; i < NBW; ++i) {
            if (det_occupied_hz(BW[i]) > (r ? 7.7e6 : 5.8e6)) continue;
            const double lev[3] = { 7, 12, 35 };
            int ok = 0, n = 0;
            double worst = 0;
            for (int l = 0; l < 3; ++l)
                for (int k = 0; k < 10; ++k, ++n) {
                    const double c = (k - 5) * 5e3;
                    noise(rate[r], 7);
                    add(rate[r], c, det_occupied_hz(BW[i]), lev[l], (k % 3 - 1) * 4 * (lev[l] > 10));
                    if (det_find(&W, P, rate[r], rate[r] * 0.98, 40e3, BW, NBW, &s) && fabs(s.bw_mhz[0] - BW[i]) < 1e-6) {
                        ++ok;
                        if (fabs(s.centre_hz - c) > worst) worst = fabs(s.centre_hz - c);
                    }
                }
            CHECK(ok == n && worst < 3e3 + 0.004 * BW[i] * 1e6, "%.4g MHz at %.3g Msps: %d of %d, centre within %.0f Hz", BW[i], rate[r] / 1e6, ok, n, worst);
        }
        int bad = 0;
        for (int k = 0; k < 1000; ++k) {
            noise(rate[r], 3 + k % 7);
            P[DET_N / 2] += 3000;                                    // DC
            if (k & 1) P[DET_N / 2 + 40] += 5000;                    // a carrier
            bad += det_find(&W, P, rate[r], rate[r] * 0.98, 40e3, BW, NBW, &s);
        }
        CHECK(bad == 0, "noise, DC and a carrier at %.3g Msps: nothing found in 1000 looks (%d)", rate[r] / 1e6, bad);
    }
    noise(6857143, 5);
    add(6857143, 1.2e6, det_occupied_hz(0.333), 25, 0);
    CHECK(!det_find(&W, P, 6857143, 6.7e6, 40e3, BW, NBW, &s), "a channel beside the tuned frequency is not taken");
    add(6857143, 0, det_occupied_hz(1.0 / 3.0), 12, 0);
    CHECK(det_find(&W, P, 6857143, 6.7e6, 40e3, BW, NBW, &s) && fabs(s.bw_mhz[0] - 1.0 / 3) < 1e-6, "one on it is, also with a stronger one beside it");

    // ---- the decisions
    auto_rx_t a;
    memset(&a, 0, sizeof(a));
    CHECK(auto_poll(&a, 0, 0, 0) == AUTO_STAY, "off: nothing is done");
    auto_start(&a);
    const double two[2] = { 2.0, 1.7 }, six[2] = { 6.0, 0 }, eight[2] = { 8.0, 7.0 }, none[2] = { 0, 0 }, nar[2] = { 0.0625, 0 };
    CHECK(auto_poll(&a, 0, 0, 0) == AUTO_LOOK && auto_found(&a, none, 0, 6.1, 0) == AUTO_LOOK, "nothing there: look again");
    CHECK(auto_found(&a, six, 100, 6.1, 1) == AUTO_LOOK && auto_found(&a, two, 100, 6.1, 1) == AUTO_LOOK, "two looks that differ: look again");
    CHECK(auto_found(&a, two, 300, 6.1, 1) == AUTO_TUNE && a.n == 3 && auto_cur(&a).bw_mhz == 2.0 && !auto_cur(&a).t2, "2 MHz twice: DVB-T first, %d to try (1.7 MHz in DVB-T2 only)", a.n);
    CHECK(auto_poll(&a, 0, 0, 2) == AUTO_STAY && auto_poll(&a, 0, 0, 4.5) == AUTO_TUNE && auto_cur(&a).t2, "no packets: DVB-T2 next");
    CHECK(auto_poll(&a, 1, 0, 5) == AUTO_STAY && a.state == AUTO_LOCK, "packets: locked");
    CHECK(auto_poll(&a, 0, 0, 6.5) == AUTO_STAY && a.state == AUTO_LOCK, "a short fade: stays");
    CHECK(auto_poll(&a, 0, 0, 7.5) == AUTO_LOOK && a.state == AUTO_SCAN, "gone: looks again");
    (void)auto_found(&a, two, 0, 6.1, 8);
    CHECK(auto_found(&a, two, 0, 6.1, 8) == AUTO_TUNE && auto_cur(&a).t2, "the same width again: what worked before comes first");
    auto_start(&a);
    (void)auto_found(&a, eight, 0, 6.1, 0);
    CHECK(auto_found(&a, eight, 0, 6.1, 0) == AUTO_TUNE && a.n == 2 && !a.list[0].t2 && !a.list[1].t2, "8 MHz: no DVB-T2");
    auto_start(&a);
    (void)auto_found(&a, six, 0, 0, 0);
    CHECK(auto_found(&a, six, 0, 0, 0) == AUTO_TUNE && a.n == 1, "a receiver without DVB-T2: DVB-T only");
    CHECK(auto_poll(&a, 0, 0, 9) == AUTO_LOOK && a.state == AUTO_SCAN, "nothing worked: looks again");
    auto_start(&a);
    (void)auto_found(&a, nar, 0, 6.1, 0);
    (void)auto_found(&a, nar, 0, 6.1, 0);
    CHECK(auto_poll(&a, 0, 0, 13) == AUTO_STAY && auto_poll(&a, 0, 1, 20) == AUTO_STAY && auto_poll(&a, 0, 0, 20) == AUTO_TUNE, "62.5 kHz has 14 s, longer when the standard is known to be right");
    auto_start(&a);
    auto_resume(&a, 0.333, 1, 0);
    CHECK(auto_poll(&a, 0, 0, 3) == AUTO_STAY && auto_poll(&a, 1, 0, 4) == AUTO_STAY && a.state == AUTO_LOCK, "after a restart: the saved channel without a look");
    // DVB-T2: L1 decodes, but no packets come
    auto_pkts_t p = { 0, 0.0 };
    CHECK(!auto_pkts(&p, 0, 1.5, 50) && !auto_pkts(&p, 0, 1.5, 51), "no packets yet");
    CHECK(auto_pkts(&p, 40, 1.5, 52) && auto_pkts(&p, 40, 1.5, 53.4) && !auto_pkts(&p, 40, 1.5, 53.6), "packets, then none for longer than between two frames");
    p = (auto_pkts_t){ 0, 0.0 };
    auto_start(&a);
    (void)auto_found(&a, six, 0, 6.1, 0);
    (void)auto_found(&a, six, 0, 6.1, 0);
    int st = AUTO_STAY;
    for (double t = 0; t < 30 && a.state == AUTO_TRY; t += 0.05) st = auto_poll(&a, auto_pkts(&p, 0, 1.5, t), 1, t);
    CHECK(st == AUTO_LOOK && a.state == AUTO_SCAN && a.locks == 0, "the right standard without a packet is no lock: looks again");
    auto_stop(&a);
    CHECK(auto_found(&a, six, 0, 6.1, 0) == AUTO_STAY && auto_poll(&a, 0, 0, 99) == AUTO_STAY, "switched off during a look: nothing is tuned");
    puts(g_fail ? "FAIL" : "ALL PASS");
    return g_fail;
}
