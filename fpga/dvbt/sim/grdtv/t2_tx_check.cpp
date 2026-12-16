// DVB-T2 phase T0 / T1: the whole software transmit chain (app/dvbt/src/dvbt2_tx.h: transport
// stream bytes to the frequency-interleaved cells of each T2 frame) against gr-dtv.
//
//   t2_tx_check DIR --mod 0..3 --rate 0..5 --blocks N --symbols N [--frames 2] [--gi 0..3]
//               [--pp 1..7] [--ti N] [--rot] [--l1mod 0..3] [--bench N]
//
// DIR holds the dumps of grdtv_t2_tx.py --dump: 00_ts.u8 goes in, the result must equal
// 09_freqint.cf32 (gr-dtv's cells after its frequency interleaver) to 1e-5; data cells are
// table values on both sides. --bench N then times N more frames on this computer. With "-"
// as DIR nothing is compared: only the timing runs (for the board, where there are no dumps).
// Exit code 0 when the check passes.
//
// Build: g++ -std=c++20 -O3 -I app/dvbt/src -I app/zynqrx/include -I app/zynqrx/src
//            t2_tx_check.cpp app/dvbt/src/dvbt2_tx.cpp app/zynqrx/src/t2fec.cpp
//            app/zynqrx/src/t2fec_tables.cpp app/zynqrx/src/ldpc.cpp -lpthread
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "dvbt2_tx.h"

template <class T>
static std::vector<T> load(const std::string& path, size_t want) {
    std::vector<T> v;
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) { fprintf(stderr, "cannot open %s\n", path.c_str()); exit(2); }
    fseek(fp, 0, SEEK_END);
    size_t n = (size_t)ftell(fp) / sizeof(T);
    fseek(fp, 0, SEEK_SET);
    if (n < want) { fprintf(stderr, "%s: %zu items, expected %zu (wrong mode?)\n", path.c_str(), n, want); exit(2); }
    v.resize(want);
    if (fread(v.data(), sizeof(T), want, fp) != want) { fprintf(stderr, "%s: read error\n", path.c_str()); exit(2); }
    fclose(fp);
    return v;
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: t2_tx_check DIR --mod M --rate R --blocks N --symbols N [...]\n"); return 2; }
    std::string dir = argv[1];
    dvbt2_cfg_t c;
    memset(&c, 0, sizeof c);
    int frames = 2, bench = 0, slow = 0;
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
        else if (a == "--bench") bench = val();
        else if (a == "--slow") slow = 1; // the library's bit-wise encoders, for comparison
        else if (a == "--rot") c.plp_rotation = 1;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    if (c.plp_cod > 5) { c.lite = 1; c.t2_version = 2; } // 1/3 and 2/5: T2-Lite
    int err = 0;
    dvbt2_tx_t* tx = dvbt2_tx_open(&c, &err);
    if (!tx) { printf("FAIL  dvbt2_tx_open returned error %d\n", err); return 1; }
    int notfast = !dvbt2_tx_fast(tx);
    if (notfast) printf("FAIL  the fast encoders did not pass their check against the library; the slow ones are in use\n");
    if (slow) dvbt2_tx_set_fast(tx, 0);
    const dvbt2_frame_t* f = dvbt2_tx_layout(tx);
    const size_t fb = (size_t)dvbt2_tx_frame_bytes(tx), fc = (size_t)f->frame_cells;
    int fail = notfast;
    if (dvbt2_tx_max_fec_blocks(&c) < c.fec_blocks) { printf("FAIL  dvbt2_tx_max_fec_blocks is below the %d blocks in use\n", c.fec_blocks); fail++; }

    std::vector<dvbt2_cf> out(fc);
    if (dir == "-") frames = 0;
    std::vector<uint8_t> ts;
    std::vector<dvbt2_cf> ref;
    if (frames) {
        ts = load<uint8_t>(dir + "/00_ts.u8", (size_t)frames * fb);
        ref = load<dvbt2_cf>(dir + "/09_freqint.cf32", (size_t)frames * fc);
    }
    size_t bad = 0, first = 0;
    double worst = 0;
    for (int fr = 0; fr < frames; fr++) {
        dvbt2_tx_frame(tx, &ts[(size_t)fr * fb], out.data());
        const dvbt2_cf* r = &ref[(size_t)fr * fc];
        for (size_t i = 0; i < fc; i++) {
            double e = std::max(std::fabs((double)out[i].re - r[i].re), std::fabs((double)out[i].im - r[i].im));
            if (e > worst) worst = e;
            if (e > 1e-5) { if (!bad) first = (size_t)fr * fc + i; bad++; }
        }
    }
    if (bad) { printf("FAIL  TS to interleaved cells: %zu of %zu differ (first at %zu, largest difference %.3g)\n", bad, (size_t)frames * fc, first, worst); fail++; }
    else if (frames) printf("ok    TS to interleaved cells: %zu cells in %d frames (%zu TS bytes each), largest difference %.3g\n", (size_t)frames * fc, frames, fb, worst);

    if (bench > 0) {
        std::vector<uint8_t> in(fb, 0);
        for (size_t i = 0; i < fb; i++) in[i] = (uint8_t)(i * 2654435761u >> 13);
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < bench; i++) dvbt2_tx_frame(tx, in.data(), out.data());
        double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        printf("bench this computer, one thread: %.2f ms per T2 frame of %d+%d symbols, %.2f million cells/s, %.1f Mbit/s of TS\n",
               1e3 * s / bench, DVBT2_N_P2, c.data_symbols, bench * (double)fc / s / 1e6, bench * (double)fb * 8 / s / 1e6);
    }
    dvbt2_tx_close(tx);
    printf("%s\n", fail ? "t2_tx_check: FAILED" : "t2_tx_check: passed");
    return fail ? 1 : 0;
}
