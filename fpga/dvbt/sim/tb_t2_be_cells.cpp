// Bench of rtl/dvbt2_be_map.v and rtl/dvbt2_be_cells.v (frequency de-interleaver, frame de-mapper,
// cell de-interleaver of the DVB-T2 hardware back end), on one clock (tb_t2_be_cells.v).
//
// Every data cell of a T2 frame carries its number in transmission order (18 bits in I and Q). The
// bench plays dvbt2_be_corr (header, pass 2 with the cells of the symbol, end of symbol) and the
// demapper (takes the cells of a FEC block with pauses, says when the block is done). What comes out
// must be, cell for cell, what the software makes of the same numbered frame:
// dvbt2_freq_deinterleave + dvbt2_frame_demap (dvbt2_frame.h) + cellDeinterleave (app/zynqrx t2fec).
//
//   tb all      every pilot pattern with every constellation, some guard intervals, time interleaving
//               off and one FEC block per TI block; a broken frame; a decoder that is too slow
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "Vtb_t2_be_cells.h"
#include "verilated.h"

#include "dect2/t2fec.h"
#include "t2_be_model.h"

using namespace t2be;

struct Run {
    int pp, gi, mod, nsym, ti, l1mod;
    int frames;
    int breakAt;    // frame 1 is broken after this many symbols (0 = no)
    int gap;        // idle clocks after a symbol
    int stall;      // the demapper takes nothing for this many clocks from symbol 12 of frame 0 on (0 = no)
};

static long gClocks = 0;

static bool runOne(const Run& r, std::mt19937& rng, std::string& txt) {
    static dvbt2_frame_t fr;
    dvbt2_cfg_t c;
    memset(&c, 0, sizeof c);
    c.pp = r.pp; c.gi = r.gi; c.plp_mod = r.mod; c.plp_cod = (r.pp + r.mod) % 6; c.num_t2_frames = 2; c.data_symbols = r.nsym; c.l1_mod = r.l1mod;
    c.fec_blocks = 1;
    if (dvbt2_frame_init(&fr, &c)) return false;
    c.fec_blocks = (fr.frame_cells - DVBT2_L1PRE_CELLS - fr.l1post_cells - (fr.n_fc - fr.c_fc)) / fr.cells_per_block;
    if (dvbt2_frame_init(&fr, &c)) return false;
    const int cpb = kCpb[r.mod], blocks = c.fec_blocks;
    Cfg b;
    b.pp = r.pp; b.data_symbols = r.nsym; b.fc = fr.n_fc != 0; b.l1post_cells = fr.l1post_cells; b.mod = r.mod; b.plp_cells = fr.plp_cells; b.ti = r.ti;

    // software: where the numbered cells of a frame end up
    std::vector<dvbt2_cf> tx((size_t)fr.frame_cells), de((size_t)fr.frame_cells), plp((size_t)fr.plp_cells);
    for (int i = 0; i < fr.frame_cells; i++) { tx[(size_t)i].re = (float)i; tx[(size_t)i].im = 0; }
    dvbt2_freq_deinterleave(&fr, tx.data(), de.data());
    dvbt2_frame_demap(&fr, de.data(), plp.data());
    dect2::PlpFec pf;
    pf.shortFrame = true; pf.mod = r.mod; pf.rate = c.plp_cod;
    std::vector<dect2::cf32> in((size_t)fr.plp_cells), out((size_t)fr.plp_cells);
    for (int i = 0; i < fr.plp_cells; i++) in[(size_t)i] = dect2::cf32(plp[(size_t)i].re, 0.f);
    dect2::cellDeinterleave(pf, blocks, r.ti ? blocks : 0, in.data(), out.data());
    // in which symbol the last cell of each block arrives
    std::vector<int> symOf((size_t)fr.frame_cells);
    {
        int pos = 0;
        for (int s = 0; s < fr.symbols; s++) { const int n = dvbt2_symbol_size(&fr, s); for (int i = 0; i < n; i++) symOf[(size_t)(pos + i)] = s; pos += n; }
    }
    std::vector<int> blkSym((size_t)blocks, 0);
    for (int k = 0; k < blocks; k++)
        for (int w = 0; w < cpb; w++) blkSym[(size_t)k] = std::max(blkSym[(size_t)k], symOf[(size_t)plp[(size_t)(k * cpb + w)].re]);

    Vtb_t2_be_cells* top = new Vtb_t2_be_cells;
    int errs = 0;
    long gotBlocks = 0, gotCells = 0, flagged = 0, gotEnds = 0;
    // expected stream of events at the output: (frame, block) in order, then the frame end
    struct Ev { int frame, blk; bool end, abort; long noise; int pilots; };
    std::vector<Ev> expect;
    size_t ev = 0;
    int w = 0, doneWait = -1;
    long stallFrom = 1L << 60;
    bool curBad = false;
    auto fail = [&](const char* what, long a, long x) { if (errs < 10) printf("  mismatch: %s (%ld, %ld)\n", what, a, x); errs++; };
    auto tick = [&]() {
        top->o_ready = (rng() & 3) != 0 && !(gClocks >= stallFrom && gClocks < stallFrom + r.stall);
        top->fe_ready = (rng() & 7) == 0;
        top->blk_done = 0;
        if (doneWait == 0) top->blk_done = 1;
        if (doneWait >= 0) doneWait--;
        top->clk = 0; top->eval();
        // sample what the registers show before the edge
        const bool ov = top->o_valid && top->o_ready, fe = top->fe_valid && top->fe_ready;
        if (ov) {
            if (ev >= expect.size() || expect[ev].end) fail("cell without a block", (long)ev, 0);
            else {
                const Ev& e = expect[ev];
                if (w == 0) {
                    if (top->b_frame != (e.frame & 0xff) || top->b_blk != e.blk) fail("block number", top->b_blk, e.blk);
                    curBad = false;
                }
                if (top->b_ovr) curBad = true;
                const int id = ((int)top->o_im << 9) | (int)top->o_re, want = (int)out[(size_t)(e.blk * cpb + w)].real();
                if (id != want && !curBad) fail(r.stall ? "cell of a block not flagged" : "cell", id, want);
                gotCells++;
                const bool last = w == cpb - 1;
                if ((top->o_last != 0) != last) fail("o_last", top->o_last, last);
                w++;
                if (last) { w = 0; doneWait = 3 + (int)(rng() % 20); }
            }
        }
        if (top->blk_done) { gotBlocks++; if (top->b_ovr || curBad) flagged++; ev++; }
        if (fe) {
            if (ev >= expect.size() || !expect[ev].end) fail("frame end out of turn", (long)ev, 0);
            else {
                const Ev& e = expect[ev];
                if ((top->fe_abort != 0) != e.abort || top->fe_frame != (e.frame & 0xff)) fail("frame end", top->fe_frame, e.frame);
                if (!e.abort && ((long)top->fe_noise != e.noise || (int)top->fe_pilots != e.pilots)) fail("noise of the frame", (long)top->fe_noise, e.noise);
                gotEnds++; ev++;
            }
        }
        top->clk = 1; top->eval();
        gClocks++;
    };
    auto idle = [&](int n) { for (int i = 0; i < n; i++) tick(); };
    top->rst_n = 0;
    top->cfg_ppi = ppIdx(r.pp); top->cfg_l1post_cells = fr.l1post_cells; top->cfg_mod = r.mod; top->cfg_plp_cells = fr.plp_cells; top->cfg_ti = r.ti;
    top->hdr_valid = top->p2_start = top->cell_valid = top->sym_done = top->frame_done = top->frame_abort = 0;
    idle(8);
    top->rst_n = 1;
    idle(8);
    for (int f = 0; f < r.frames; f++) {
        const bool brk = r.breakAt && f == 1;
        const long noise = 1000000L + 77777L * f;
        const int pilots = 5000 + f;
        const int nsyms = brk ? r.breakAt : fr.symbols;
        for (int k = 0; k < blocks; k++) if (blkSym[(size_t)k] < nsyms) expect.push_back({f, k, false, false, 0, 0});
        expect.push_back({f, 0, true, brk, noise, pilots});
        int pos = 0;
        for (int s = 0; s < nsyms; s++) {
            const int kind = symKind(b, s), n = dvbt2_symbol_size(&fr, s);
            if (r.stall && f == 0 && s == 12) stallFrom = gClocks;
            top->hdr_valid = 1; top->hdr_sym = s; top->hdr_kind = kind;
            tick();
            top->hdr_valid = 0;
            tick();
            int guard = 0;
            while (!top->tab_ready && guard++ < 5000) tick();
            if (!top->tab_ready) fail("table not ready", s, 0);
            top->p2_start = 1; top->p2_sym = s; top->p2_kind = kind;
            tick();
            top->p2_start = 0;
            idle(4);
            for (int i = 0; i < n; i++) {
                const int id = pos + i;
                top->cell_valid = 1; top->cell_re = id & 0x1ff; top->cell_im = (id >> 9) & 0x1ff;
                tick();
                // carriers that are not data: gaps in the stream
                if ((rng() & 7) == 0) { top->cell_valid = 0; tick(); }
            }
            top->cell_valid = 0;
            idle(3);
            top->sym_done = 1; top->frame_done = (s == fr.symbols - 1); top->noise_sum = (uint64_t)noise; top->noise_cnt = pilots;
            tick();
            top->sym_done = 0; top->frame_done = 0;
            idle(r.gap);
            pos += n;
        }
        if (brk) { top->frame_abort = 1; tick(); top->frame_abort = 0; idle(r.gap); }
    }
    idle(r.stall ? 600000 : 120000);
    top->final();
    bool ok = errs == 0 && ev == expect.size() && !top->overflow;
    if (!r.stall && (flagged != 0 || top->overrun)) ok = false;
    if (r.stall && (flagged == 0 || flagged >= gotBlocks || !top->overrun)) ok = false;
    char buf[300];
    snprintf(buf, sizeof buf, "PP%d GI %d mod %d, %d symbols%s%s%s: %ld blocks, %ld cells, %ld frame ends, %ld flagged, %d mismatches%s", r.pp, r.gi, r.mod, r.nsym,
             r.ti ? ", TI" : "", r.breakAt ? ", broken frame" : "", r.stall ? ", decoder held up" : "", gotBlocks, gotCells, gotEnds, flagged, errs,
             ev == expect.size() ? "" : ", events missing");
    txt = buf;
    delete top;
    return ok;
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    std::mt19937 rng(52);
    int fails = 0, runs = 0;
    long cells = 0;
    std::vector<Run> list;
    static const int pps[6] = {1, 2, 3, 4, 5, 7};
    for (int p = 0; p < 6; p++)
        for (int mod = 0; mod < 4; mod++)
            list.push_back({pps[p], (p + mod) % 4, mod, 12 + 3 * mod + p, (p + mod) & 1, (p + mod) % 4, 2, 0, 30000, 0});
    list.push_back({4, 0, 3, 24, 0, 0, 3, 13, 30000, 0});     // frame 1 broken after 13 symbols
    list.push_back({7, 0, 1, 24, 1, 1, 3, 9, 30000, 0});
    list.push_back({7, 0, 3, 24, 0, 0, 2, 0, 30000, 360000});  // nothing read for 12 symbols: blocks are overwritten
    for (const Run& r : list) {
        std::string txt;
        const bool ok = runOne(r, rng, txt);
        printf("%s  %s\n", ok ? "ok  " : "FAIL", txt.c_str());
        if (!ok) fails++;
        runs++;
        long n = 0;
        sscanf(strstr(txt.c_str(), "blocks, ") ? strstr(txt.c_str(), "blocks, ") + 8 : "0", "%ld", &n);
        cells += n;
    }
    printf("VERDICT %s  %d runs (6 pilot patterns x 4 constellations, TI off and on, 2 broken frames, 1 with the decoder held up), %ld cells in place, %ld clocks\n",
           fails ? "FAIL" : "PASS", runs, cells, gClocks);
    return fails ? 1 : 0;
}
