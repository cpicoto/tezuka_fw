// The amplifier keying output of dvbt_tx_axi.v (register 0x28) and its watchdog, docs/amp_ptt.md. PTT_TIMEOUT = 1000.
#include <cstdint>
#include <cstdio>
#include "Vdvbt_tx_axi.h"
#include "verilated.h"

static Vdvbt_tx_axi* d;
static int fail = 0;
static void tick() { d->s_axi_aclk = 1; d->eval(); d->s_axi_aclk = 0; d->eval(); }
static void run(int n) { while (n--) tick(); }
static void wr(uint32_t a, uint32_t v, int strb = 15) {
    d->s_axi_awaddr = a; d->s_axi_wdata = v; d->s_axi_wstrb = strb; d->s_axi_awvalid = d->s_axi_wvalid = 1; d->s_axi_bready = 1;
    tick(); d->s_axi_awvalid = d->s_axi_wvalid = 0; run(4);
}
static uint32_t rd(uint32_t a) {
    d->s_axi_araddr = a; d->s_axi_arvalid = 1; d->s_axi_rready = 0; tick(); d->s_axi_arvalid = 0;
    uint32_t v = d->s_axi_rdata; d->s_axi_rready = 1; run(2); return v;
}
static void ok(bool c, const char* t) { printf("%s %s\n", c ? "PASS" : "FAIL", t); if (!c) fail = 1; }

int main() {
    d = new Vdvbt_tx_axi;
    d->eval(); ok(!d->amp_ptt, "low before reset");
    d->s_axi_aresetn = 0; run(5); d->s_axi_aresetn = 1; run(5);
    ok(!d->amp_ptt, "low after reset");
    if (!HAS) {
        wr(0x28, 3); ok(!d->amp_ptt && !rd(0x28) && !(rd(0x24) & 0x400), "a core without the pin: never on, no CAP_VER bit 10");
        return fail;
    }
    ok((rd(0x24) & 0x400) != 0, "CAP_VER bit 10");
    wr(0x28, 1); ok(!d->amp_ptt && !rd(0x28), "1 alone does not switch it on");
    wr(0x28, 3); ok(d->amp_ptt && rd(0x28) == 1, "3 switches it on");
    run(900); ok(d->amp_ptt, "on before the time is over");
    run(200); ok(!d->amp_ptt && !rd(0x28), "off by itself after it");
    wr(0x28, 1); run(5); ok(!d->amp_ptt, "1 does not bring it back");
    wr(0x28, 3); bool all = true;
    for (int i = 0; i < 20; ++i) { run(800); all &= d->amp_ptt; wr(0x28, 1); }
    ok(all && d->amp_ptt, "1 in time keeps it on, without a gap");
    wr(0x28, 0); ok(!d->amp_ptt, "0 switches it off at once");
    wr(0x28, 3); wr(0x00, 0); wr(0x14, 4096); run(1100); ok(!d->amp_ptt, "writes to other registers do not keep it on");
    wr(0x28, 3, 2); ok(!d->amp_ptt, "a write without its byte does nothing");
    wr(0x28, 3); d->s_axi_aresetn = 0; run(3); ok(!d->amp_ptt, "reset switches it off");
    return fail;
}
