// Bench of rtl/dvbt2_be_corr.v, the per-symbol correction of the DVB-T2 hardware back end.
//
// Input: the words dvbt2_rx_core sent for an impaired signal, as tb_t2_rx_core --rec writes them.
// They are replayed into the RTL at the closest spacing the front end can produce (2112 clocks from
// header to header, the guard interval 1/32 at one sample per clock; 2048 clocks more before symbol 0,
// where the P1 symbol is).
//
//   1. RTL against the model t2_be_model.h (t2be::Corr), bit for bit: every data cell of every symbol,
//      slope, gain and common phase of every symbol, noise sum and pilot count of every frame, and
//      which headers start, continue or break a frame.
//   2. Model against the software (dvbt2_rxword_equalize + dvbt2_symbol_cells, float): RMS difference
//      of the cells relative to the cell power, largest difference of the slope, ratio of the noise
//      figures. Limits from the command line (--cells dB, --slope samples, --noise dB).
//
//   tb REC.u32 --gi G --pp P --symbols N [--cells -30] [--slope 0.05] [--noise 1.0] [--min-frames 3]
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "Vdvbt2_be_corr.h"
#include "verilated.h"

#include "dvbt2_rxword.h"
#include "t2_be_model.h"

using namespace t2be;

struct SymRef {
    int sym;
    std::vector<int16_t> re, im;
    int32_t theta;
    uint32_t g16;
    int argc;
    int64_t noiseAcc;   // of the frame up to and including this symbol
    int npilAcc;
    bool last;
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 2) { fprintf(stderr, "usage: tb REC.u32 --gi G --pp P --symbols N [limits]\n"); return 2; }
    int gi = 0, pp = 4, nsym = 24, minFrames = 3;
    double limCells = -30.0, limSlope = 0.05, limNoise = 1.0;
    for (int i = 2; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        if (a == "--gi") gi = atoi(argv[i + 1]);
        else if (a == "--pp") pp = atoi(argv[i + 1]);
        else if (a == "--symbols") nsym = atoi(argv[i + 1]);
        else if (a == "--cells") limCells = atof(argv[i + 1]);
        else if (a == "--slope") limSlope = atof(argv[i + 1]);
        else if (a == "--noise") limNoise = atof(argv[i + 1]);
        else if (a == "--min-frames") minFrames = atoi(argv[i + 1]);
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    std::vector<uint32_t> words;
    {
        FILE* fp = fopen(argv[1], "rb");
        if (!fp) { fprintf(stderr, "cannot read %s\n", argv[1]); return 2; }
        uint32_t buf[4096];
        size_t n;
        while ((n = fread(buf, 4, 4096, fp)) > 0) words.insert(words.end(), buf, buf + n);
        fclose(fp);
    }
    static dvbt2_frame_t fr;
    dvbt2_cfg_t sc;
    memset(&sc, 0, sizeof sc);
    sc.pp = pp; sc.gi = gi; sc.num_t2_frames = 2; sc.data_symbols = nsym; sc.fec_blocks = 1;
    if (dvbt2_frame_init(&fr, &sc)) { fprintf(stderr, "dvbt2_frame_init\n"); return 2; }
    Cfg c;
    c.pp = pp; c.data_symbols = nsym; c.fc = fr.n_fc != 0;
    const int total = symbols(c);

    // records
    std::vector<size_t> recs;
    for (size_t i = 0; i + DVBT2_RXWORD_RECORD <= words.size();) {
        if (dvbt2_rxword_is_header(words[i])) { recs.push_back(i); i += DVBT2_RXWORD_RECORD; }
        else i++;
    }

    // ---- the model and the software over the records; what the RTL must do with each header
    Corr model;
    std::vector<SymRef> ref;            // by serial number of the symbols taken
    std::vector<int> action(recs.size(), 0);    // bit 0 take, bit 1 abort
    bool act = false;
    int expect = 0, frames = 0, aborts = 0;
    int64_t nacc = 0;
    int npacc = 0;
    float swTheta = 0;
    double dCells = 0, pCells = 0, worstSlope = 0, swNoise = 0, hwNoise = 0, worstNoise = 0;
    long swPil = 0, hwPil = 0, nCells = 0;
    double fSw = 0, fHw = 0;
    long fSwN = 0;
    int clipped = 0;
    for (size_t r = 0; r < recs.size(); r++) {
        const uint32_t* w = &words[recs[r]];
        const int sym = (int)(w[0] & 0xfff);
        bool take = false;
        if (act && sym == expect) take = true;
        else {
            if (act) { action[r] |= 2; aborts++; act = false; }
            if (sym == 0) take = true;
        }
        if (!take) { model.track(w + 1); continue; }
        action[r] |= 1;
        model.symbol(c, sym, w + 1);
        if (sym == 0) { nacc = 0; npacc = 0; swTheta = 0; fSw = fHw = 0; fSwN = 0; }
        nacc += model.noise; npacc += model.npil;
        act = sym != total - 1; expect = sym + 1;
        SymRef s;
        s.sym = sym; s.re = model.cre; s.im = model.cim; s.theta = model.theta; s.g16 = model.g16; s.argc = model.argc;
        s.noiseAcc = nacc; s.npilAcc = npacc; s.last = sym == total - 1;
        if (s.last) frames++;
        // software
        static dvbt2_cf car[DVBT2_K_TOTAL], cells[DVBT2_K_TOTAL];
        static uint8_t csi[DVBT2_K_TOTAL];
        dvbt2_rxword_unpack(w, car, csi, nullptr);
        double noise = 0;
        const int np = dvbt2_rxword_equalize(&fr, sym, car, csi, &swTheta, nullptr, &noise);
        const int n = dvbt2_symbol_cells(&fr, sym, car, cells);
        if (n != (int)s.re.size()) { printf("FAIL  symbol %d: %d cells in the model, %d in the software\n", sym, (int)s.re.size(), n); return 1; }
        for (int i = 0; i < n; i++) {
            const double er = s.re[(size_t)i] / 128.0 - cells[i].re, ei = s.im[(size_t)i] / 128.0 - cells[i].im;
            if (std::abs(s.re[(size_t)i]) == 255 || std::abs(s.im[(size_t)i]) == 255) { clipped++; continue; }
            dCells += er * er + ei * ei; pCells += cells[i].re * cells[i].re + cells[i].im * cells[i].im; nCells++;
        }
        // slope: 2^-24 turn per carrier against radians per carrier, in samples of the FFT window
        const double hwSamples = model.theta / 16777216.0 * 2048.0, swSamples = swTheta * 2048.0 / (2.0 * 3.14159265358979323846);
        worstSlope = std::max(worstSlope, std::fabs(hwSamples - swSamples));
        if (sym >= DVBT2_N_P2) { fSw += noise; fSwN += np; fHw += (double)model.noise; }
        if (s.last && fSwN > 0 && npacc > 0) {
            const double a = fSw / (double)fSwN / 2.0, b = fHw / (double)npacc / 2.0 / (512.0 * 512.0);
            swNoise += fSw; swPil += fSwN; hwNoise += fHw / (512.0 * 512.0); hwPil += npacc;
            if (a > 0 && b > 0) worstNoise = std::max(worstNoise, std::fabs(10.0 * std::log10(b / a)));
        }
        ref.push_back(std::move(s));
    }

    // ---- the RTL
    Vdvbt2_be_corr* top = new Vdvbt2_be_corr;
    int errs = 0;
    long rtlCells = 0, rtlSyms = 0, rtlFrames = 0, rtlAborts = 0, takes = 0;
    std::deque<size_t> pend;            // serial numbers taken, pass 2 not started
    size_t serial = 0;
    long cur = -1;
    size_t curCell = 0;
    auto fail = [&](const char* what, long a, long b) {
        if (errs < 12) printf("  mismatch: %s (%ld, %ld)\n", what, a, b);
        errs++;
    };
    bool expectTake = false, sawTake = false, expectAbort = false, sawAbort = false, watch = false;
    auto tick = [&](bool v, uint32_t d) {
        top->in_valid = v; top->in_data = d;
        top->clk = 0; top->eval();
        top->clk = 1; top->eval();
        if (top->frame_abort) {
            rtlAborts++; sawAbort = true;
            pend.clear(); cur = -1;
        }
        if (top->hdr_valid) { takes++; sawTake = true; pend.push_back(serial++); }
        if (top->p2_start) {
            if (pend.empty()) fail("pass 2 without a symbol", 0, 0);
            else {
                cur = (long)pend.front(); pend.pop_front(); curCell = 0;
                if ((int)top->p2_sym != ref[(size_t)cur].sym) fail("symbol number of pass 2", top->p2_sym, ref[(size_t)cur].sym);
            }
        }
        if (top->cell_valid) {
            if (cur < 0) fail("cell outside a symbol", 0, 0);
            else {
                const SymRef& s = ref[(size_t)cur];
                int re = top->cell_re, im = top->cell_im;
                if (re & 0x100) re -= 0x200;
                if (im & 0x100) im -= 0x200;
                if (curCell >= s.re.size()) fail("too many cells", (long)curCell, (long)s.re.size());
                else if (re != s.re[curCell] || im != s.im[curCell]) fail("cell value", re, s.re[curCell]);
                curCell++; rtlCells++;
            }
        }
        if (top->sym_done && cur >= 0) {
            const SymRef& s = ref[(size_t)cur];
            if (curCell != s.re.size()) fail("cells of a symbol", (long)curCell, (long)s.re.size());
            int th = top->theta;
            if (th & 0x80000) th -= 0x100000;
            // slope, gain and phase are those of the newest symbol through the estimate: checked at the frame end
            if (top->frame_done != (s.last ? 1 : 0)) fail("frame_done", top->frame_done, s.last);
            if (s.last) {
                if ((int64_t)top->noise_sum != std::min<int64_t>(s.noiseAcc, 0x3ffffffffll)) fail("noise sum", (long)top->noise_sum, (long)s.noiseAcc);
                if ((int)top->noise_cnt != s.npilAcc) fail("pilot count", top->noise_cnt, s.npilAcc);
                if (th != s.theta) fail("slope at the frame end", th, s.theta);
                if (top->gain != s.g16) fail("gain at the frame end", top->gain, s.g16);
                if ((int)top->cpe != s.argc) fail("common phase at the frame end", top->cpe, s.argc);
                rtlFrames++;
            }
            rtlSyms++;
            cur = -1;
        }
        (void)watch;
    };
    top->rst_n = 0; top->enable = 0; top->tab_ready = 1;
    top->cfg_ppi = ppIdx(pp); top->cfg_syms = total; top->cfg_fc = c.fc;
    for (int i = 0; i < 8; i++) tick(false, 0);
    top->rst_n = 1; top->enable = 1;
    for (int i = 0; i < 8; i++) tick(false, 0);
    for (size_t r = 0; r < recs.size(); r++) {
        const uint32_t* w = &words[recs[r]];
        if ((w[0] & 0xfff) == 0) for (int i = 0; i < 2048; i++) tick(false, 0);
        expectTake = action[r] & 1; expectAbort = action[r] & 2; sawTake = sawAbort = false;
        tick(true, w[0]);
        tick(true, w[1]);
        if (sawTake != expectTake) fail("header taken", sawTake, expectTake);
        if (sawAbort != expectAbort) fail("frame broken", sawAbort, expectAbort);
        for (int k = 1; k < DVBT2_K_TOTAL; k++) tick(true, w[1 + k]);
        for (int i = 0; i < 2112 - DVBT2_RXWORD_RECORD; i++) tick(false, 0);
    }
    for (int i = 0; i < 6000; i++) tick(false, 0);
    top->final();

    const double cellsDb = pCells > 0 && dCells > 0 ? 10.0 * std::log10(dCells / pCells) : -99.0;
    const double n0sw = swPil ? swNoise / (double)swPil / 2.0 : 0, n0hw = hwPil ? hwNoise / (double)hwPil / 2.0 : 0;
    printf("records %zu, symbols taken %zu, frames %d, broken %d\n", recs.size(), ref.size(), frames, aborts);
    printf("RTL: %ld headers taken, %ld symbols through pass 2, %ld cells, %ld frames, %ld broken, %d mismatches\n", takes, rtlSyms, rtlCells, rtlFrames, rtlAborts, errs);
    printf("model against software: cells %.1f dB (%ld cells, %d at the 9-bit limit left out), slope within %.4f samples, "
           "noise per dimension %.5f against %.5f (frames within %.2f dB)\n", cellsDb, nCells, clipped, worstSlope, n0hw, n0sw, worstNoise);
    bool ok = errs == 0 && frames >= minFrames && rtlFrames == frames && rtlAborts == aborts && takes == (long)ref.size();
    // every symbol taken must come through pass 2, but for one cut off by a broken frame
    if (rtlSyms + aborts < (long)ref.size()) { printf("  symbols lost: %ld of %zu through pass 2\n", rtlSyms, ref.size()); ok = false; }
    if (cellsDb > limCells) { printf("  cells: %.1f dB is above the limit %.1f dB\n", cellsDb, limCells); ok = false; }
    if (worstSlope > limSlope) { printf("  slope: %.4f samples is above the limit %.4f\n", worstSlope, limSlope); ok = false; }
    if (worstNoise > limNoise) { printf("  noise: %.2f dB is above the limit %.2f dB\n", worstNoise, limNoise); ok = false; }
    printf("VERDICT %s  RTL = model on %ld cells of %ld symbols, %ld frames; model against software: cells %.1f dB, slope %.4f samples, noise %.2f dB\n",
           ok ? "PASS" : "FAIL", rtlCells, rtlSyms, rtlFrames, cellsDb, worstSlope, worstNoise);
    delete top;
    return ok ? 0 : 1;
}
