// Verilator bench: rtl/fmatv_tx_axi.v against the C model app/dvbt/test/fmtx_model.h, bit for bit.
//   tb_fmatv_tx [-pal] [-emph] [-inv] [-tx2] [-am | -dsb] [-samples N] [-fault] [-start-iq]
// The DMA side gives records of colour bars (or random pictures: -noise) with gaps; the DAC side asks
// for a sample at every iq_clk. The clocks are 100 MHz and 30.72 MHz, not related.
// -fault: a stream with garbage between records and a missing record; checked for recovery, not bit for bit.
#include "Vfmatv_tx_axi.h"
#include "verilated.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <vector>
#define FMTX_NO_MAIN
extern "C" {
#include "test/fmtx_gen.c"
}
static Vfmatv_tx_axi *d;
static double t_axi = 0, t_iq = 3;
static std::deque<uint32_t> dma;
static Src sa, sb; static bool noise, fault; static long recs;
static std::vector<uint8_t> pic;
static int errors;
static bool tx2, checking, am, dsb; static FmtxModel *model; static long checked, bad, want_valid;
static uint32_t lfsr = 1;
static uint32_t rnd() { lfsr ^= lfsr << 13; lfsr ^= lfsr >> 17; lfsr ^= lfsr << 5; return lfsr; }

static void refill() {
    while (dma.size() < 800) {
        uint32_t r[FMTX_REC_WORDS]; src_next(&sa, r); ++recs;
        if (fault && recs == 300) continue;                                  // a record is missing
        if (fault && recs == 560) for (int i = 0; i < 37; i++) dma.push_back(rnd() & 0x7FFFFFFF);
        for (uint32_t w : r) dma.push_back(w);
    }
}
static bool dma_on = true;
static void iq_edge() {
    d->iq_clk = 0; d->eval();
    bool ren = d->up_rd_en, req = d->dn_rd_en;
    d->iq_clk = 1; d->eval();
    // DMA: data the clock after the request, sometimes nothing
    bool give = dma_on && ren && (rnd() % 16) != 0;
    if (give) { refill(); uint32_t w = dma.front(); dma.pop_front();
        if (tx2) { d->up_i2_in = w; d->up_q2_in = w >> 16; d->up_i_in = 0x1111; d->up_q_in = 0x2222; }
        else { d->up_i_in = w; d->up_q_in = w >> 16; d->up_i2_in = 0x3333; d->up_q2_in = 0x4444; } }
    d->up_rd_valid = give;
    d->eval();
    if (checking && req) {
        int16_t i = tx2 ? d->dn_i2_out : d->dn_i_out, q = tx2 ? d->dn_q2_out : d->dn_q_out;
        int16_t oi = tx2 ? d->dn_i_out : d->dn_i2_out, oq = tx2 ? d->dn_q_out : d->dn_q2_out;
        static bool started;
        if (!started && !i && !q) return;                                     // before the first sample
        started = true;
        if (!d->dn_rd_valid) want_valid++;
        int16_t mi, mq; fmtx_model_step(model, &mi, &mq, nullptr);
        if ((mi != i || mq != q || oi || oq) && !fault) { if (bad++ < 5) printf("sample %ld: model %d %d, rtl %d %d\n", checked, mi, mq, i, q); }
        if (fault && !am && (double)i * i + (double)q * q < 8e8) bad++;              // the carrier never stops
        checked++;
    }
}
static void step() {
    if (t_axi < t_iq) { d->s_axi_aclk = 0; d->eval(); d->s_axi_aclk = 1; d->eval(); t_axi += 10.0; }
    else { iq_edge(); t_iq += (am ? 2000.0 : 1000.0) / 30.72; }
}
static void axi_edge() { double t = t_axi; while (t_axi == t) step(); }
static void wr(uint32_t a, uint32_t v) {
    d->s_axi_awaddr = a; d->s_axi_wdata = v; d->s_axi_wstrb = 15; d->s_axi_awvalid = d->s_axi_wvalid = 1; d->s_axi_bready = 1;
    axi_edge(); d->s_axi_awvalid = d->s_axi_wvalid = 0;
    for (int i = 0; i < 20 && !d->s_axi_bvalid; i++) axi_edge();
    if (!d->s_axi_bvalid) { printf("FAIL no write response\n"); exit(1); }
    axi_edge(); d->s_axi_bready = 0; axi_edge();
}
static uint32_t rd(uint32_t a) {
    d->s_axi_araddr = a; d->s_axi_arvalid = 1; axi_edge(); d->s_axi_arvalid = 0;
    for (int i = 0; i < 20 && !d->s_axi_rvalid; i++) axi_edge();
    uint32_t v = d->s_axi_rdata; d->s_axi_rready = 1; axi_edge(); d->s_axi_rready = 0; axi_edge(); return v;
}
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); errors++; } } while (0)

int main(int argc, char **argv) {
    bool pal = 0, emph = 0, inv = 0; long samples = 1200000; double sound = 6.5e6, dev = 8e6;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-pal")) pal = 1; else if (!strcmp(argv[i], "-emph")) emph = 1; else if (!strcmp(argv[i], "-inv")) inv = 1;
        else if (!strcmp(argv[i], "-am")) am = 1; else if (!strcmp(argv[i], "-dsb")) am = dsb = 1;
        else if (!strcmp(argv[i], "-tx2")) tx2 = 1; else if (!strcmp(argv[i], "-noise")) noise = 1; else if (!strcmp(argv[i], "-fault")) fault = 1;
        else if (!strcmp(argv[i], "-samples")) samples = atol(argv[++i]); else if (!strcmp(argv[i], "-sound")) sound = atof(argv[++i]);
        else if (!strcmp(argv[i], "-dev")) dev = atof(argv[++i]);
    }
    auto ctx = std::make_unique<VerilatedContext>(); d = new Vfmatv_tx_axi(ctx.get());
    pic.resize(720 * 576 * 3 / 2); int h = pal ? 576 : 480;
    fmtx_bars(pic.data(), h); if (noise) for (auto &b : pic) b = rnd() >> 24;
    for (Src *s : {&sa, &sb}) { s->pal = pal; s->h = h; s->tone = 1000; s->yuv = pic.data(); }
    d->s_axi_aresetn = 0; d->iq_rst_n = 0; for (int i = 0; i < 50; i++) step();
    d->s_axi_aresetn = 1; d->iq_rst_n = 1; for (int i = 0; i < 50; i++) step();
    CHECK(rd(4) == FMTX_MAGIC, "magic");
    // off: a wire in both directions
    for (int i = 0; i < 2000; i++) {
        d->dn_rd_en = rnd() & 1; d->up_rd_valid = rnd() & 1; d->up_i_in = rnd(); d->up_q_in = rnd(); d->up_i2_in = rnd(); d->up_q2_in = rnd(); d->eval();
        CHECK(d->up_rd_en == d->dn_rd_en && d->dn_rd_valid == d->up_rd_valid && d->dn_i_out == d->up_i_in && d->dn_q_out == d->up_q_in
              && d->dn_i2_out == d->up_i2_in && d->dn_q2_out == d->up_q2_in, "bypass");
        if (errors) return 1;
    }
    FmtxParams p; fmtx_params(&p, pal, emph, inv, dev, sound, 50e3, 0.12);
    if (am) fmtx_params_am(&p, pal, dsb, pal ? 5.5e6 : 4.5e6, pal ? 50e3 : 25e3, 1250, 0.316);
    static FmtxModel m; fmtx_model_init(&m, &p, src_next, &sb); model = &m;
    wr(FMTX_REG_VGAIN, p.vgain); wr(FMTX_REG_CENTER, p.center); wr(FMTX_REG_SINC, p.sinc); wr(FMTX_REG_AGAIN, p.again); wr(FMTX_REG_SLEVEL, p.slevel);
    CHECK((int32_t)rd(FMTX_REG_VGAIN) == p.vgain && rd(FMTX_REG_SINC) == p.sinc, "register read back");
    uint32_t c = (pal ? 2 : 0) | (emph ? 4 : 0) | (tx2 ? 8 : 0) | (am ? FMTX_CTRL_AM : 0) | (dsb ? FMTX_CTRL_DSB : 0);
    d->dn_rd_en = 1;
    // a first start and stop, then the run that is compared
    wr(0, c | 1); for (int i = 0; i < 30000; i++) step();
    wr(0, c); for (int i = 0; i < 1000; i++) step();
    CHECK(!(rd(FMTX_REG_STATUS) & 1), "still running");
    dma.clear(); sa.i = 0; sa.frame = 0; sa.asent = 0; recs = 0; d->up_rd_valid = 0;
    // from the write of the enable bit on nothing but zeros comes out until the first sample of the core
    dma_on = false; d->up_rd_valid = 0; d->up_i_in = d->up_q_in = d->up_i2_in = d->up_q2_in = 0; checking = true;
    wr(0, c | 1); while (!(rd(FMTX_REG_STATUS) & 1)) {}
    for (int i = 0; i < 100; i++) step();                                     // the radio's clock has seen it
    dma_on = true;
    double t_limit = t_axi + 1e6;                                             // 1 ms for the first sample
    while (checked < samples) { step(); if (!checked && t_axi > t_limit) { printf("FAIL no output\n"); return 1; } }
    uint32_t lines = rd(FMTX_REG_LINES), missed = rd(FMTX_REG_MISSED), err = rd(FMTX_REG_ERRORS), st = rd(FMTX_REG_STATUS);
    printf("%s%s%s%s%s%s%s: %ld samples, %ld wrong, lines %u, missed %u, skipped words %u, status %08x\n", pal ? "PAL" : "NTSC", dsb ? " AM DSB" : am ? " AM" : "", emph ? " emphasis" : "",
           inv ? " inverted" : "", tx2 ? " TX2" : "", noise ? " noise" : "", fault ? " fault" : "", checked, bad, lines, missed, err, st);
    CHECK(!bad, "samples differ"); CHECK(!want_valid, "no valid with a request"); CHECK(st == 1, "status");
    if (fault) CHECK(missed > 0 && missed < 5 && err >= 37 && lines > (am ? 400 : 600), "recovery"); else CHECK(!missed && !err, "lines");
    printf(errors ? "FAIL\n" : "PASS\n"); return errors != 0;
}
