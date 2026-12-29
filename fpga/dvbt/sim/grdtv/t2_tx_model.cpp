// DVB-T2 transmitter model: transport stream to baseband samples with our own chain
// (app/dvbt/src/dvbt2_tx.h and dvbt2_frame.h), a double precision IFFT standing in for the
// FPGA's. The counterpart of grdtv_t2_tx.py without GNU Radio, and the only source of the
// modes gr-dtv does not make (T2 version 1.2.1 / 1.3.1 signalling, scrambled L1-post).
//
//   t2_tx_model IN.ts OUT.cf32 [--mod 0..3] [--rate 0..5] [--gi 0..3] [--pp 1..7]
//               [--symbols 200] [--blocks N] [--ti N] [--rot] [--l1mod 0..3] [--frames 4]
//               [--version 0..2] [--l1scramble] [--superframe 2] [--cell N] [--network N]
//               [--system N] [--freq Hz]
//
// IN.ts must hold enough 188-byte packets for the frames asked for. Without --blocks the frame
// is filled with as many FEC blocks as fit. The output has unit mean power in the symbols;
// the sample rate is 8/7 x bandwidth (48/7 MS/s for 6 MHz).
//
// Build: g++ -std=c++20 -O3 -I app/dvbt/src -I app/zynqrx/include -I app/zynqrx/src
//            t2_tx_model.cpp app/dvbt/src/dvbt2_tx.cpp app/zynqrx/src/t2fec.cpp
//            app/zynqrx/src/t2fec_tables.cpp app/zynqrx/src/ldpc.cpp -lpthread
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "dvbt2_tx.h"

typedef std::complex<double> cd;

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

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: t2_tx_model IN.ts OUT.cf32 [options], see the head of t2_tx_model.cpp\n"); return 2; }
    std::string in = argv[1], out = argv[2];
    dvbt2_cfg_t c;
    memset(&c, 0, sizeof c);
    int frames = 4;
    c.pp = 4; c.num_t2_frames = 2; c.data_symbols = 200;
    c.network_id = 0x3085; c.t2_system_id = 0x8001; c.frequency = 729833333u; c.plp_group_id = 1;
    for (int i = 3; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return strtol(argv[++i], nullptr, 0); };
        if (a == "--mod") c.plp_mod = (int)val();
        else if (a == "--rate") c.plp_cod = (int)val();
        else if (a == "--blocks") c.fec_blocks = (int)val();
        else if (a == "--symbols") c.data_symbols = (int)val();
        else if (a == "--frames") frames = (int)val();
        else if (a == "--gi") c.gi = (int)val();
        else if (a == "--pp") c.pp = (int)val();
        else if (a == "--ti") c.ti_blocks = (int)val();
        else if (a == "--l1mod") c.l1_mod = (int)val();
        else if (a == "--version") c.t2_version = (int)val();
        else if (a == "--superframe") c.num_t2_frames = (int)val();
        else if (a == "--cell") c.cell_id = (int)val();
        else if (a == "--network") c.network_id = (int)val();
        else if (a == "--system") c.t2_system_id = (int)val();
        else if (a == "--freq") c.frequency = (uint32_t)val();
        else if (a == "--rot") c.plp_rotation = 1;
        else if (a == "--l1scramble") c.l1_scrambled = 1;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    if (c.fec_blocks == 0) c.fec_blocks = dvbt2_tx_max_fec_blocks(&c);
    int err = 0;
    dvbt2_tx_t* tx = dvbt2_tx_open(&c, &err);
    if (!tx) { fprintf(stderr, "mode rejected (error %d)\n", err); return 1; }
    const dvbt2_frame_t* f = dvbt2_tx_layout(tx);
    const size_t fb = (size_t)dvbt2_tx_frame_bytes(tx);
    const int guard = DVBT2_FFT >> (5 - c.gi);

    FILE* fi = fopen(in.c_str(), "rb");
    FILE* fo = fopen(out.c_str(), "wb");
    if (!fi || !fo) { fprintf(stderr, "cannot open %s\n", fi ? out.c_str() : in.c_str()); return 2; }
    std::vector<uint8_t> ts(fb);
    std::vector<dvbt2_cf> cells((size_t)f->frame_cells), sym((size_t)(DVBT2_FFT + guard));
    std::vector<cd> x(DVBT2_FFT);
    dvbt2_cf car[DVBT2_K_TOTAL];
    const double sc = DVBT2_IFFT_SCALE;
    size_t samples = 0;
    for (int fr = 0; fr < frames; fr++) {
        if (fread(ts.data(), 1, fb, fi) != fb) { fprintf(stderr, "%s: too short, %zu bytes needed per T2 frame\n", in.c_str(), fb); return 1; }
        dvbt2_tx_frame(tx, ts.data(), cells.data());
        fwrite(f->p1, sizeof(dvbt2_cf), DVBT2_P1_LEN, fo);
        const dvbt2_cf* p = cells.data();
        for (int l = 0; l < f->symbols; l++) {
            p += dvbt2_symbol_carriers(f, l, p, car);
            std::fill(x.begin(), x.end(), cd(0.0, 0.0));
            for (int k = 0; k < DVBT2_K_TOTAL; k++) x[(size_t)((k - 852 + DVBT2_FFT) % DVBT2_FFT)] = cd(car[k].re, car[k].im);
            ifft(x);
            for (int i = 0; i < DVBT2_FFT; i++) {
                sym[(size_t)(guard + i)].re = (float)(x[(size_t)i].real() * sc);
                sym[(size_t)(guard + i)].im = (float)(x[(size_t)i].imag() * sc);
            }
            memcpy(sym.data(), &sym[DVBT2_FFT], sizeof(dvbt2_cf) * (size_t)guard);
            fwrite(sym.data(), sizeof(dvbt2_cf), sym.size(), fo);
        }
        samples += DVBT2_P1_LEN + (size_t)f->symbols * sym.size();
    }
    fclose(fi);
    if (fclose(fo)) { fprintf(stderr, "write error on %s\n", out.c_str()); return 2; }
    double frame_s = (double)(samples / (size_t)frames) / (48e6 / 7);
    printf("[t2_tx_model] %d T2 frames of %d+%d symbols, %d FEC blocks, %zu TS bytes per frame, %zu samples; at 6 MHz a frame "
           "lasts %.1f ms and carries %.1f kbit/s\n", frames, DVBT2_N_P2, c.data_symbols, c.fec_blocks, fb, samples,
           1e3 * frame_s, (double)fb * 8 / frame_s / 1e3);
    dvbt2_tx_close(tx);
    return 0;
}
