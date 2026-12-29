// What the radio does to a signal, for the benches: the LO beside the channel (the samples then stand at
// -step / 1024 of their rate) and the faults at the LO: leakage that moves, the slow notch of the DC
// tracking, and the I/Q image. Amounts as found with a Fishball 7020 in 62.5 kHz, on the bad side.
#pragma once
#include <cmath>
#include <complex>
#include <random>
#include <vector>

static inline void lo_beside(std::vector<std::complex<double>>& x, int step, bool faults, double fs = 6857142.857) {
    typedef std::complex<double> cd;
    double p = 0;
    for (auto& v : x) p += std::norm(v);
    const double rms = std::sqrt(p / (double)(x.empty() ? 1 : x.size()));
    std::mt19937 rng(9);
    std::normal_distribution<double> g(0.0, 0.1 / std::sqrt(2.0));
    const double a = 1.0 - std::exp(-2.0 * M_PI * 50.0 / fs);     // the notch: 50 Hz
    const size_t hold = (size_t)(fs / 20.0);                      // the leakage moves 20 times a second
    cd dc(0.2, 0.0), low(0.2 * rms, 0.0);
    for (size_t n = 0; n < x.size(); n++) {
        x[n] *= std::polar(1.0, -2.0 * M_PI * (double)(((long)n * step) % 1024) / 1024.0);
        if (!faults) continue;
        if (n % hold == hold / 2) dc = cd(0.2 + g(rng), g(rng));
        x[n] += 0.0316 * std::conj(x[n]) + dc * rms;
        low += a * (x[n] - low);
        x[n] -= low;
    }
}
