// cic_interp and cic_decim: a tone through both, and the image of it at the high rate.
//   tb R shift_tx shift_rx tone(of the low rate, e.g. 0.1) gaps(0 none, 1 at random, 2 a pause of 1 to 8 clocks now and then, 3 one request in 4 clocks)
// Prints the gain and the error of the tone after interpolation and decimation, against the
// 4 stage CIC response, and the level of the strongest image at the DAC.
#include "Vtb_cic.h"
#include "verilated.h"
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <vector>
typedef std::complex<double> cd;

static double sinc_r(double f, int R) {   // |H| of one CIC stage at f (of the low rate), DC = 1
    if (std::fabs(f) < 1e-12) return 1.0;
    return std::fabs(std::sin(M_PI * f) / (R * std::sin(M_PI * f / R)));
}
static cd tone_at(const std::vector<cd>& x, size_t a, size_t b, double f) {   // mean of x[n] e^-j2pi f n
    cd s = 0;
    for (size_t n = a; n < b; n++) s += x[n] * std::exp(cd(0, -2 * M_PI * f * (double)n));
    return s / (double)(b - a);
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 6) { std::fprintf(stderr, "args: R shift_tx shift_rx tone gaps\n"); return 2; }
    const int R = std::atoi(argv[1]), stx = std::atoi(argv[2]), srx = std::atoi(argv[3]), gaps = std::atoi(argv[5]);
    const double f = std::atof(argv[4]), amp = 8000.0;
    Vtb_cic* d = new Vtb_cic;
    d->ratio_m1 = R - 1; d->shift_tx = stx; d->shift_rx = srx; d->rst_n = 0; d->dac_req = 0; d->src_valid = 0;
    for (int i = 0; i < 8; i++) { d->clk = 0; d->eval(); d->clk = 1; d->eval(); }
    d->rst_n = 1;
    std::vector<cd> dac, rx;
    int pipe[3] = {0, 0, 0};
    long n_src = 0, clips = 0;
    unsigned lfsr = 0xACE1u, clk4 = 0;
    int pause = 0;
    const size_t want = 4096;
    while (rx.size() < want) {
        lfsr = (lfsr >> 1) ^ (-(lfsr & 1u) & 0xB400u);
        if (gaps == 2 && !pause && (lfsr & 63) == 0) pause = 1 + ((lfsr >> 8) & 7);
        d->dac_req = gaps == 1 ? ((lfsr & 3) != 0) : gaps == 2 ? pause == 0 : gaps == 3 ? (clk4++ & 3) == 0 : 1;
        if (pause) pause--;
        // the sample asked for 3 clocks ago
        d->src_valid = pipe[2];
        if (pipe[2]) {
            const double ph = 2 * M_PI * f * (double)n_src++;
            d->src_i = (short)std::lround(amp * std::cos(ph)); d->src_q = (short)std::lround(amp * std::sin(ph));
        }
        d->clk = 0; d->eval();
        const int req = d->src_req;
        if (d->dac_valid) { dac.push_back(cd((short)d->dac_i, (short)d->dac_q)); clips += d->dac_clip; }
        if (d->rx_valid) rx.push_back(cd((short)d->rx_i, (short)d->rx_q));
        d->clk = 1; d->eval();
        pipe[2] = pipe[1]; pipe[1] = pipe[0]; pipe[0] = req;
    }
    // The tone at the DAC (f / R of the high rate) and after the decimator (f of the low rate)
    const size_t a = 512;
    const double g_tx = std::abs(tone_at(dac, a * R, dac.size(), f / R)) / amp;
    const double g_rx = std::abs(tone_at(rx, a, rx.size(), f)) / amp;
    const double h4 = std::pow(sinc_r(f, R), 4);
    const double k_tx = std::pow((double)R, 3) / std::pow(2.0, stx), k_rx = std::pow((double)R, 4) / std::pow(2.0, srx);
    double img = 0;
    for (int k = 1; k < R; k++) {
        img = std::fmax(img, std::abs(tone_at(dac, a * R, dac.size(), (f + k) / R)));
    }
    // What is left after the tone is taken out of the decimator output
    const cd t = tone_at(rx, a, rx.size(), f);
    double err = 0, sig = 0;
    for (size_t n = a; n < rx.size(); n++) {
        const cd e = rx[n] - t * std::exp(cd(0, 2 * M_PI * f * (double)n));
        err += std::norm(e); sig += std::norm(rx[n]);
    }
    const double e_tx = 20 * std::log10(g_tx / (k_tx * h4)), e_rx = 20 * std::log10(g_rx / (k_tx * k_rx * h4 * h4));
    const double img_db = 20 * std::log10(img / (g_tx * amp) + 1e-12), snr = 10 * std::log10(sig / (err + 1e-9));
    // below about -74 dB the 16 bit rounding is what is measured
    const double img_want = 20 * std::log10(std::pow(sinc_r(1 - f, R) / sinc_r(f, R), 4));
    const int ok = std::fabs(e_tx) < 0.05 && std::fabs(e_rx) < 0.05 && img_db < std::fmax(img_want + 1.0, -73.0) && snr > 60.0 && clips == 0;
    std::printf("R %d tone %.3f gaps %d: DAC gain %.3f (error %.3f dB), loop gain %.3f (error %.3f dB), image %.1f dB (CIC %.1f), tone to rest %.1f dB, clips %ld: %s\n",
                R, f, gaps, g_tx, e_tx, g_rx, e_rx, img_db, img_want, snr, clips, ok ? "OK" : "FAIL");
    delete d;
    return ok ? 0 : 1;
}
