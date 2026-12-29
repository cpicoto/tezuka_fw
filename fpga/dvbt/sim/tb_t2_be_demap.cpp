// Bench of rtl/dvbt2_be_demap.v, the soft demapper and bit de-interleaver of the DVB-T2 hardware
// back end.
//
// Cells of FEC blocks (constellation points plus noise, 9 + 9 bits, in de-interleaved order) go in
// with pauses; the LLRs the block writes to the LDPC decoder's input buffer (word, lane) are collected.
//   1. RTL against the model t2_be_model.h (t2be::demapCells), bit for bit: every one of the 16200
//      places written exactly once with the model's value, the gain of every block.
//   2. Model against the software (qamDemapBlock, then bitInterleaverMap, app/zynqrx t2fec): the
//      software's LLR times the block's gain, rounded and clipped as the hardware does, differs by at
//      most 1 (of +-31) for every cell inside the software's demapper table; cells outside it (beyond
//      the outermost point by more than one level step, where the software stops) are counted.
//
//   tb [blocks per case]       4 constellations x 6 rates, three noise levels each
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "Vdvbt2_be_demap.h"
#include "verilated.h"

#include "dect2/t2fec.h"
#include "t2_be_model.h"

using namespace t2be;

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    const int nblk = argc > 1 ? atoi(argv[1]) : 3;
    static const int lev[4][16] = {{1, -1}, {3, 1, -3, -1}, {7, 5, 1, 3, -7, -5, -1, -3}, {15, 13, 9, 11, 1, 3, 7, 5, -15, -13, -9, -11, -1, -3, -7, -5}};
    static const double norm[4] = {2.0, 10.0, 42.0, 170.0}, top_[4] = {1.0, 3.0, 7.0, 15.0};
    static const double snr[4][3] = {{1.0, 6.0, 40.0}, {6.0, 12.0, 40.0}, {11.0, 17.0, 40.0}, {16.0, 22.0, 40.0}};
    std::mt19937 rng(5252);
    std::normal_distribution<double> gauss(0.0, 1.0);
    long errs = 0, blocks = 0, llrs = 0, clocks = 0, outside = 0, cmp = 0, off1 = 0, worse = 0;
    for (int mod = 0; mod < 4; mod++)
        for (int cod = 0; cod < 6; cod++) {
            Vdvbt2_be_demap* top = new Vdvbt2_be_demap;
            const int bits = 2 * (mod + 1), cpb = kCpb[mod], kg = kKldpc[cod] / 360, q = 45 - kg, nb = mod + 1;
            dect2::PlpFec pf;
            pf.shortFrame = true; pf.mod = mod; pf.rate = cod;
            const std::vector<int>& bmap = dect2::bitInterleaverMap(pf);
            auto tick = [&]() { top->clk = 0; top->eval(); top->clk = 1; top->eval(); clocks++; };
            top->rst_n = 0; top->cfg_mod = mod; top->cfg_cod = cod; top->i_valid = 0; top->dec_in_ready = 0;
            for (int i = 0; i < 4; i++) tick();
            top->rst_n = 1;
            uint32_t g = llrGain0(mod);
            for (int k = 0; k < nblk * 3; k++) {
                const double sigma = std::sqrt(0.5 / std::pow(10.0, snr[mod][k % 3] / 10.0));
                std::vector<int16_t> re((size_t)cpb), im((size_t)cpb);
                std::vector<dect2::cf32> cf((size_t)cpb);
                for (int i = 0; i < cpb; i++) {
                    const double a = lev[mod][rng() % (1u << nb)] / std::sqrt(norm[mod]) + sigma * gauss(rng);
                    const double c = lev[mod][rng() % (1u << nb)] / std::sqrt(norm[mod]) + sigma * gauss(rng);
                    re[(size_t)i] = (int16_t)sat(std::lround(a * 128.0), 255); im[(size_t)i] = (int16_t)sat(std::lround(c * 128.0), 255);
                    cf[(size_t)i] = dect2::cf32((float)(re[(size_t)i] / 128.0), (float)(im[(size_t)i] / 128.0));
                }
                std::vector<int8_t> want(kNLdpc, 0);
                const int64_t sum = demapCells(mod, cod, re.data(), im.data(), g, want.data());
                // software
                std::vector<float> n0((size_t)cpb, 0.5f), sw((size_t)(cpb * bits));
                dect2::qamDemapBlock(pf, cf.data(), n0.data(), cpb, sw.data());
                const double scale = (double)g / 65536.0 * 128.0 * std::sqrt(norm[mod]) / 2.0, lim = (top_[mod] + 1.0) / std::sqrt(norm[mod]);
                for (int p = 0; p < cpb * bits; p++) {
                    const double y = (p % bits) & 1 ? cf[(size_t)(p / bits)].imag() : cf[(size_t)(p / bits)].real();
                    if (std::fabs(y) > lim) { outside++; continue; }
                    const int s = sat(std::lround(sw[(size_t)p] * scale), kLlrMax), d = std::abs(s - want[(size_t)bmap[(size_t)p]]);
                    cmp++;
                    if (d == 1) off1++;
                    if (d > 1) worse++;
                }
                // RTL
                std::vector<int> got(kNLdpc, 99);
                int i = 0, wait = 3 + (int)(rng() % 40), guard = 0;
                bool done = false;
                while (!done && guard++ < 200000) {
                    top->dec_in_ready = wait <= 0;
                    if (wait > 0) wait--;
                    top->i_valid = i < cpb && (rng() % 5) != 0;
                    if (i < cpb) { top->i_re = re[(size_t)i] & 0x1ff; top->i_im = im[(size_t)i] & 0x1ff; top->i_last = i == cpb - 1; }
                    top->clk = 0; top->eval();
                    const bool take = top->i_valid && top->i_ready;
                    if (top->ra_valid) {
                        const int word = top->ra_word, lane = top->ra_lane, grp = word / 9, m = word % 9 + 9 * lane;
                        const int bit = grp < kg ? grp * 360 + m : kKldpc[cod] + (grp - kg) + q * m;
                        int v = top->ra_llr;
                        if (v & 0x20) v -= 0x40;
                        if (word >= 405 || lane >= 40 || bit >= kNLdpc || got[(size_t)bit] != 99) errs++;
                        else got[(size_t)bit] = v;
                        llrs++;
                    }
                    if (top->ra_last) done = true;
                    if (i < cpb && top->gain != g && take) errs++;
                    top->clk = 1; top->eval(); clocks++;
                    if (take) i++;
                }
                if (!done) errs++;
                for (int b = 0; b < kNLdpc; b++) if (got[(size_t)b] != want[(size_t)b]) { if (errs < 8) printf("  mod %d rate %d block %d bit %d: %d, model %d\n", mod, cod, k, b, got[(size_t)b], want[(size_t)b]); errs++; }
                g = llrGain(sum);
                blocks++;
            }
            top->final();
            delete top;
        }
    const bool ok = errs == 0 && worse == 0;
    printf("RTL against the model: %ld blocks, %ld LLRs, %ld clocks, %ld mismatches\n", blocks, llrs, clocks, errs);
    printf("model against software: %ld LLRs compared, %ld differ by 1, %ld by more; %ld outside the software's table\n", cmp, off1, worse, outside);
    printf("VERDICT %s  RTL = model on %ld blocks (%ld LLRs, each place once); model against qamDemapBlock + bitInterleaverMap: %.2f %% of %ld LLRs differ by 1 of +-31, none by more (%.2f %% of the cells outside the software's table left out)\n",
           ok ? "PASS" : "FAIL", blocks, llrs, cmp ? 100.0 * (double)off1 / (double)cmp : 0.0, cmp, 100.0 * (double)outside / (double)(cmp + outside));
    return ok ? 0 : 1;
}
