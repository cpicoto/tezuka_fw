// Bench for rx_slide.v against an exact rotation: every sample within one step, no spur, the bypass at 0,
// the limits at full scale, and input that does not come with every clock.
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>
#include "Vrx_slide.h"
#include "verilated.h"

typedef std::complex<double> cd;
static int fails = 0;
static void check(bool ok, const char* what, int step, double v) {
    if (!ok) { std::printf("FAIL  rx_slide step %d: %s (%.4f)\n", step, what, v); fails++; }
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    auto* d = new Vrx_slide;
    auto tick = [&]() { d->clk = 0; d->eval(); d->clk = 1; d->eval(); };
    std::mt19937 rng(1);
    double worst = 0, worst_spur = -999;
    static const int steps[] = {0, 1, -1, 20, -20, 27, 105, 209, -209, 255, 256, 257, 511, -511, -512};
    for (int gap = 0; gap < 2; gap++)
        for (int step : steps) {
            d->rst_n = 0; d->step = step & 0x3FF; d->in_valid = 0;
            for (int i = 0; i < 8; i++) tick();
            d->rst_n = 1;
            const int N = 8192;
            std::uniform_int_distribution<int> u(-23000, 23000);   // the corner stays below full scale
            std::vector<cd> in, out;
            for (int n = 0; n < N + 16;) {
                const bool go = n < N + 16 && (!gap || (rng() & 3) == 0);
                const int i = u(rng), q = u(rng);
                d->in_valid = go; d->in_i = i; d->in_q = q;
                if (step == 0) {   // combinational
                    d->clk = 0; d->eval();
                    check(d->out_valid == go && (int16_t)d->out_i == i && (int16_t)d->out_q == q, "the bypass changes a sample", 0, n);
                    d->clk = 1; d->eval();
                } else {
                    tick();
                    if (d->out_valid) out.push_back(cd((int16_t)d->out_i, (int16_t)d->out_q));
                }
                if (go) { in.push_back(cd(i, q)); n++; }
            }
            if (step == 0) continue;
            double e = 0;
            const size_t m = std::min(in.size(), out.size());
            check(m >= (size_t)N, "samples missing", step, (double)m);
            for (size_t n = 0; n < m; n++) {
                const double a = 2 * M_PI * (double)(((long)n * step) % 1024) / 1024.0;
                const cd w = in[n] * std::polar(1.0, a) - out[n];
                e = std::max(e, std::max(std::fabs(w.real()), std::fabs(w.imag())));
            }
            check(e < 2.2, "error against the exact rotation", step, e);   // half a step rounding, 23000 * 1.4 / 32768 the table
            worst = std::max(worst, e);
            // a constant: only one line may come out
            d->rst_n = 0; for (int i = 0; i < 8; i++) tick(); d->rst_n = 1;
            std::vector<cd> t;
            d->in_valid = 1; d->in_i = 20000; d->in_q = 0;
            while (t.size() < 1024) { tick(); if (d->out_valid) t.push_back(cd((int16_t)d->out_i, (int16_t)d->out_q)); }
            double line = 0, spur = 0;
            for (int k = 0; k < 1024; k++) {
                cd s = 0;
                for (int n = 0; n < 1024; n++) s += t[n] * std::polar(1.0, -2 * M_PI * (double)((k * n) % 1024) / 1024.0);
                if (k == ((step + 1024) & 1023)) line = std::norm(s); else spur = std::max(spur, std::norm(s));
            }
            const double db = 10 * std::log10((spur + 1e-9) / line);
            check(db < -90, "a spur", step, db);
            worst_spur = std::max(worst_spur, db);
        }
    // full scale in both: limited, never turned over
    d->rst_n = 0; d->step = 128; d->in_valid = 0; for (int i = 0; i < 8; i++) tick(); d->rst_n = 1;
    d->in_valid = 1; d->in_i = 32767; d->in_q = -32768;
    int peak = 0;
    for (int n = 0, k = 0; n < 200; n++) {
        tick();
        if (!d->out_valid) continue;
        const cd w = cd(32767, -32768) * std::polar(1.0, 2 * M_PI * (double)((k * 128) % 1024) / 1024.0); k++;
        const double i = std::min(32767.0, std::max(-32768.0, w.real())), q = std::min(32767.0, std::max(-32768.0, w.imag()));
        check(std::fabs(i - (int16_t)d->out_i) < 3 && std::fabs(q - (int16_t)d->out_q) < 3, "the limiter", 128, n);
        peak = std::max(peak, std::abs((int)(int16_t)d->out_i));
    }
    check(peak >= 32767, "full scale was not reached", 128, peak);
    if (!fails) std::printf("PASS  rx_slide: within %.2f steps of the exact rotation, spurs below %.0f dB, limits and bypass right\n", worst, worst_spur);
    return fails > 0;
}
