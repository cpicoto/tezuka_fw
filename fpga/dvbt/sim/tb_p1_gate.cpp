// dvbt2_p1_gate.v: which P1 detections reach the receiver (docs/t2_rx_front_end.md)
#include <cstdint>
#include <cstdio>
#include <vector>
#include <algorithm>
#include "Vdvbt2_p1_gate.h"
#include "verilated.h"

struct Ev { long at; bool want; };
static int fails = 0;

// ev: detections at a sample number, want = passed on. off, on: enable goes to 0 or 1 at this sample
static void run(const char* name, std::vector<Ev> ev, bool enable = true, long off = -1, long on = -1) {
    std::sort(ev.begin(), ev.end(), [](const Ev& a, const Ev& b) { return a.at < b.at; });
    Vdvbt2_p1_gate d;
    auto clk = [&]() { d.clk = 0; d.eval(); d.clk = 1; d.eval(); };
    d.rst_n = 0; d.enable = enable; d.in_valid = 0; d.hold_in = 0; d.strobe_in = 0; clk(); clk(); d.rst_n = 1;
    size_t k = 0; int bad = 0; unsigned refused = 0;
    const long end = ev.back().at + 10;
    for (long n = 0; n < end; n++) {
        if (n == off) d.enable = 0;
        if (n == on) d.enable = 1;
        d.in_valid = 1; d.strobe_in = 0;
        d.hold_in = k < ev.size() && ev[k].at - n <= 40;   // the correlation peak before the strobe
        clk();
        if (k < ev.size() && ev[k].at == n) {
            d.in_valid = 0; d.strobe_in = 1; d.eval();
            if ((bool)d.strobe_out != ev[k].want || (ev[k].want && !d.hold_out)) { printf("  detection %zu at %ld: strobe %d hold %d, wanted %d\n", k, n, d.strobe_out, d.hold_out, ev[k].want); bad++; }
            refused += !ev[k].want;
            clk(); k++;
        }
    }
    if (d.refused != refused) { printf("  refused %u, wanted %u\n", d.refused, refused); bad++; }
    printf("%s  %s\n", bad ? "FAIL" : "PASS", name);
    fails += bad != 0;
}

int main() {
    const long F = 130000;
    auto frames = [&](int a, int b, long start = 1000, long len = 0) { std::vector<Ev> v; for (int i = a; i < b; i++) v.push_back({start + i * (len ? len : F), true}); return v; };
    auto add = [](std::vector<Ev> v, std::vector<Ev> w) { v.insert(v.end(), w.begin(), w.end()); return v; };
    run("every frame passes", frames(0, 12));
    run("false ones between the frames are refused", add(frames(0, 8), {{1000 + 3 * F + 500, false}, {1000 + 4 * F + 60000, false}, {1000 + 5 * F - 3000, false}, {1000 + 6 * F - 70, false}}));
    { auto v = frames(0, 8); for (size_t i = 0; i < v.size(); i++) v[i].at += (i * 37) % 41 - 20; run("detections up to 20 samples early or late pass", v); }
    { auto v = frames(0, 9); v.erase(v.begin() + 5, v.begin() + 7); v.push_back({1000 + 5 * F + 40000, false}); run("two frames missing: the next one passes, false ones do not", v); }
    run("a false one before the length is known passes and delays it", add(frames(0, 7), {{1000 + F + 50000, true}, {1000 + 4 * F + 50000, false}}));
    run("the grid moves: refused until three are missing, then everything passes", add(frames(0, 5), {{1000 + 4 * F + 60000, false}, {1000 + 5 * F + 60000, false}, {1000 + 6 * F + 60000, false}, {1000 + 7 * F + 60000, true}, {1000 + 8 * F + 60000, true}, {1000 + 9 * F + 60000, true}, {1000 + 9 * F + 90000, false}, {1000 + 10 * F + 60000, true}}));
    { std::vector<Ev> v; for (int i = 0; i < 9; i++) v.push_back({1000 + i * F + (i & 1) * 30000, true}); run("frames alternating with FEF parts: everything passes", v); }
    { std::vector<Ev> v; for (int i = 0; i < 9; i++) v.push_back({1000 + i * 5000L, true}); run("a run of pulses is not taken for frames", v); }
    run("the longest frame, 250 ms", add(frames(0, 5, 1000, 2285714), {{1000 + 4 * 2285714L - 900000, false}}));
    run("the time since the reset is not a frame length", {{50000, true}, {100000, true}, {130000, true}, {150000, true}});
    run("nor is the time since enable = 1", {{150000, true}, {300000, true}, {330000, true}, {400000, true}}, false, -1, 100000);
    run("enable = 0: everything passes", add(frames(0, 6), {{1000 + 4 * F + 60000, true}}), false);
    run("enable goes to 0: everything passes from there", add(frames(0, 6), {{1000 + 3 * F + 60000, false}, {1000 + 4 * F + 60000, true}}), true, 1000 + 4 * F + 10);
    printf(fails ? "%d FAILED\n" : "ALL P1 GATE CHECKS PASSED\n", fails);
    return fails != 0;
}
