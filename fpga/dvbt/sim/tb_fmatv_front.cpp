// Verilator testbench: rtl/fmatv_rx_axi.v + rtl/fmatv_rx_front.v against the bit-exact C model
// app/fmatv/fmfront.h. Every packed output word is compared bit for bit.
//
//   tb_fmatv_front [options] RUN...
//   RUN:  --iq FILE          cs16 IQ (I, Q int16 little endian), e.g. a Pluto+ capture or fmatv tx --iq
//         --synth NAME:N     built-in signal of N samples: fm (video-like FM + 6.5 MHz FM sound + noise,
//                            with overload bursts), loud (CIC saturation), flip (half-turn steps),
//                            noise (uniform 16-bit IQ), dc, zero
//   per-run options (set before the run they apply to; they stay set):
//         --shift S          arithmetic shift the file samples right by S (fmatv tx writes 16-bit IQ)
//         --pol 1|-1         discriminator polarity
//         --sound HZ         sound subcarrier (NCO), --rate HZ interface rate (default 6.5e6, 30.72e6)
//         --gaps P           probability (0..1) of an idle iq_clk cycle between strobes (default 0)
//         --rx2 0|1          feed the front end from RX2 (the bypass stays RX1)
//         --max N            samples per run at most (default all)
//   Each run also checks the raw IQ bypass first (CTRL = 0: output == RX1 input, combinational).
#include "Vfmatv_rx_axi.h"
#include "verilated.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

extern "C" {
#include "fmfront.h"
}

static std::unique_ptr<VerilatedContext> ctx;
static Vfmatv_rx_axi *dut;

static void iq_tick() {
    dut->iq_clk = 0; dut->eval();
    dut->iq_clk = 1; dut->eval();
}
static void axi_tick() {
    // one AXI clock with an iq clock alongside (the CDC handshakes need both)
    dut->s_axi_aclk = 0; dut->iq_clk = 0; dut->eval();
    dut->s_axi_aclk = 1; dut->eval();
    dut->iq_clk = 1; dut->eval();
}

static void axi_write(uint32_t addr, uint32_t data) {
    dut->s_axi_awaddr = addr; dut->s_axi_awvalid = 1;
    dut->s_axi_wdata = data; dut->s_axi_wstrb = 0xF; dut->s_axi_wvalid = 1;
    dut->s_axi_bready = 1;
    int aw = 0, w = 0;
    for (int t = 0; t < 100; ++t) {
        int awr = dut->s_axi_awready, wr = dut->s_axi_wready;
        axi_tick();
        if (awr && !aw) { aw = 1; dut->s_axi_awvalid = 0; }
        if (wr && !w) { w = 1; dut->s_axi_wvalid = 0; }
        if (dut->s_axi_bvalid) { axi_tick(); dut->s_axi_bready = 0; return; }
    }
    fprintf(stderr, "AXI write 0x%02x timed out\n", addr); exit(1);
}

static uint32_t axi_read(uint32_t addr) {
    dut->s_axi_araddr = addr; dut->s_axi_arvalid = 1; dut->s_axi_rready = 1;
    for (int t = 0; t < 100; ++t) {
        int ar = dut->s_axi_arready;
        axi_tick();
        if (ar) dut->s_axi_arvalid = 0;
        if (dut->s_axi_rvalid) { uint32_t v = dut->s_axi_rdata; axi_tick(); dut->s_axi_rready = 0; return v; }
    }
    fprintf(stderr, "AXI read 0x%02x timed out\n", addr); exit(1);
}

static void wait_applied() {
    for (int t = 0; t < 200; ++t) { if (axi_read(0x10) & 1) return; }
    fprintf(stderr, "CTRL never applied in the iq_clk domain\n"); exit(1);
}

struct Opts {
    int shift = 0, pol = 1, rx2 = 0;
    double sound = 6.5e6, rate = 30.72e6, gaps = 0;
    long max = -1;
    int am = 0;
};

static std::vector<int16_t> load_iq(const char *path, const Opts &o) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    std::vector<int16_t> v;
    int16_t buf[8192];
    size_t n;
    while ((n = fread(buf, 2, 8192, f)) > 0) {
        for (size_t k = 0; k < n; ++k) v.push_back((int16_t)(buf[k] >> o.shift));
        if (o.max > 0 && (long)v.size() >= 2 * o.max) break;
    }
    fclose(f);
    v.resize(v.size() & ~(size_t)1);
    if (o.max > 0 && (long)v.size() > 2 * o.max) v.resize(2 * o.max);
    return v;
}

static std::vector<int16_t> synth(const std::string &name, long n, double rate) {
    std::vector<int16_t> v(2 * n);
    std::mt19937 rng(12345);
    std::normal_distribution<double> g(0, 1);
    std::uniform_int_distribution<int> u(-32768, 32767);
    double ph = 0, sph = 0;
    for (long k = 0; k < n; ++k) {
        double i = 0, q = 0;
        if (name == "fm") {
            double t = k / rate;
            // video-like baseband: 15.734 kHz line sawtooth + 3.58 MHz chroma-ish tone + sync dips
            double line = fmod(t * 15734.0, 1.0);
            double vid = (line < 0.075 ? -0.3 : 0.7 * line) + 0.15 * sin(2 * M_PI * 3.579545e6 * t);
            double sc = 0.1 * sin(sph);                       // sound subcarrier, FM by 1 kHz, 25 kHz dev
            sph += 2 * M_PI * (6.5e6 + 25e3 * sin(2 * M_PI * 1000 * t)) / rate;
            double dev = 8e6 * (vid + sc);                    // 8 MHz/V
            ph += 2 * M_PI * dev / rate;
            // amplitude: normal ~1500, with overload bursts (clamped at 12 bits) and deep fades
            double seg = fmod(t * 200.0, 1.0);
            double a = seg < 0.1 ? 9000 : seg < 0.15 ? 40 : 1500;
            i = a * cos(ph) + 30 * g(rng);
            q = a * sin(ph) + 30 * g(rng);
        } else if (name == "am") {
            // AM ATV, 2.75 MHz above the carrier, 40 kHz off: lines, colour, FM sound at 4.5 MHz, overload and fades
            double t = k / rate, line = fmod(t * 15734.0, 1.0), seg = fmod(t * 200.0, 1.0);
            double e = line < 0.075 ? 1 : 0.7 - 0.5 * line + 0.1 * sin(2 * M_PI * 3.579545e6 * t);
            double a = seg < 0.1 ? 9000 : seg < 0.15 ? 40 : 1200;
            sph += 2 * M_PI * (4.5e6 + 25e3 * sin(2 * M_PI * 1000 * t)) / rate; ph += 2 * M_PI * -2.71e6 / rate;
            i = a * (e * cos(ph) + 0.3 * cos(ph + sph)) + 30 * g(rng);
            q = a * (e * sin(ph) + 0.3 * sin(ph + sph)) + 30 * g(rng);
        } else if (name == "loud") {
            // a huge 6.5 MHz component (9.5 MHz peak deviation): the CIC output clips at 16 bits.
            // (The 14-bit audio clamp cannot trigger: 16 steps of at most 2^19, >> 10, fit.)
            double t = k / rate;
            sph += 2 * M_PI * (6.5e6 + 20e3 * sin(2 * M_PI * 1000 * t)) / rate;
            ph += 2 * M_PI * 9.5e6 * cos(sph) / rate;
            i = 1800 * cos(ph); q = 1800 * sin(ph);
        } else if (name == "flip") {
            // half-turn steps: the discriminator hits -2^17, which polarity -1 must clamp to 2^17-1
            i = (k & 1) ? -1000 : 1000; q = (k % 7 == 0) ? 3 : 0;
        } else if (name == "noise") {
            i = u(rng); q = u(rng);
        } else if (name == "dc") {
            i = 1000; q = -700;
        } else if (name != "zero") {
            fprintf(stderr, "unknown synth %s\n", name.c_str()); exit(2);
        }
        v[2 * k] = (int16_t)std::lrint(std::fmax(-32768, std::fmin(32767, i)));
        v[2 * k + 1] = (int16_t)std::lrint(std::fmax(-32768, std::fmin(32767, q)));
    }
    return v;
}

static int run(const char *label, const std::vector<int16_t> &iq, const Opts &o) {
    size_t n = iq.size() / 2;
    std::mt19937 rng(777);
    std::uniform_real_distribution<double> ur(0, 1);
    uint32_t nco = (uint32_t)(o.sound / o.rate * 4294967296.0 + 0.5);

    // 1. bypass: CTRL = 0 -> RX1 passes untouched, valid included
    axi_write(0x00, 0);
    wait_applied();
    long bypass_bad = 0;
    for (size_t k = 0; k < 2000 && k < n; ++k) {
        int v = (k % 3) != 2;
        dut->strobe_in = v;
        dut->re_in = iq[2 * k]; dut->im_in = iq[2 * k + 1];
        dut->re2_in = (int16_t)~iq[2 * k]; dut->im2_in = (int16_t)~iq[2 * k + 1];
        dut->eval();
        if (dut->strobe_out != v || (int16_t)dut->re_out != iq[2 * k] || (int16_t)dut->im_out != iq[2 * k + 1]) bypass_bad++;
        iq_tick();
    }
    dut->strobe_in = 0;

    // 2. FM front end
    axi_write(0x0C, nco);
    axi_write(0x00, 1u | (o.pol < 0 ? 2u : 0u) | (o.rx2 ? 4u : 0u) | (o.am ? 64u : 0u) | (o.am == 2 ? 128u : 0u));
    wait_applied();
    if (axi_read(0x0C) != nco) { fprintf(stderr, "NCO_INC read-back mismatch\n"); return 1; }

    FmFront model;
    fmfront_init(&model, o.rate, o.sound, o.pol);
    model.am = o.am;
    std::vector<int16_t> ref;
    ref.reserve(n + 2);
    long vsat = 0, asat = 0, audio = 0;
    for (size_t k = 0; k < n; ++k) {
        int16_t vi, vq;
        if (fmfront_step(&model, iq[2 * k], iq[2 * k + 1], &vi, &vq)) {
            ref.push_back(vi); ref.push_back(vq);
            if (vi == 32767 || vi == -32768) vsat++;
            if (vq & 0x4000) { audio++; int a = fmfront_sx((uint32_t)vq, 14); if (a == 8191 || a == -8192) asat++; }
        }
    }

    size_t got = 0;
    long bad = 0, first_bad = -1;
    auto check = [&]() {
        if (!dut->strobe_out) return;
        int16_t hi = (int16_t)dut->re_out, hq = (int16_t)dut->im_out;
        if (2 * got + 1 < ref.size()) {
            if (hi != ref[2 * got] || hq != ref[2 * got + 1]) {
                if (bad < 5)
                    fprintf(stderr, "  %s word %zu: HDL %6d %04x  model %6d %04x\n", label, got, hi, (uint16_t)hq,
                            ref[2 * got], (uint16_t)ref[2 * got + 1]);
                if (first_bad < 0) first_bad = (long)got;
                bad++;
            }
        }
        got++;
    };
    for (size_t k = 0; k < n; ++k) {
        while (o.gaps > 0 && ur(rng) < o.gaps) { dut->strobe_in = 0; iq_tick(); check(); }
        dut->strobe_in = 1;
        int16_t a = iq[2 * k], b = iq[2 * k + 1];
        if (o.rx2) { dut->re2_in = a; dut->im2_in = b; dut->re_in = (int16_t)(a ^ 0x5A5); dut->im_in = (int16_t)(b ^ 0x3C3); }
        else { dut->re_in = a; dut->im_in = b; dut->re2_in = (int16_t)~a; dut->im2_in = (int16_t)~b; }
        iq_tick();
        check();
    }
    dut->strobe_in = 0;
    // the pipeline holds the last words until more samples come: they are not compared
    size_t want = ref.size() / 2;
    long missing = (long)want - (long)got;

    // counters through the AXI snapshot (two rounds so the bank is fresh)
    for (int t = 0; t < 40; ++t) axi_tick();
    uint32_t words = axi_read(0x14), aud = axi_read(0x18), status = axi_read(0x10);
    // count the audio words the HDL emitted (the model's tail beyond `got` is still in the pipeline)
    long hdl_audio = 0;
    for (size_t w = 0; w < got && 2 * w + 1 < ref.size(); ++w) if (ref[2 * w + 1] & 0x4000) hdl_audio++;

    int ok = bad == 0 && bypass_bad == 0 && missing >= 0 && missing < 64 && words == got && (long)aud == hdl_audio &&
             (status & 2) && got > 0;
    printf("%-34s %9zu in, %8zu words (%ld in flight), %6ld audio, video sat %ld, audio sat %ld, "
           "bypass errors %ld, mismatches %ld -> %s\n",
           label, n, got, missing, audio, vsat, asat, bypass_bad, bad, ok ? "PASS" : "FAIL");
    if (!ok && first_bad >= 0) printf("  first mismatch at word %ld\n", first_bad);
    if (!ok && words != got) printf("  WORDS register %u != %zu\n", words, got);
    if (!ok && (long)aud != hdl_audio) printf("  AUDIO register %u != %ld\n", aud, hdl_audio);
    axi_write(0x00, 0);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    ctx = std::make_unique<VerilatedContext>();
    ctx->commandArgs(argc, argv);
    dut = new Vfmatv_rx_axi{ctx.get()};
    dut->s_axi_aresetn = 0; dut->iq_rst_n = 0;
    for (int t = 0; t < 8; ++t) axi_tick();
    dut->s_axi_aresetn = 1; dut->iq_rst_n = 1;
    for (int t = 0; t < 8; ++t) axi_tick();
    if (axi_read(0x04) != 0x464D5456 || axi_read(0x08) != 0x00010002 || axi_read(0x00) != 0 ||
        axi_read(0x0C) != 0x362AAAAB) {
        fprintf(stderr, "ID / VERSION / reset values wrong\n"); return 1;
    }

    // TX channel select (CTRL[4] route, CTRL[5] TX2): stock pass-through, TX1 only, TX2 only, and the RX
    // bits must not disturb it
    {
        std::mt19937 rng(99);
        long txbad = 0;
        const uint32_t ctrls[] = {0x00, 0x20, 0x10, 0x30, 0x13, 0x37};
        for (uint32_t c : ctrls) {
            axi_write(0x00, c);
            wait_applied();
            int route = (c >> 4) & 1, tx2 = (c >> 5) & 1;
            for (int k = 0; k < 500; ++k) {
                uint16_t a = rng(), b = rng(), d = rng(), e = rng();
                dut->upack_i_in = a; dut->upack_q_in = b; dut->upack_i2_in = d; dut->upack_q2_in = e;
                dut->eval();
                uint16_t w1i = (route && tx2) ? 0 : a, w1q = (route && tx2) ? 0 : b;
                uint16_t w2i = (route && !tx2) ? 0 : d, w2q = (route && !tx2) ? 0 : e;
                if (dut->dac_i_out != w1i || dut->dac_q_out != w1q || dut->dac_i2_out != w2i || dut->dac_q2_out != w2q) txbad++;
                iq_tick();
            }
        }
        axi_write(0x00, 0);
        wait_applied();
        printf("TX channel select (pass-through / TX1 / TX2, 6 CTRL values x 500 samples): %ld errors -> %s\n",
               txbad, txbad ? "FAIL" : "PASS");
        if (txbad) return 1;
    }

    Opts o;
    int runs = 0, fails = 0;
    for (int a = 1; a < argc; ++a) {
        std::string s = argv[a];
        auto next = [&]() -> const char * { if (a + 1 >= argc) { fprintf(stderr, "%s needs a value\n", s.c_str()); exit(2); } return argv[++a]; };
        if (s == "--shift") o.shift = atoi(next());
        else if (s == "--pol") o.pol = atoi(next()) < 0 ? -1 : 1;
        else if (s == "--sound") o.sound = atof(next());
        else if (s == "--rate") o.rate = atof(next());
        else if (s == "--gaps") o.gaps = atof(next());
        else if (s == "--am") o.am = atoi(next());
        else if (s == "--rx2") o.rx2 = atoi(next());
        else if (s == "--max") o.max = atol(next());
        else if (s == "--iq") {
            const char *p = next();
            auto v = load_iq(p, o);
            std::string label = std::string(strrchr(p, '/') ? strrchr(p, '/') + 1 : p);
            char extra[96];
            snprintf(extra, sizeof extra, " pol%+d%s%s", o.pol, o.gaps > 0 ? " gaps" : "", o.rx2 ? " rx2" : "");
            fails += run((label + extra).c_str(), v, o); runs++;
        } else if (s == "--synth") {
            std::string arg = next();
            size_t c = arg.find(':');
            std::string name = arg.substr(0, c);
            long n = c == std::string::npos ? 200000 : atol(arg.c_str() + c + 1);
            auto v = synth(name, n, o.rate);
            char label[96];
            snprintf(label, sizeof label, "synth %s pol%+d%s%s%s", name.c_str(), o.pol, o.gaps > 0 ? " gaps" : "",
                     o.rx2 ? " rx2" : o.am ? " AM" : "", o.sound != 6.5e6 ? " nco" : "");
            fails += run(label, v, o); runs++;
        } else { fprintf(stderr, "unknown argument %s\n", s.c_str()); return 2; }
    }
    if (!runs) { fprintf(stderr, "no runs given\n"); return 2; }
    printf("tb_fmatv_front: %d/%d runs bit-exact\n", runs - fails, runs);
    dut->final();
    delete dut;
    return fails ? 1 : 0;
}
