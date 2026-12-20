// DVB-T2 reference receiver for simulation: baseband samples of a 2K SISO T2 signal back to
// the transport stream, with nothing known in advance but the sample alignment (or --search).
//
//   t2_rx_model IQ.cf32 [--out file.ts] [--ref 00_ts.u8] [--offset N | --search | --track]
//               [--cs16] [--frames N] [--snr dB] [--expect-frames N] [--quiet]
//
//   P1          --search finds the first P1 by correlation with the known 2K SISO P1 symbol;
//               otherwise the first frame starts at sample --offset (default 0)
//   front end   FFT of each symbol, channel from the P2 pilots (every third carrier), held for
//               the frame, with one complex correction per symbol from that symbol's pilots.
//               Good for simulation output and clean files; it does not track a clock offset.
//   back end    app/dvbt/src/dvbt2_rx.h: L1-pre and L1-post (guard interval found by trying
//               the four), then the PLP to 188-byte packets
//
// --track is for captures off the air (or off a cable): a carrier frequency offset of up to
// 12 carrier spacings either way, a sample clock some tens of ppm off, any level. It finds the
// fractional frequency offset from the guard intervals, the integer part and the frame start
// from P1, looks for P1 again at every frame, opens the FFT window a quarter of the guard
// interval early and corrects a phase slope per symbol from its pilots. The input must be at
// the T2 sample rate (8/7 x bandwidth); nothing is resampled. --cs16 reads 16-bit I/Q.
//
// --snr adds white noise (dB relative to the mean signal power) before anything else.
// --ref compares the recovered stream with the transport stream the transmitter was given.
// Exit code 0 when every FEC block of every frame decoded, the packet CRCs are good, the
// stream equals --ref (if given) and at least --expect-frames frames were found (default 1).
//
// Build: g++ -std=c++20 -O3 -I app/dvbt/src -I app/zynqrx/include -I app/zynqrx/src
//            t2_rx_model.cpp app/dvbt/src/dvbt2_rx.cpp app/zynqrx/src/t2fec.cpp
//            app/zynqrx/src/t2fec_tables.cpp app/zynqrx/src/ldpc.cpp -lpthread
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "dvbt2_rx.h"

typedef std::complex<double> cd;

template <class T>
static std::vector<T> load(const std::string& path) {
    std::vector<T> v;
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) { fprintf(stderr, "cannot open %s\n", path.c_str()); exit(2); }
    fseek(fp, 0, SEEK_END);
    size_t n = (size_t)ftell(fp) / sizeof(T);
    fseek(fp, 0, SEEK_SET);
    v.resize(n);
    if (n && fread(v.data(), sizeof(T), n, fp) != n) { fprintf(stderr, "%s: read error\n", path.c_str()); exit(2); }
    fclose(fp);
    return v;
}

// in-place FFT without scaling, n a power of two; sign +1 = inverse (exponent +j), -1 = forward
static void fft(std::vector<cd>& x, int sign) {
    size_t n = x.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(x[i], x[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        double ang = sign * 2.0 * M_PI / (double)len;
        cd wl(std::cos(ang), std::sin(ang));
        for (size_t i = 0; i < n; i += len) {
            cd w(1.0, 0.0);
            for (size_t k = 0; k < len / 2; k++) {
                cd u = x[i + k], v = x[i + k + len / 2] * w;
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

// carriers 0..1704 of the symbol whose useful part starts at sample `at` + `adv`: the window is
// opened `adv` samples early (inside the guard interval) and the phase slope that causes is taken out
static void carriers(const std::vector<dvbt2_cf>& iq, size_t at, std::vector<cd>& car, int adv = 0) {
    std::vector<cd> x(DVBT2_FFT);
    for (int i = 0; i < DVBT2_FFT; i++) x[(size_t)i] = cd(iq[at + (size_t)i].re, iq[at + (size_t)i].im);
    fft(x, -1);
    car.resize(DVBT2_K_TOTAL);
    for (int k = 0; k < DVBT2_K_TOTAL; k++) car[(size_t)k] = x[(size_t)((k - 852 + DVBT2_FFT) % DVBT2_FFT)];
    if (adv)
        for (int k = 0; k < DVBT2_K_TOTAL; k++) {
            double ph = 2.0 * M_PI * (double)adv * (k - 852) / DVBT2_FFT;
            car[(size_t)k] *= cd(std::cos(ph), std::sin(ph));
        }
}

// reference value of the pilot at carrier k of symbol `sym`; 0 when the carrier is not a pilot
static double pilot_ref(const dvbt2_frame_t* f, const uint8_t* map, int sym, int k) {
    double a;
    switch (map[k]) {
    case DVBT2_CAR_P2: a = f->p2_amp; break;
    case DVBT2_CAR_SCATTERED: a = f->sp_amp; break;
    case DVBT2_CAR_CONTINUAL: a = f->cp_amp; break;
    default: return 0.0;
    }
    return (f->prbs[k] ^ f->pn[sym]) ? -a : a;
}

static const uint8_t* sym_map(const dvbt2_frame_t* f, int sym) {
    if (sym < DVBT2_N_P2) return f->map_p2;
    if (f->n_fc && sym == f->symbols - 1) return f->map_fc;
    return f->map_data[sym % f->dy];
}

// Channel of one P2 symbol: at the pilots (every third carrier), linear in between
static void p2_channel(const dvbt2_frame_t* f, int sym, const std::vector<cd>& car, std::vector<cd>& h) {
    h.assign(DVBT2_K_TOTAL, cd(0, 0));
    for (int k = 0; k < DVBT2_K_TOTAL; k += 3) h[(size_t)k] = car[(size_t)k] / pilot_ref(f, f->map_p2, sym, k);
    for (int k = 0; k + 3 < DVBT2_K_TOTAL; k += 3) {
        h[(size_t)(k + 1)] = (2.0 * h[(size_t)k] + h[(size_t)(k + 3)]) / 3.0;
        h[(size_t)(k + 2)] = (h[(size_t)k] + 2.0 * h[(size_t)(k + 3)]) / 3.0;
    }
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: t2_rx_model IQ.cf32 [--out ts] [--ref ts] [--offset N | --search] [--frames N] [--snr dB]\n"); return 2; }
    std::string in = argv[1], outPath, refPath;
    long offset = 0;
    int maxFrames = 1 << 30, expectFrames = 1;
    bool search = false, quiet = false, track = false, cs16 = false;
    double snr = 1e9;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return std::string(argv[++i]); };
        if (a == "--out") outPath = val();
        else if (a == "--ref") refPath = val();
        else if (a == "--offset") offset = atol(val().c_str());
        else if (a == "--frames") maxFrames = atoi(val().c_str());
        else if (a == "--expect-frames") expectFrames = atoi(val().c_str());
        else if (a == "--snr") snr = atof(val().c_str());
        else if (a == "--search") search = true;
        else if (a == "--track") track = true;
        else if (a == "--cs16") cs16 = true;
        else if (a == "--quiet") quiet = true;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    std::vector<dvbt2_cf> iq;
    if (cs16) {
        auto raw = load<int16_t>(in);
        iq.resize(raw.size() / 2);
        for (size_t i = 0; i < iq.size(); i++) { iq[i].re = raw[2 * i] / 32768.0f; iq[i].im = raw[2 * i + 1] / 32768.0f; }
    } else {
        iq = load<dvbt2_cf>(in);
    }
    if (snr < 1e8) {
        double p = 0;
        for (auto& v : iq) p += (double)v.re * v.re + (double)v.im * v.im;
        p /= (double)iq.size();
        std::mt19937 rng(4321);
        std::normal_distribution<float> g(0.f, (float)std::sqrt(0.5 * p * std::pow(10.0, -snr / 10.0)));
        for (auto& v : iq) { v.re += g(rng); v.im += g(rng); }
    }

    // any valid configuration gives the P1 symbol and the P2 pilots: they are the same for all 2K SISO signals
    static dvbt2_frame_t probe;
    {
        dvbt2_cfg_t c;
        memset(&c, 0, sizeof c);
        c.pp = 4; c.num_t2_frames = 2; c.data_symbols = 16; c.fec_blocks = 1;
        if (dvbt2_frame_init(&probe, &c)) { fprintf(stderr, "internal: probe configuration rejected\n"); return 2; }
    }
    if (track) {
        // 1. fractional frequency offset: every guard interval repeats 2048 samples later, turned by the offset
        size_t span = std::min<size_t>(iq.size() > 2 * DVBT2_FFT ? iq.size() - 2 * DVBT2_FFT : 0, 400000);
        std::vector<cd> r(span);
        cd run(0, 0);
        const int win = 64;
        auto prod = [&](size_t n) { return cd(iq[n].re, iq[n].im) * std::conj(cd(iq[n + DVBT2_FFT].re, iq[n + DVBT2_FFT].im)); };
        double top = 0;
        for (size_t n = 0; n + win < span; n++) {
            if (n == 0) for (int k = 0; k < win; k++) run += prod((size_t)k);
            else run += prod(n + win - 1) - prod(n - 1);
            r[n] = run;
            top = std::max(top, std::abs(run));
        }
        cd sum(0, 0);
        for (size_t n = 0; n + win < span; n++) if (std::abs(r[n]) > 0.5 * top) sum += r[n];
        double frac = -std::arg(sum) / (2.0 * M_PI); // in carrier spacings, -0.5..0.5
        // 2. integer part and frame start: P1 at trial offsets of whole carrier spacings
        size_t n2 = 1;
        while (n2 < std::min<size_t>(iq.size(), 700000)) n2 <<= 1;
        if (n2 > iq.size()) n2 >>= 1;
        std::vector<cd> X(n2), Y(n2), P(n2);
        for (size_t n = 0; n < n2; n++) {
            double ph = -2.0 * M_PI * frac * (double)n / DVBT2_FFT;
            X[n] = cd(iq[n].re, iq[n].im) * cd(std::cos(ph), std::sin(ph));
        }
        fft(X, -1);
        double best = 0;
        int bestM = 0;
        size_t bestN = 0;
        for (int mtrial = -12; mtrial <= 12; mtrial++) {
            std::fill(P.begin(), P.end(), cd(0, 0));
            for (int k = 0; k < DVBT2_P1_LEN; k++) {
                double ph = 2.0 * M_PI * mtrial * (double)k / DVBT2_FFT;
                P[(size_t)k] = cd(probe.p1[k].re, probe.p1[k].im) * cd(std::cos(ph), std::sin(ph));
            }
            fft(P, -1);
            for (size_t n = 0; n < n2; n++) Y[n] = X[n] * std::conj(P[n]);
            fft(Y, +1);
            for (size_t n = 0; n + DVBT2_P1_LEN < n2; n++) {
                double v = std::norm(Y[n]);
                if (v > best) { best = v; bestM = mtrial; bestN = n; }
            }
        }
        // the first P1 of that offset within 3 dB of the best
        {
            std::fill(P.begin(), P.end(), cd(0, 0));
            for (int k = 0; k < DVBT2_P1_LEN; k++) {
                double ph = 2.0 * M_PI * bestM * (double)k / DVBT2_FFT;
                P[(size_t)k] = cd(probe.p1[k].re, probe.p1[k].im) * cd(std::cos(ph), std::sin(ph));
            }
            fft(P, -1);
            for (size_t n = 0; n < n2; n++) Y[n] = X[n] * std::conj(P[n]);
            fft(Y, +1);
            for (size_t n = 0; n + DVBT2_P1_LEN < n2; n++)
                if (std::norm(Y[n]) >= 0.5 * best) {
                    size_t mm = n;
                    while (mm + 1 < n2 && mm < n + 64 && std::norm(Y[mm + 1]) > std::norm(Y[mm])) mm++;
                    bestN = mm;
                    break;
                }
        }
        offset = (long)bestN;
        double cfo = frac + bestM; // carrier spacings
        for (size_t n = 0; n < iq.size(); n++) {
            double ph = -2.0 * M_PI * cfo * (double)n / DVBT2_FFT;
            cd v = cd(iq[n].re, iq[n].im) * cd(std::cos(ph), std::sin(ph));
            iq[n].re = (float)v.real();
            iq[n].im = (float)v.imag();
        }
        if (!quiet) printf("track: frequency offset %.3f carrier spacings (%.1f Hz at 6 MHz), first P1 at sample %ld\n", cfo, cfo * 48e6 / 7 / DVBT2_FFT, offset);
    }
    if (search) {
        // first sample where the correlation with P1 is within 3 dB of its largest value
        size_t span = iq.size() > DVBT2_P1_LEN ? iq.size() - DVBT2_P1_LEN : 0;
        if (span > 600000) span = 600000;
        std::vector<double> mag(span);
        double best = 0;
        for (size_t n = 0; n < span; n++) {
            double re = 0, im = 0;
            for (int k = 0; k < DVBT2_P1_LEN; k++) {
                const dvbt2_cf &x = iq[n + (size_t)k], &p = probe.p1[k];
                re += (double)x.re * p.re + (double)x.im * p.im;
                im += (double)x.im * p.re - (double)x.re * p.im;
            }
            mag[n] = re * re + im * im;
            if (mag[n] > best) best = mag[n];
        }
        offset = -1;
        for (size_t n = 0; n < span; n++)
            if (mag[n] >= 0.5 * best) {
                size_t m = n;
                while (m + 1 < span && m < n + 64 && mag[m + 1] > mag[m]) m++;
                offset = (long)m;
                break;
            }
        if (offset < 0) { printf("FAIL  no P1 found\n"); return 1; }
        if (!quiet) printf("P1 found at sample %ld\n", offset);
    }

    dvbt2_rx_t* rx = nullptr;
    dvbt2_cfg_t cfg;
    const dvbt2_frame_t* f = nullptr;
    int guard = 0, frames = 0, fail = 0;
    long badBlocks = 0, blocks = 0, crcErr = 0, packets = 0, iters = 0, bchFixed = 0, badHdr = 0;
    double n0Sum = 0;
    std::vector<uint8_t> ts;
    std::vector<cd> car, h, hsum;
    std::vector<dvbt2_cf> cells, p2((size_t)DVBT2_N_P2 * DVBT2_C_P2), eq(DVBT2_K_TOTAL);
    size_t at = (size_t)offset;

    while (frames < maxFrames) {
        dvbt2_l1_info_t info;
        if (!rx) {
            // guard interval: the one with which the L1 signalling decodes
            int rc = 1;
            for (int g = 0; g < 4 && rc; g++) {
                int G = DVBT2_FFT >> (5 - g);
                if (at + DVBT2_P1_LEN + (size_t)DVBT2_N_P2 * (size_t)(DVBT2_FFT + G) > iq.size()) continue;
                for (int l = 0; l < DVBT2_N_P2; l++) {
                    carriers(iq, at + DVBT2_P1_LEN + (size_t)l * (size_t)(DVBT2_FFT + G) + (size_t)(G - (track ? G / 4 : 0)), car, track ? G / 4 : 0);
                    p2_channel(&probe, l, car, h);
                    for (int k = 0; k < DVBT2_K_TOTAL; k++) {
                        cd v = car[(size_t)k] / h[(size_t)k];
                        eq[(size_t)k].re = (float)v.real();
                        eq[(size_t)k].im = (float)v.imag();
                    }
                    dvbt2_symbol_cells(&probe, l, eq.data(), &p2[(size_t)l * DVBT2_C_P2]);
                }
                rc = dvbt2_rx_l1(p2.data(), 0.05f, &cfg, &info);
                if (rc == 0 || rc == 3) guard = G;
                if (rc == 3) break;
            }
            if (rc) {
                if (frames == 0) { printf("FAIL  L1 signalling not decoded (code %d)\n", rc); fail++; }
                break;
            }
            int err = 0;
            rx = dvbt2_rx_open(&cfg, &err);
            if (!rx) { printf("FAIL  dvbt2_rx_open returned error %d for the signalled mode\n", err); fail++; break; }
            f = dvbt2_rx_layout(rx);
            cells.resize((size_t)f->frame_cells);
            static const char* mods[4] = {"QPSK", "16-QAM", "64-QAM", "256-QAM"};
            static const char* rates[8] = {"1/2", "3/5", "2/3", "3/4", "4/5", "5/6", "1/3", "2/5"};
            static const char* l1m[4] = {"BPSK", "QPSK", "16-QAM", "64-QAM"};
            if (!quiet)
                printf("L1: version %d, guard 1/%d, PP%d, %d data symbols, %d frames per superframe, L1-post %s; PLP %d: %s %s%s, "
                       "%d FEC blocks per frame, time interleaver blocks %d; cell 0x%04x network 0x%04x system 0x%04x, %u Hz\n",
                       cfg.t2_version, DVBT2_FFT / guard, cfg.pp, cfg.data_symbols, cfg.num_t2_frames, l1m[cfg.l1_mod], cfg.plp_id,
                       mods[cfg.plp_mod], rates[cfg.plp_cod], cfg.plp_rotation ? " rotated" : "", cfg.fec_blocks, cfg.ti_blocks,
                       cfg.cell_id, cfg.network_id, cfg.t2_system_id, cfg.frequency);
        }
        size_t frameLen = DVBT2_P1_LEN + (size_t)f->symbols * (size_t)(DVBT2_FFT + guard);
        const int adv = track ? guard / 4 : 0;
        if (track && frames > 0 && at >= 48 && at + 48 + DVBT2_P1_LEN <= iq.size()) {
            // the sample clocks differ: look for this frame's P1 around where it should be
            double best = -1;
            size_t bestAt = at;
            for (size_t n = at - 48; n <= at + 48; n++) {
                double re = 0, im = 0;
                for (int k = 0; k < DVBT2_P1_LEN; k++) {
                    const dvbt2_cf &x = iq[n + (size_t)k], &p = probe.p1[k];
                    re += (double)x.re * p.re + (double)x.im * p.im;
                    im += (double)x.im * p.re - (double)x.re * p.im;
                }
                if (re * re + im * im > best) { best = re * re + im * im; bestAt = n; }
            }
            at = bestAt;
        }
        if (at + frameLen > iq.size()) break;
        // channel: mean over the 8 P2 symbols
        hsum.assign(DVBT2_K_TOTAL, cd(0, 0));
        for (int l = 0; l < DVBT2_N_P2; l++) {
            carriers(iq, at + DVBT2_P1_LEN + (size_t)l * (size_t)(DVBT2_FFT + guard) + (size_t)(guard - adv), car, adv);
            p2_channel(f, l, car, h);
            for (int k = 0; k < DVBT2_K_TOTAL; k++) hsum[(size_t)k] += h[(size_t)k] / (double)DVBT2_N_P2;
        }
        size_t got = 0;
        double eSum = 0, slopePrev = 0;
        long eN = 0;
        for (int l = 0; l < f->symbols; l++) {
            const uint8_t* map = sym_map(f, l);
            carriers(iq, at + DVBT2_P1_LEN + (size_t)l * (size_t)(DVBT2_FFT + guard) + (size_t)(guard - adv), car, adv);
            cd num(0, 0);
            double den = 0;
            for (int k = 0; k < DVBT2_K_TOTAL; k++) {
                double r = pilot_ref(f, map, l, k);
                if (r == 0.0) continue;
                cd m = hsum[(size_t)k] * r;
                num += car[(size_t)k] * std::conj(m);
                den += std::norm(m);
            }
            cd c = den > 0 ? num / den : cd(1, 0);
            // Timing drift shows as a phase slope over the carriers. It moves little from one symbol
            // to the next, so start from the last symbol's slope and fit the rest: a weighted
            // least-squares line through the pilots' phases, which uses the whole width of the band.
            double slope = track ? slopePrev : 0;
            for (int pass = 0; track && pass < 2; pass++) {
                num = cd(0, 0);
                den = 0;
                for (int k = 0; k < DVBT2_K_TOTAL; k++) {
                    double r = pilot_ref(f, map, l, k);
                    if (r == 0.0) continue;
                    double ph = slope * (k - 852);
                    cd m2 = hsum[(size_t)k] * r * cd(std::cos(ph), std::sin(ph));
                    num += car[(size_t)k] * std::conj(m2);
                    den += std::norm(m2);
                }
                c = den > 0 ? num / den : cd(1, 0);
                double sw = 0, swk = 0, swkk = 0, swt = 0, swkt = 0;
                for (int k = 0; k < DVBT2_K_TOTAL; k++) {
                    double r = pilot_ref(f, map, l, k);
                    if (r == 0.0) continue;
                    double ph = slope * (k - 852);
                    cd z = car[(size_t)k] * std::conj(hsum[(size_t)k] * r * c * cd(std::cos(ph), std::sin(ph)));
                    double w = std::norm(hsum[(size_t)k] * r), th = std::arg(z), x = k - 852;
                    sw += w; swk += w * x; swkk += w * x * x; swt += w * th; swkt += w * x * th;
                }
                double d = sw * swkk - swk * swk;
                if (d > 0) slope += (sw * swkt - swk * swt) / d;
            }
            if (track) {
                slopePrev = slope;
                num = cd(0, 0);
                den = 0;
                for (int k = 0; k < DVBT2_K_TOTAL; k++) {
                    double r = pilot_ref(f, map, l, k);
                    if (r == 0.0) continue;
                    double ph = slope * (k - 852);
                    cd m2 = hsum[(size_t)k] * r * cd(std::cos(ph), std::sin(ph));
                    num += car[(size_t)k] * std::conj(m2);
                    den += std::norm(m2);
                }
                c = den > 0 ? num / den : cd(1, 0);
            }
            for (int k = 0; k < DVBT2_K_TOTAL; k++) {
                double ph = slope * (k - 852);
                cd v = car[(size_t)k] / (hsum[(size_t)k] * c * cd(std::cos(ph), std::sin(ph)));
                eq[(size_t)k].re = (float)v.real();
                eq[(size_t)k].im = (float)v.imag();
                double r = pilot_ref(f, map, l, k);
                if (r != 0.0 && l >= DVBT2_N_P2) { eSum += std::norm(v - r); eN++; }
            }
            got += (size_t)dvbt2_symbol_cells(f, l, eq.data(), &cells[got]);
        }
        float n0 = eN ? (float)(eSum / (double)eN / 2.0) : 0.01f;
        n0Sum += n0;
        // the L1 of this frame, for its frame index and as a check that the frame is where it should be
        int rc = dvbt2_rx_l1(cells.data(), n0 < 0.02f ? 0.02f : n0, &cfg, &info);
        size_t fb = (size_t)dvbt2_rx_frame_bytes(rx);
        ts.resize(ts.size() + fb);
        dvbt2_rx_stats_t st;
        dvbt2_rx_frame(rx, cells.data(), n0, &ts[ts.size() - fb], &st);
        if (!quiet)
            printf("frame %d: L1 %s (FRAME_IDX %d), %d of %d FEC blocks decoded, %.1f LDPC iterations per block, BCH corrected %d bits, "
                   "%d packets, %d CRC errors, noise %.1f dB below the cells\n",
                   frames, rc == 0 ? "ok" : "FAILED", info.frame_idx, st.blocks - st.bad_blocks, st.blocks,
                   (double)st.ldpc_iterations / st.blocks, st.bch_corrected, st.packets, st.crc_errors, -10.0 * std::log10(2.0 * n0));
        if (rc) fail++;
        badBlocks += st.bad_blocks; blocks += st.blocks; crcErr += st.crc_errors; packets += st.packets;
        iters += st.ldpc_iterations; bchFixed += st.bch_corrected; badHdr += st.bad_headers;
        frames++;
        at += frameLen;
    }
    if (frames < expectFrames) { printf("FAIL  %d T2 frames found, expected at least %d\n", frames, expectFrames); fail++; }
    if (badBlocks || crcErr || badHdr) fail++;
    printf("%s  %d T2 frames, %ld FEC blocks: %ld not decoded, %ld bad BB headers, %ld packets with %ld CRC errors; mean %.1f LDPC iterations; "
           "noise %.1f dB below the cells\n", (badBlocks || crcErr || badHdr) ? "FAIL" : "ok  ", frames, blocks, badBlocks, badHdr, packets, crcErr,
           blocks ? (double)iters / (double)blocks : 0.0, frames ? -10.0 * std::log10(2.0 * n0Sum / frames) : 0.0);
    if (!outPath.empty()) {
        FILE* fp = fopen(outPath.c_str(), "wb");
        if (!fp || fwrite(ts.data(), 1, ts.size(), fp) != ts.size()) { fprintf(stderr, "cannot write %s\n", outPath.c_str()); return 2; }
        fclose(fp);
    }
    if (!refPath.empty() && !ts.empty()) {
        auto ref = load<uint8_t>(refPath);
        // the recovered stream starts wherever the first frame did: find it in the reference
        size_t probeLen = std::min<size_t>(ts.size(), 564), where = ref.size();
        for (size_t o = 0; o + probeLen <= ref.size(); o++)
            if (memcmp(&ref[o], ts.data(), probeLen) == 0) { where = o; break; }
        if (where == ref.size()) { printf("FAIL  the recovered stream does not occur in %s\n", refPath.c_str()); fail++; }
        else {
            size_t n = std::min(ts.size(), ref.size() - where), bad = 0;
            for (size_t i = 0; i < n; i++) bad += ts[i] != ref[where + i];
            printf("%s  transport stream: %zu bytes compared with the transmitter's input (from its byte %zu), %zu differ\n",
                   bad ? "FAIL" : "ok  ", n, where, bad);
            if (bad) fail++;
        }
    }
    if (rx) dvbt2_rx_close(rx);
    printf("%s\n", fail ? "t2_rx_model: FAILED" : "t2_rx_model: passed");
    return fail ? 1 : 0;
}
