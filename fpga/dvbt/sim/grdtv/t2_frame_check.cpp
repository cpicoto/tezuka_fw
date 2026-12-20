// DVB-T2 phase T0: the frame builder of app/dvbt/src/dvbt2_frame.h against the stage dumps of
// grdtv_t2_tx.py --dump (doc/dvbt2/implementation_plan.md).
//
//   t2_frame_check DIR --mod 0..3 --rate 0..5 --blocks N --symbols N [--frames 2] [--gi 0..3]
//                  [--pp 1..7] [--ti N] [--rot] [--l1mod 0..3]
//
// Each stage is fed with gr-dtv's dump of the stage before it and compared with gr-dtv's dump
// of that stage: frame mapper (L1-pre, L1-post, P2 mapping, dummy cells), frequency
// interleaver, pilot insertion (through an IFFT here; the FPGA has its own), guard interval
// and P1. A last check runs our whole chain from the PLP cells to the transmitted samples.
// Cells must be equal; samples that went through gr-dtv's single precision IFFT must agree to
// 1e-5 (the signal has unit mean power). Exit code 0 when every check passes.
//
// Build: g++ -std=c++17 -O2 -I app/dvbt/src t2_frame_check.cpp -o t2_frame_check
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "dvbt2_frame.h"

typedef std::complex<double> cd;

static std::vector<dvbt2_cf> load(const std::string& path, size_t want) {
    std::vector<dvbt2_cf> v;
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) { fprintf(stderr, "cannot open %s\n", path.c_str()); exit(2); }
    fseek(fp, 0, SEEK_END);
    size_t n = (size_t)ftell(fp) / sizeof(dvbt2_cf);
    fseek(fp, 0, SEEK_SET);
    if (n < want) { fprintf(stderr, "%s: %zu items, expected %zu (wrong mode?)\n", path.c_str(), n, want); exit(2); }
    v.resize(want);
    if (fread(v.data(), sizeof(dvbt2_cf), want, fp) != want) { fprintf(stderr, "%s: read error\n", path.c_str()); exit(2); }
    fclose(fp);
    return v;
}

static int g_fail = 0;
// Compare `n` items; `tol` 0 asks for equal values.
static void compare(const char* what, const dvbt2_cf* a, const dvbt2_cf* ref, size_t n, double tol) {
    size_t bad = 0, first = 0;
    double worst = 0;
    for (size_t i = 0; i < n; i++) {
        double e = std::max(std::fabs((double)a[i].re - ref[i].re), std::fabs((double)a[i].im - ref[i].im));
        if (e > worst) worst = e;
        if (e > tol) { if (!bad) first = i; bad++; }
    }
    if (bad) {
        printf("FAIL  %-44s %zu of %zu differ (first at %zu, largest difference %.3g)\n", what, bad, n, first, worst);
        g_fail++;
    } else {
        printf("ok    %-44s %zu items, largest difference %.3g\n", what, n, worst);
    }
}

// in-place inverse FFT without scaling (exponent +j), n a power of two
static void ifft(std::vector<cd>& x) {
    size_t n = x.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(x[i], x[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        double ang = 2.0 * M_PI / (double)len;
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

// One frame of interleaved cells -> time-domain symbols of 2048 samples
static void modulate(const dvbt2_frame_t* f, const dvbt2_cf* cells, dvbt2_cf* out) {
    std::vector<cd> x(DVBT2_FFT);
    dvbt2_cf car[DVBT2_K_TOTAL];
    const double sc = DVBT2_IFFT_SCALE;
    for (int l = 0; l < f->symbols; l++) {
        cells += dvbt2_symbol_carriers(f, l, cells, car);
        std::fill(x.begin(), x.end(), cd(0.0, 0.0));
        for (int k = 0; k < DVBT2_K_TOTAL; k++) x[(size_t)((k - 852 + DVBT2_FFT) % DVBT2_FFT)] = cd(car[k].re, car[k].im);
        ifft(x);
        for (int i = 0; i < DVBT2_FFT; i++) {
            out[i].re = (float)(x[(size_t)i].real() * sc);
            out[i].im = (float)(x[(size_t)i].imag() * sc);
        }
        out += DVBT2_FFT;
    }
}

// P1, then every symbol with its guard interval
static void add_guard_p1(const dvbt2_frame_t* f, const dvbt2_cf* syms, int guard, dvbt2_cf* out) {
    memcpy(out, f->p1, sizeof f->p1);
    out += DVBT2_P1_LEN;
    for (int l = 0; l < f->symbols; l++) {
        memcpy(out, syms + DVBT2_FFT - guard, sizeof(dvbt2_cf) * (size_t)guard);
        memcpy(out + guard, syms, sizeof(dvbt2_cf) * DVBT2_FFT);
        out += guard + DVBT2_FFT;
        syms += DVBT2_FFT;
    }
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: t2_frame_check DIR --mod M --rate R --blocks N --symbols N [...]\n"); return 2; }
    std::string dir = argv[1];
    dvbt2_cfg_t c;
    memset(&c, 0, sizeof c);
    int frames = 2;
    c.pp = 4; c.num_t2_frames = 2; c.data_symbols = 200;
    // what gr-dtv's frame mapper puts in the L1 fields it does not take as parameters
    c.network_id = 0x3085; c.t2_system_id = 0x8001; c.frequency = 729833333u; c.plp_group_id = 1;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return atoi(argv[++i]); };
        if (a == "--mod") c.plp_mod = val();
        else if (a == "--rate") c.plp_cod = val();
        else if (a == "--blocks") c.fec_blocks = val();
        else if (a == "--symbols") c.data_symbols = val();
        else if (a == "--frames") frames = val();
        else if (a == "--gi") c.gi = val();
        else if (a == "--pp") c.pp = val();
        else if (a == "--ti") c.ti_blocks = val();
        else if (a == "--l1mod") c.l1_mod = val();
        else if (a == "--rot") c.plp_rotation = 1;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    if (c.plp_cod > 5) { c.lite = 1; c.t2_version = 2; } // 1/3 and 2/5: T2-Lite
    static dvbt2_frame_t f;
    int rc = dvbt2_frame_init(&f, &c);
    if (rc) { printf("FAIL  dvbt2_frame_init returned %d\n", rc); return 1; }
    int guard = DVBT2_FFT >> (5 - c.gi);
    size_t fc = (size_t)f.frame_cells, ns = (size_t)f.symbols * DVBT2_FFT;
    size_t fs = DVBT2_P1_LEN + (size_t)f.symbols * (size_t)(DVBT2_FFT + guard);
    printf("frame: %d+%d symbols, %zu cells (L1-pre %d, L1-post %d, PLP %d, dummy %d, closing symbol %s), %zu samples\n",
           DVBT2_N_P2, c.data_symbols, fc, DVBT2_L1PRE_CELLS, f.l1post_cells, f.plp_cells, f.dummy_cells,
           f.n_fc ? "yes" : "no", fs);

    auto plp = load(dir + "/07_cellint.cf32", (size_t)frames * (size_t)f.plp_cells);
    auto ref8 = load(dir + "/08_framemap.cf32", (size_t)frames * fc);
    auto ref9 = load(dir + "/09_freqint.cf32", (size_t)frames * fc);
    auto ref10 = load(dir + "/10_ofdm.cf32", (size_t)frames * ns);
    auto ref11 = load(dir + "/11_iq.cf32", (size_t)frames * fs);
    std::vector<dvbt2_cf> a(fc), b(fc), s(ns), iq(fs), chain((size_t)frames * fs);
    std::vector<dvbt2_cf> all8((size_t)frames * fc), all9((size_t)frames * fc), all10((size_t)frames * ns), all11((size_t)frames * fs);

    for (int fr = 0; fr < frames; fr++) {
        size_t o = (size_t)fr;
        // stage by stage, each from gr-dtv's input
        dvbt2_frame_map(&f, fr, &plp[o * (size_t)f.plp_cells], &all8[o * fc]);
        dvbt2_freq_interleave(&f, &ref8[o * fc], &all9[o * fc]);
        modulate(&f, &ref9[o * fc], &all10[o * ns]);
        add_guard_p1(&f, &ref10[o * ns], guard, &all11[o * fs]);
        // the whole chain from the PLP cells
        dvbt2_frame_map(&f, fr, &plp[o * (size_t)f.plp_cells], a.data());
        dvbt2_freq_interleave(&f, a.data(), b.data());
        modulate(&f, b.data(), s.data());
        add_guard_p1(&f, s.data(), guard, &chain[o * fs]);
    }
    // the L1 cells on their own first, so that a signalling error is named as such
    {
        int l1 = (DVBT2_L1PRE_CELLS + f.l1post_cells) / DVBT2_N_P2, pre = DVBT2_L1PRE_CELLS / DVBT2_N_P2;
        std::vector<dvbt2_cf> x, y, xp, yp;
        for (int fr = 0; fr < frames; fr++)
            for (int n = 0; n < DVBT2_N_P2; n++)
                for (int j = 0; j < l1; j++) {
                    size_t i = (size_t)fr * fc + (size_t)(n * DVBT2_C_P2 + j);
                    (j < pre ? x : xp).push_back(all8[i]);
                    (j < pre ? y : yp).push_back(ref8[i]);
                }
        compare("L1-pre cells", x.data(), y.data(), x.size(), 0.0);
        compare("L1-post cells", xp.data(), yp.data(), xp.size(), 0.0);
    }
    compare("frame mapper (08)", all8.data(), ref8.data(), all8.size(), 0.0);
    compare("frequency interleaver (09)", all9.data(), ref9.data(), all9.size(), 0.0);
    compare("pilots and IFFT (10)", all10.data(), ref10.data(), all10.size(), 1e-5);
    compare("guard interval and P1 (11)", all11.data(), ref11.data(), all11.size(), 1e-5);
    compare("whole chain, PLP cells to samples", chain.data(), ref11.data(), chain.size(), 1e-5);
    // P1 alone: it is computed here in double precision, in gr-dtv through a single precision FFT
    compare("P1 symbol", f.p1, ref11.data(), DVBT2_P1_LEN, 1e-5);
    printf("%s\n", g_fail ? "t2_frame_check: FAILED" : "t2_frame_check: all checks passed");
    return g_fail ? 1 : 0;
}
