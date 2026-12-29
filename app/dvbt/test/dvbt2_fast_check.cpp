// The one-pass DVB-T2 paths against the step-by-step ones they replace:
//   transmit  dvbt2_tx_frame_words() must give the very words that dvbt2_tx_frame(),
//             dvbt2_symbol_carriers() and dvbt2_symword_pack_symbol() give, in every mode
//   receive   dvbt2_rx_frame() must decode what the chain of library functions decodes
//             (de-interleavers, qamDemapBlock, decodeFast8, BchCode): the same transport stream
//             and no more bad blocks, with noise down to where blocks start to fail
//
//   dvbt2_fast_check [--quick]
//
// Exit code 0 and "dvbt2_fast_check: passed" when all hold.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "dvbt2_mod.h"
#include "dvbt2_rx.h"
#include "dect2/t2fec.h"

using namespace dect2;

static int g_fail = 0;

static bool sameWords(const dvbt2_cfg_t& c, int frames, int threads) {
    static Dvbt2Mod a, b;
    if (dvbt2_mod_open_as(&a, &c, 1) || dvbt2_mod_open_as(&b, &c, 0)) { printf("FAIL  a modulator did not open\n"); g_fail = 1; return false; }
    if (!a.direct) { printf("FAIL  mod %d rate %d gi %d pp %d ti %d: the one-pass path is not used\n", c.plp_mod, c.plp_cod, c.gi, c.pp, c.ti_blocks); g_fail = 1; }
    dvbt2_tx_set_threads(a.tx, threads);
    std::mt19937 rng(5);
    std::vector<uint32_t> x(a.frame_words), y(a.frame_words);
    bool ok = a.frame_words == b.frame_words;
    for (int n = 0; n < frames && ok;) {
        uint8_t pkt[188];
        for (int i = 0; i < 188; i++) pkt[i] = i ? (uint8_t)rng() : 0x47;
        int ra = dvbt2_mod_feed_ts(&a, pkt), rb = dvbt2_mod_feed_ts(&b, pkt);
        if (ra != rb) ok = false;
        if (!ra) continue;
        dvbt2_mod_read(&a, x.data(), a.frame_words);
        dvbt2_mod_read(&b, y.data(), b.frame_words);
        if (x != y) ok = false;
        n++;
    }
    if (a.clipped || b.clipped) ok = false;
    dvbt2_mod_close(&a);
    dvbt2_mod_close(&b);
    return ok;
}

// The FEC blocks of a frame by the library alone: information bits per block, and whether BCH was content
static int libraryBlocks(const dvbt2_frame_t& f, const dvbt2_cf* cells, float n0, std::vector<std::vector<uint8_t>>& out, long& iter) {
    PlpFec fec;
    fec.shortFrame = true; fec.rate = f.cfg.plp_cod; fec.mod = f.cfg.plp_mod; fec.rotation = f.cfg.plp_rotation != 0;
    const FecDims d = fecDims(fec);
    const std::vector<int>& map = bitInterleaverMap(fec);
    std::vector<dvbt2_cf> de((size_t)f.frame_cells);
    std::vector<cf32> plp((size_t)f.plp_cells), by((size_t)f.plp_cells);
    std::vector<float> nv((size_t)d.cellsPerBlock, n0), lab((size_t)d.nLdpc), llr((size_t)d.nLdpc);
    dvbt2_freq_deinterleave(&f, cells, de.data());
    dvbt2_frame_demap(&f, de.data(), reinterpret_cast<dvbt2_cf*>(plp.data()));
    cellDeinterleave(fec, f.cfg.fec_blocks, f.cfg.ti_blocks, plp.data(), by.data());
    int bad = 0;
    out.clear();
    for (int b = 0; b < f.cfg.fec_blocks; b++) {
        std::vector<uint8_t> hard;
        int it = 0;
        qamDemapBlock(fec, &by[(size_t)b * (size_t)d.cellsPerBlock], nv.data(), d.cellsPerBlock, lab.data());
        for (int p = 0; p < d.nLdpc; p++) llr[(size_t)map[(size_t)p]] = lab[(size_t)p];
        if (!ldpcFor(fec).decodeFast8(llr, 30, hard, &it)) ldpcFor(fec).decodeFast(llr, 30, hard, &it);
        iter += it;
        hard.resize((size_t)d.kLdpc);
        if (bchFor(fec).decode(hard) < 0) bad++;
        out.push_back(hard);
    }
    return bad;
}

struct Tally { long blocks = 0, badOld = 0, badNew = 0, itOld = 0, itNew = 0, wrong = 0; };

static void receive(const dvbt2_cfg_t& c, double snr, int frames, int threads, Tally& t) {
    int err = 0;
    dvbt2_tx_t* tx = dvbt2_tx_open(&c, &err);
    dvbt2_rx_t* rx = dvbt2_rx_open(&c, &err);
    if (!tx || !rx) { printf("FAIL  the chain did not open\n"); g_fail = 1; return; }
    dvbt2_rx_set_threads(rx, threads);
    const dvbt2_frame_t* f = dvbt2_rx_layout(rx);
    const size_t fb = (size_t)dvbt2_tx_frame_bytes(tx);
    std::mt19937 rng(11);
    const float n0 = (float)(0.5 * std::pow(10.0, -snr / 10.0));
    std::normal_distribution<float> g(0.f, std::sqrt(n0));
    std::vector<uint8_t> in(fb * (size_t)frames + 188), out(fb * (size_t)frames);
    for (size_t i = 0; i < in.size(); i++) in[i] = i % 188 ? (uint8_t)rng() : 0x47;
    std::vector<dvbt2_cf> cells((size_t)f->frame_cells);
    bool lastBad = false;
    for (int n = 0; n < frames; n++) {
        dvbt2_rx_stats_t st;
        std::vector<std::vector<uint8_t>> lib;
        dvbt2_tx_frame(tx, &in[fb * (size_t)n], cells.data());
        for (auto& v : cells) { v.re += g(rng); v.im += g(rng); }
        const int bad = libraryBlocks(*f, cells.data(), n0, lib, t.itOld);
        dvbt2_rx_frame(rx, cells.data(), n0, &out[fb * (size_t)n], &st);
        t.blocks += st.blocks; t.badOld += bad; t.badNew += st.bad_blocks; t.itNew += st.ldpc_iterations;
        // a block that is not what was sent must have been reported as bad; a CRC error without a bad
        // block is right only for the packet that began in a bad last block of the frame before
        const size_t bb = (size_t)dvbt2_rx_block_bytes(rx), at = fb * (size_t)n;
        int differ = 0;
        bool last = false;
        for (int b = 0; b < st.blocks; b++) {
            last = memcmp(&out[at + bb * (size_t)b], &in[at + bb * (size_t)b], bb) != 0;
            differ += last;
        }
        if (differ > st.bad_blocks || (!st.bad_blocks && (st.bad_headers || st.crc_errors > (lastBad ? 1 : 0)))) t.wrong++;
        lastBad = last;
    }
    dvbt2_tx_close(tx);
    dvbt2_rx_close(rx);
}

int main(int argc, char** argv) {
    const bool quick = argc > 1 && !strcmp(argv[1], "--quick");
    static const char* mods[4] = {"QPSK", "16-QAM", "64-QAM", "256-QAM"};
    int configs = 0, good = 0;
    for (int mod = 0; mod < 4; mod++)
        for (int cod = 0; cod < 8; cod++)
            for (int gi = 0; gi < (quick ? 1 : 4); gi++)
                for (int ti = 0; ti < (quick ? 1 : 3); ti++) {
                    dvbt2_cfg_t c;
                    if (dvbt2_mod_default_cfg(&c, mod, cod, gi, 0, gi == 1 ? 2.0 : 1.7, 0)) continue;
                    c.ti_blocks = ti;
                    if (ti > c.fec_blocks) continue;
                    configs++;
                    if (sameWords(c, 3, 1 + (ti & 1))) good++;
                    else { printf("FAIL  transmit: mod %d rate %d gi %d ti %d differs\n", mod, cod, gi, ti); g_fail = 1; }
                }
    {   // a long frame with time interleaving: places that do not fit in 16 bits
        dvbt2_cfg_t c;
        if (dvbt2_mod_default_cfg(&c, 1, 2, 0, 0, 6.0, 0) == 0) {
            c.ti_blocks = 1;
            configs++;
            if (sameWords(c, 2, 2)) good++; else { printf("FAIL  transmit: 6 MHz with time interleaving differs\n"); g_fail = 1; }
        }
    }
    printf("transmit: %d of %d configurations give the same words\n", good, configs);
    {   // the time interleaver setting of the daemon: one block, and no more cells than a tuner stores
        int n = 0, bad = 0, most = 0;
        static const double bws[] = {1.0, 1.7, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0}, ms[] = {15, 64, 200, 250};
        for (double bw : bws) for (double m : ms) for (int mod = 0; mod < 4; mod++) for (int gi = 0; gi < 4; gi++) {
            dvbt2_cfg_t c;
            int err = 0;
            if (dvbt2_mod_default_cfg(&c, mod, 2, gi, 0, bw, m)) continue;
            dvbt2_mod_set_ti(&c, 1);
            const int cells = c.fec_blocks * (16200 / (2 * (mod + 1)));
            dvbt2_tx_t* t = dvbt2_tx_open(&c, &err);
            n++;
            if (!t || c.ti_blocks != 1 || c.fec_blocks < 1 || cells > (1 << 19) || c.fec_blocks > dvbt2_tx_max_fec_blocks(&c)) bad++;
            if (cells > most) most = cells;
            if (t) dvbt2_tx_close(t);
        }
        printf("%s  time interleaving in %d modes: one block of at most %d cells\n", bad ? "FAIL" : "PASS", n, most);
        if (bad) g_fail = 1;
    }

    // thresholds in dB (EN 302 755, 16200-bit frames, flat channel; 1/3 and 2/5, T2-Lite: approximate)
    static const double thr[4][8] = {{1.0, 2.2, 3.1, 4.1, 4.7, 5.2, -1.0, 0.1}, {6.0, 7.6, 8.9, 10.0, 10.8, 11.3, 3.6, 4.8},
                                     {9.9, 12.0, 13.5, 15.1, 16.1, 16.7, 7.0, 8.4}, {13.2, 16.1, 17.8, 20.0, 21.3, 22.0, 10.0, 11.7}};
    static const double off[5] = {-1.0, -0.5, 0.0, 2.0, 12.0};
    printf("receive, against the library     %26s | iterations per block\n", "bad blocks");
    for (int mod = 0; mod < 4; mod++)
        for (int o = 0; o < 5; o++) {
            Tally t;
            for (int cod = 0; cod < 8; cod += quick ? 2 : 1) {
                dvbt2_cfg_t c;
                if (dvbt2_mod_default_cfg(&c, mod, cod, 2, 0, 1.7, 0)) continue;
                c.ti_blocks = cod == 1 ? 1 : 0;
                receive(c, thr[mod][cod] + off[o], quick ? 1 : 6, 1 + (cod & 1), t);
            }
            printf("  %-8s %+5.1f dB  %5ld blocks:  library %4ld   new %4ld | library %5.2f   new %5.2f\n", mods[mod], off[o], t.blocks, t.badOld, t.badNew,
                   (double)t.itOld / t.blocks, (double)t.itNew / t.blocks);
            if (t.wrong) { printf("FAIL  %ld frames have wrong data that was not reported\n", t.wrong); g_fail = 1; }
            // near the threshold single blocks may go either way
            if (t.badNew > t.badOld + 2 + t.badOld / 20) { printf("FAIL  decodes less than the library\n"); g_fail = 1; }
        }
    {   // a rotated constellation goes through the library
        Tally t;
        dvbt2_cfg_t c;
        dvbt2_mod_default_cfg(&c, 2, 2, 2, 0, 1.7, 0);
        c.plp_rotation = 1;
        receive(c, 18, 2, 2, t);
        printf("  rotated 64-QAM: %ld blocks, %ld bad\n", t.blocks, t.badNew);
        if (t.badNew || t.wrong) { printf("FAIL  rotated constellation\n"); g_fail = 1; }
    }
    printf("dvbt2_fast_check: %s\n", g_fail ? "FAILED" : "passed");
    return g_fail;
}
