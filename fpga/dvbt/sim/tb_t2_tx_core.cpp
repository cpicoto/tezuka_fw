// DVB-T2 symbol mode of rtl/dvbt_tx_core.v (fpga/dvbt/docs/t2_symbol_mode.md).
//
// Builds T2 frames with app/dvbt/src/dvbt2_frame.h, packs them into DMA words with
// app/dvbt/src/dvbt2_symword.h, drives the core (with a behavioural model of the Xilinx IFFT, as
// tb_tx_core.cpp) and compares every output sample with the expected signal: P1, then each
// symbol with its guard interval, computed from the same carriers with a double precision IFFT
// (as fpga/dvbt/sim/grdtv/t2_frame_check.cpp), or read from a gr-dtv dump (--grdtv). The
// figure is the error vector magnitude after removing one complex gain and the delay. With the
// x3 interpolator the expected signal goes through the same 57 taps (interp3_fir.v) first.
//
//   tb [--gi 0..3] [--interp3] [--frames 3] [--symbols 20] [--pp 1..7] [--mod 0..3] [--win 0..2]
//      [--gain 4096] [--lat N] [--stress] [--test underrun|errors] [--out file.cs16]
//      [--grdtv DIR --rate 0..5 --blocks N [--l1mod 0..3] [--rot] [--ti N]]
//
//   --lat N        clocks between the last IFFT input and the first IFFT output (0 here; the IP has more)
//   --stress       gaps in dac_rd_req and back-pressure on the IFFT input, as tb_tx_core.cpp
//   --test underrun  the DMA stops for a while in the second frame: the core must send silence,
//                  count the underrun, and go on with the next record without losing one
//   --test errors  stray words between records and one symbol record missing: header and
//                  sequence error counters, and the signal after them
//   --grdtv DIR    PLP cells and expected samples from grdtv_t2_tx.py --dump DIR (the frame
//                  options must be those of the dump)
//
// Built for dvbt_tx_core, or with -DT2_TB_AXI for dvbt_tx_axi: then the mode is set through
// CTRL bit 14 and CAP_VER bit 6 and the counters are read back through the registers.
// Exit code 0 when every check passes.
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#ifdef T2_TB_AXI
#include "Vdvbt_tx_axi.h"
typedef Vdvbt_tx_axi Dut;
#else
#include "Vdvbt_tx_core.h"
typedef Vdvbt_tx_core Dut;
#endif
#include "verilated.h"
#include "dvbt2_symword.h"   // app/dvbt/src, on the include path (includes dvbt2_frame.h)

typedef std::complex<double> cd;
static constexpr int N_FFT = 2048;

static inline int br11(int n) { int r = 0; for (int b = 0; b < 11; ++b) r |= ((n >> b) & 1) << (10 - b); return r; }

// in-place inverse FFT without scaling (exponent +j)
static void ifft2048(std::vector<cd>& a) {
    for (int i = 1, j = 0; i < N_FFT; ++i) {
        int bit = N_FFT >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (int len = 2; len <= N_FFT; len <<= 1) {
        double ang = +2.0 * M_PI / len;
        cd wlen(std::cos(ang), std::sin(ang));
        for (int i = 0; i < N_FFT; i += len) {
            cd w(1.0, 0.0);
            for (int j = 0; j < len / 2; ++j) {
                cd u = a[i + j], v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= wlen;
            }
        }
    }
}

static inline int16_t sat16(double x) {
    long v = std::lround(x);
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}

static std::vector<dvbt2_cf> load_cf32(const std::string& path, size_t want) {
    std::vector<dvbt2_cf> v(want);
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) { std::fprintf(stderr, "[t2_tb] cannot open %s\n", path.c_str()); std::exit(2); }
    size_t got = std::fread(v.data(), sizeof(dvbt2_cf), want, fp);
    std::fclose(fp);
    if (got != want) { std::fprintf(stderr, "[t2_tb] %s: %zu items, expected %zu (wrong frame options?)\n", path.c_str(), got, want); std::exit(2); }
    return v;
}

// one record of the expected signal
struct Seg { size_t start, len; bool p1; int frame, sym; };

// The 57 taps of rtl/interp3_fir.v as its three phases of 19 (Q15): p2[k] = p0[18 - k]
static void interp3_taps(double p[3][19]) {
    static const int ce[9] = {195, -417, 362, -679, 822, -1148, 1546, -2540, 7856};       // p0[k] + p0[18-k]
    static const int co[9] = {-49, 329, -668, 1145, -1916, 3060, -4926, 8506, -20034};    // p0[k] - p0[18-k]
    static const int p1[10] = {138, -280, 273, -451, 531, -668, 756, -844, 889, 32095};
    for (int k = 0; k < 9; k++) {
        p[0][k] = (ce[k] + co[k]) / 2.0 / 32768.0;
        p[0][18 - k] = (ce[k] - co[k]) / 2.0 / 32768.0;
        p[1][k] = p[1][18 - k] = p1[k] / 32768.0;
    }
    p[0][9] = 26765.0 / 32768.0;
    p[1][9] = p1[9] / 32768.0;
    for (int k = 0; k < 19; k++) p[2][k] = p[0][18 - k];
}

struct Acc {
    cd yr = 0; double rr = 0, yy = 0; size_t n = 0;
    void add(cd y, cd r) { yr += y * std::conj(r); rr += std::norm(r); yy += std::norm(y); n++; }
    cd gain() const { return rr > 0 ? yr / rr : cd(0, 0); }
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    dvbt2_cfg_t c;
    std::memset(&c, 0, sizeof c);
    c.pp = 4; c.num_t2_frames = 2; c.data_symbols = 20; c.plp_mod = 3; c.plp_cod = 1; c.fec_blocks = 0;
    c.network_id = 0x3085; c.t2_system_id = 0x8001; c.frequency = 729833333u; c.plp_group_id = 1;
    int frames = 3, interp3 = 0, win = 0, gain = 4096, lat = 0, stress = 0;
    std::string test, grdtv, out_path;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); } return argv[++i]; };
        if (a == "--gi") c.gi = std::atoi(val());
        else if (a == "--interp3") interp3 = 1;
        else if (a == "--frames") frames = std::atoi(val());
        else if (a == "--symbols") c.data_symbols = std::atoi(val());
        else if (a == "--pp") c.pp = std::atoi(val());
        else if (a == "--mod") c.plp_mod = std::atoi(val());
        else if (a == "--rate") c.plp_cod = std::atoi(val());
        else if (a == "--blocks") c.fec_blocks = std::atoi(val());
        else if (a == "--l1mod") c.l1_mod = std::atoi(val());
        else if (a == "--ti") c.ti_blocks = std::atoi(val());
        else if (a == "--rot") c.plp_rotation = 1;
        else if (a == "--win") win = std::atoi(val());
        else if (a == "--gain") gain = std::atoi(val());
        else if (a == "--lat") lat = std::atoi(val());
        else if (a == "--stress") stress = 1;
        else if (a == "--test") test = val();
        else if (a == "--grdtv") grdtv = val();
        else if (a == "--out") out_path = val();
        else if (a[0] == '+') continue;   // Verilator plusargs
        else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    const bool t_underrun = (test == "underrun"), t_errors = (test == "errors");
    if (!test.empty() && !t_underrun && !t_errors) { std::fprintf(stderr, "unknown --test %s\n", test.c_str()); return 2; }
    if ((t_underrun || t_errors) && (interp3 || win)) { std::fprintf(stderr, "--test needs the 1x rate and no window\n"); return 2; }
    if (frames < 1 || c.gi < 0 || c.gi > 3 || win < 0 || win > 3) { std::fprintf(stderr, "bad option value\n"); return 2; }

    // ------------------------------------------------------------------------------------------
    // 1. T2 frames: carriers, DMA words and the expected signal (unit mean power)
    // ------------------------------------------------------------------------------------------
    static dvbt2_frame_t f;
    int rc;
    if (c.fec_blocks > 0) {
        rc = dvbt2_frame_init(&f, &c);
    } else {   // as many FEC blocks as fit
        c.fec_blocks = 1023;
        while ((rc = dvbt2_frame_init(&f, &c)) == -2 && c.fec_blocks > 1) c.fec_blocks--;
    }
    if (rc) { std::printf("[t2_tb] FAIL: dvbt2_frame_init returned %d\n", rc); return 1; }
    const int guard = DVBT2_FFT >> (5 - c.gi), nsym = f.symbols;
    const size_t fc = (size_t)f.frame_cells, frame_samples = DVBT2_P1_LEN + (size_t)nsym * (size_t)(DVBT2_FFT + guard);
    static const char* const kGi[4] = {"1/32", "1/16", "1/8", "1/4"};
    static const char* const kMod[4] = {"QPSK", "16-QAM", "64-QAM", "256-QAM"};
    std::printf("[t2_tb] %d frames of P1 + %d P2 + %d data symbols, GI %s, PP%d, %s, %d FEC blocks, %s, win=%d gain=%d%s%s%s\n",
                frames, DVBT2_N_P2, c.data_symbols, kGi[c.gi], c.pp, kMod[c.plp_mod], c.fec_blocks,
                interp3 ? "x3 interpolator" : "1x rate", win, gain, stress ? ", stress" : "",
                test.empty() ? "" : ", test ", test.c_str());

    std::vector<dvbt2_cf> plp, ref_file;
    if (!grdtv.empty()) {
        plp = load_cf32(grdtv + "/07_cellint.cf32", (size_t)frames * (size_t)f.plp_cells);
        ref_file = load_cf32(grdtv + "/11_iq.cf32", (size_t)frames * frame_samples);
    } else {
        // random points of the PLP constellation, unit mean power
        static const double norm[4] = {std::sqrt(2.0), std::sqrt(10.0), std::sqrt(42.0), std::sqrt(170.0)};
        const int levels = 2 << c.plp_mod;   // per axis: 2, 4, 8, 16
        uint32_t lcg = 0x2545F491u;
        auto rnd = [&]() { lcg = lcg * 1664525u + 1013904223u; return (int)((lcg >> 12) % (uint32_t)levels); };
        plp.resize((size_t)frames * (size_t)f.plp_cells);
        for (auto& v : plp) {
            v.re = (float)((2 * rnd() - levels + 1) / norm[c.plp_mod]);
            v.im = (float)((2 * rnd() - levels + 1) / norm[c.plp_mod]);
        }
    }

    const int drop_frame = 1, drop_sym = DVBT2_N_P2 + 3;       // --test errors: the record left out
    std::vector<uint32_t> words;
    std::vector<cd> ref;
    std::vector<Seg> segs;
    std::vector<size_t> rec_word;   // first word of each record that is sent
    int pack_clip = 0, garbage = 0;
    double max_car = 0;
    {
        std::vector<dvbt2_cf> a(fc), b(fc);
        std::vector<cd> x(N_FFT);
        dvbt2_cf car[DVBT2_K_TOTAL];
        uint32_t rec[DVBT2_SYMWORD_P1_WORDS];
        for (int fr = 0; fr < frames; fr++) {
            if (t_errors && fr == 2) { for (int g = 0; g < 5; g++) words.push_back(0x0BAD0000u + (uint32_t)g); garbage += 5; }
            rec_word.push_back(words.size());
            pack_clip += dvbt2_symword_pack_p1(nsym, f.p1, rec);
            words.insert(words.end(), rec, rec + DVBT2_SYMWORD_P1_WORDS);
            segs.push_back({ref.size(), (size_t)DVBT2_P1_LEN, true, fr, -1});
            for (int i = 0; i < DVBT2_P1_LEN; i++) ref.emplace_back(f.p1[i].re, f.p1[i].im);

            dvbt2_frame_map(&f, fr, &plp[(size_t)fr * (size_t)f.plp_cells], a.data());
            dvbt2_freq_interleave(&f, a.data(), b.data());
            const dvbt2_cf* cells = b.data();
            for (int l = 0; l < nsym; l++) {
                cells += dvbt2_symbol_carriers(&f, l, cells, car);
                if (t_errors && fr == drop_frame && l == drop_sym) continue;
                if (t_errors && fr == 0 && l == 5) { for (int g = 0; g < 3; g++) words.push_back(0x12345678u + (uint32_t)g); garbage += 3; }
                rec_word.push_back(words.size());
                pack_clip += dvbt2_symword_pack_symbol(l, car, rec);
                words.insert(words.end(), rec, rec + DVBT2_SYMWORD_SYM_WORDS);
                std::fill(x.begin(), x.end(), cd(0.0, 0.0));
                for (int k = 0; k < DVBT2_K_TOTAL; k++) {
                    x[(size_t)((k - 852 + N_FFT) % N_FFT)] = cd(car[k].re, car[k].im);
                    max_car = std::max(max_car, (double)std::max(std::fabs(car[k].re), std::fabs(car[k].im)));
                }
                ifft2048(x);
                segs.push_back({ref.size(), (size_t)(guard + N_FFT), false, fr, l});
                for (int i = 0; i < guard; i++) ref.push_back(x[(size_t)(N_FFT - guard + i)] * DVBT2_IFFT_SCALE);
                for (int i = 0; i < N_FFT; i++) ref.push_back(x[(size_t)i] * DVBT2_IFFT_SCALE);
            }
        }
    }
    if (!grdtv.empty()) {   // gr-dtv's own samples are the reference; ours must agree with them first
        double worst = 0;
        for (size_t i = 0; i < ref.size(); i++) {
            cd g(ref_file[i].re, ref_file[i].im);
            worst = std::max(worst, std::abs(ref[i] - g));
            ref[i] = g;
        }
        std::printf("[t2_tb] reference: gr-dtv 11_iq.cf32, %zu samples (dvbt2_frame.h with a double IFFT differs by at most %.2g)\n",
                    ref.size(), worst);
        if (worst > 1e-4) { std::printf("[t2_tb] FAIL: the dump does not match these frame options\n"); return 1; }
    }
    const size_t n_rec = segs.size();
    std::printf("[t2_tb] %zu records, %zu DMA words (%u per frame), %zu samples; largest carrier value %.3f = %.0f LSB, %d values clipped by the packer\n",
                n_rec, words.size(), dvbt2_symword_frame_words(nsym), ref.size(), max_car,
                max_car * DVBT2_SYMWORD_CARRIER_ONE, pack_clip);

    // the edge window, as the core applies it: the first 8 or 16 samples of a symbol's guard
    // interval cross-fade from the cyclic continuation of the record before; never on a P1
    if (win) {
        const int W = (win == 1) ? 8 : 16;
        for (size_t s = 1; s < n_rec; s++) {
            if (segs[s].p1) continue;
            const Seg& p = segs[s - 1];
            size_t cont = p.p1 ? p.start : p.start + (size_t)guard;   // the samples that would follow the record
            for (int m = 0; m < W; m++) {
                double w = std::round(32768.0 * 0.5 * (1.0 - std::cos(M_PI * (m + 0.5) / W))) / 32768.0;
                cd prev = ref[cont + (size_t)m];
                ref[segs[s].start + (size_t)m] = prev + (ref[segs[s].start + (size_t)m] - prev) * w;
            }
        }
    }

    // ------------------------------------------------------------------------------------------
    // 2. The core, with a behavioural model of the Xilinx 2K IFFT (bit-reversed output, sum / 256)
    // ------------------------------------------------------------------------------------------
    Dut dut;
#ifdef T2_TB_AXI
    auto tick = [&]() { dut.iq_clk = 1; dut.s_axi_aclk = 1; dut.eval(); dut.iq_clk = 0; dut.s_axi_aclk = 0; dut.eval(); };
    auto axi_write = [&](uint32_t addr, uint32_t data) {
        dut.s_axi_awaddr = addr; dut.s_axi_awvalid = 1; dut.s_axi_wdata = data; dut.s_axi_wstrb = 0xF; dut.s_axi_wvalid = 1;
        dut.s_axi_bready = 1;
        tick();
        dut.s_axi_awvalid = 0; dut.s_axi_wvalid = 0;
        for (int i = 0; i < 8 && !dut.s_axi_bvalid; i++) tick();
        tick();
    };
    auto axi_read = [&](uint32_t addr) {
        dut.s_axi_araddr = addr; dut.s_axi_arvalid = 1; dut.s_axi_rready = 1;
        tick();
        dut.s_axi_arvalid = 0;
        uint32_t v = dut.s_axi_rdata;
        tick();
        return v;
    };
    dut.iq_clk = 0; dut.s_axi_aclk = 0; dut.s_axi_aresetn = 0; dut.iq_rst_n = 0;
    dut.s_axi_awvalid = 0; dut.s_axi_wvalid = 0; dut.s_axi_bready = 0; dut.s_axi_arvalid = 0; dut.s_axi_rready = 0;
    dut.upack_i2_in = 0; dut.upack_q2_in = 0; dut.m_axis_fft_cfg_tready = 1;
#else
    auto tick = [&]() { dut.clk = 1; dut.eval(); dut.clk = 0; dut.eval(); };
    dut.clk = 0; dut.rst_n = 0; dut.enable = 1;
    dut.gi_sel = (uint8_t)c.gi; dut.interp3_en = (uint8_t)interp3; dut.fec_code = 1; dut.mod_sel = 0; dut.hw_fec_en = 0;
    dut.sym_mode = 1; dut.win_sel = (uint8_t)win; dut.tx_gain = (uint16_t)gain;
#endif
    dut.upack_rd_valid = 0; dut.upack_i_in = 0; dut.upack_q_in = 0; dut.dac_rd_req = 0;
    dut.m_axis_fft_tready = 1; dut.s_axis_fft_tvalid = 0; dut.s_axis_fft_tdata = 0; dut.s_axis_fft_tlast = 0;
    for (int i = 0; i < 16; ++i) tick();
    bool reg_ok = true;
#ifdef T2_TB_AXI
    dut.s_axi_aresetn = 1; dut.iq_rst_n = 1;
    for (int i = 0; i < 16; ++i) tick();
    const uint32_t cap = axi_read(0x24);
    const uint32_t ctrl = 1u | ((uint32_t)c.gi << 1) | ((uint32_t)interp3 << 4) | ((uint32_t)win << 8) | (1u << 14);
    axi_write(0x14, (uint32_t)gain);
    axi_write(0x00, ctrl);
    for (int i = 0; i < 40; ++i) tick();   // control CDC and the IFFT configuration word
    const uint32_t ctrl_rb = axi_read(0x00);
    reg_ok = ((cap & 0x40u) != 0) && (ctrl_rb == ctrl);
    std::printf("[t2_tb] registers: CAP_VER=0x%08X (bit 6 %s), CTRL=0x%08X read back 0x%08X: %s\n",
                cap, (cap & 0x40u) ? "set" : "CLEAR", ctrl, ctrl_rb, reg_ok ? "ok" : "FAIL");
#else
    dut.rst_n = 1;
#endif

    std::vector<cd> ifft_in;
    ifft_in.reserve(N_FFT);
    struct Beat { uint32_t d; bool last; size_t not_before; };
    std::deque<Beat> ifft_q;
    std::vector<cd> cap_iq;
    cap_iq.reserve(ref.size() * (interp3 ? 3 : 1) + 65536);
    FILE* fout = out_path.empty() ? nullptr : std::fopen(out_path.c_str(), "wb");

    // --test underrun: stop the DMA at the first word of a symbol record in the second frame
    size_t pause_at = words.size() + 1, pause_len = 0, pause_left = 0;
    if (t_underrun) {
        size_t r = (size_t)(frames > 1 ? (1 + nsym) : 0) + 1 + (size_t)(nsym / 2);
        if (r >= n_rec) r = n_rec - 1;
        pause_at = rec_word[r];
        pause_len = 6 * (size_t)(N_FFT + guard);
    }

    size_t rd_idx = 0, tail = 0, cyc = 0;
    bool prev_req = false, started = false;
    const size_t rate = interp3 ? 3 : 1;
    const size_t max_cycles = (ref.size() * rate + pause_len) * (stress ? 6 : 1) + 400000;
    const size_t tail_cycles = 8 * 2560 * rate * (stress ? 5 : 1) + (size_t)lat;
    for (cyc = 0; cyc < max_cycles; ++cyc) {
        // util_ad9361_dac_upack: one word per read request, one clock later
        if (rd_idx == pause_at && pause_len) { pause_left = pause_len; pause_len = 0; }
        if (pause_left) pause_left--;
        if (prev_req && rd_idx < words.size() && !pause_left) {
            uint32_t w = words[rd_idx++];
            dut.upack_rd_valid = 1;
            dut.upack_i_in = (uint16_t)(w & 0xFFFF);
            dut.upack_q_in = (uint16_t)(w >> 16);
        } else {
            dut.upack_rd_valid = 0;
        }
        dut.dac_rd_req = stress ? ((cyc % 5) == 0 ? 1 : 0) : 1;
        dut.m_axis_fft_tready = stress ? ((cyc % 7) != 0 ? 1 : 0) : 1;

        if (!ifft_q.empty() && cyc >= ifft_q.front().not_before) {
            dut.s_axis_fft_tvalid = 1;
            dut.s_axis_fft_tdata = ifft_q.front().d;
            dut.s_axis_fft_tlast = ifft_q.front().last ? 1 : 0;
            ifft_q.pop_front();
        } else {
            dut.s_axis_fft_tvalid = 0;
            dut.s_axis_fft_tdata = 0;
            dut.s_axis_fft_tlast = 0;
        }

        prev_req = (dut.upack_rd_en != 0);
        const bool cap_fft = (dut.m_axis_fft_tvalid && dut.m_axis_fft_tready);
        const uint32_t cap_fft_data = dut.m_axis_fft_tdata;
        const bool cap_fft_last = (dut.m_axis_fft_tlast != 0);

        tick();

        if (cap_fft) {
            ifft_in.emplace_back((double)(int16_t)(cap_fft_data & 0xFFFF), (double)(int16_t)(cap_fft_data >> 16));
            if (cap_fft_last || ifft_in.size() == N_FFT) {
                if (ifft_in.size() == N_FFT) {
                    ifft2048(ifft_in);
                    for (int k = 0; k < N_FFT; ++k) {
                        uint16_t oi = (uint16_t)sat16(ifft_in[(size_t)br11(k)].real() / 256.0);
                        uint16_t oq = (uint16_t)sat16(ifft_in[(size_t)br11(k)].imag() / 256.0);
                        ifft_q.push_back({((uint32_t)oq << 16) | oi, k == N_FFT - 1, cyc + 1 + (size_t)lat});
                    }
                } else {
                    std::fprintf(stderr, "[t2_tb] ERROR: IFFT frame of %zu beats\n", ifft_in.size());
                }
                ifft_in.clear();
            }
        }

        if (dut.dac_valid_out) {
            const int16_t di = (int16_t)dut.dac_i_out, dq = (int16_t)dut.dac_q_out;
#ifdef T2_TB_AXI
            if (!started && (di != 0 || dq != 0)) started = true;
#else
            if (!started && dut.tx_active) started = true;
#endif
            if (started) {
                cap_iq.emplace_back((double)di, (double)dq);
                if (fout) { int16_t s[2] = {di, dq}; std::fwrite(s, sizeof(int16_t), 2, fout); }
            }
        }
        if (rd_idx >= words.size() && ++tail >= tail_cycles) break;
    }
    if (fout) std::fclose(fout);

#ifdef T2_TB_AXI
    for (int i = 0; i < 40; ++i) tick();
    const uint32_t sym_count = axi_read(0x0C), underruns = axi_read(0x10), clips = axi_read(0x1C), err = axi_read(0x20);
    const uint32_t hdr_err = err & 0xFFFF, seq_err = err >> 16;
#else
    const uint32_t sym_count = dut.sym_count, underruns = dut.underrun_count, clips = dut.clip_count;
    const uint32_t hdr_err = dut.hdr_err_count, seq_err = dut.seq_err_count;
#endif
    std::printf("[t2_tb] core: %u records sent (%zu expected), %u underruns, %u clips, %u header errors, %u sequence errors, %zu samples out in %zu clocks\n",
                sym_count, n_rec, underruns, clips, hdr_err, seq_err, cap_iq.size(), cyc);

    // ------------------------------------------------------------------------------------------
    // 3. Output against the expected signal
    // ------------------------------------------------------------------------------------------
    // expected signal at the output rate
    std::vector<cd> ex;
    if (interp3) {
        double p[3][19];
        interp3_taps(p);
        ex.assign(ref.size() * 3 + 60, cd(0, 0));
        for (size_t m = 0; m < ref.size() + 20; m++)
            for (int ph = 0; ph < 3; ph++) {
                cd s(0, 0);
                for (int k = 0; k < 19; k++)
                    if (m >= (size_t)k && m - (size_t)k < ref.size()) s += p[ph][k] * ref[m - (size_t)k];
                ex[3 * m + (size_t)ph] = s;
            }
    } else {
        ex = ref;
    }
    // delay: the offset of the output stream that best matches the start of the expected signal
    long best_d = 0;
    {
        double best = -1;
        const size_t span = std::min<size_t>(4096 * rate, ex.size());
        for (long d = -8; d < 300; d++) {
            cd s(0, 0);
            for (size_t i = 0; i < span; i++) {
                long j = (long)i + d;
                if (j >= 0 && (size_t)j < cap_iq.size()) s += cap_iq[(size_t)j] * std::conj(ex[i]);
            }
            if (std::abs(s) > best) { best = std::abs(s); best_d = d; }
        }
    }
    // walk the records; at the 1x rate a run of silence in front of a record is an underrun gap
    struct Map { size_t ex_start, len; long cap_start; bool p1; };
    std::vector<Map> maps;
    long ci = best_d;
    int gaps = 0;
    size_t gap_samples = 0;
    bool short_out = false;
    for (size_t s = 0; s < n_rec && !short_out; s++) {
        if (!interp3 && ci >= 0) {
            auto silent = [&](long j) { return (size_t)j < cap_iq.size() && cap_iq[(size_t)j] == cd(0, 0); };
            bool z = true;
            for (int k = 0; k < 24 && z; k++) z = silent(ci + k);
            if (z) {
                gaps++;
                while (silent(ci)) { ci++; gap_samples++; }
            }
        }
        size_t len = segs[s].len * rate;
        if (ci + (long)len > (long)cap_iq.size()) { short_out = true; break; }
        maps.push_back({segs[s].start * rate, len, ci, segs[s].p1});
        ci += (long)len;
    }
    Acc all, p1a, sya;
    for (const Map& m : maps)
        for (size_t i = 0; i < m.len; i++) {
            long j = m.cap_start + (long)i;
            if (j < 0) continue;
            all.add(cap_iq[(size_t)j], ex[m.ex_start + i]);
            (m.p1 ? p1a : sya).add(cap_iq[(size_t)j], ex[m.ex_start + i]);
        }
    const cd g = all.gain();
    double e_all = 0, e_p1 = 0, e_sym = 0, s_p1 = 0, s_sym = 0, worst_p1 = 0, worst_sym = 0;
    for (const Map& m : maps) {
        double e = 0, sg = 0;
        for (size_t i = 0; i < m.len; i++) {
            long j = m.cap_start + (long)i;
            if (j < 0) continue;
            cd r = g * ex[m.ex_start + i];
            e += std::norm(cap_iq[(size_t)j] - r);
            sg += std::norm(r);
        }
        e_all += e;
        (m.p1 ? e_p1 : e_sym) += e;
        (m.p1 ? s_p1 : s_sym) += sg;
        if (sg > 0) (m.p1 ? worst_p1 : worst_sym) = std::max(m.p1 ? worst_p1 : worst_sym, e / sg);
    }
    auto db = [](double ratio) { return ratio > 0 ? 10.0 * std::log10(ratio) : -200.0; };
    const double evm_all = db(e_all / (s_p1 + s_sym + 1e-300)), evm_p1 = db(e_p1 / (s_p1 + 1e-300)), evm_sym = db(e_sym / (s_sym + 1e-300));
    const double nominal = DVBT2_SYMWORD_OUT_RMS * gain / 4096.0;
    const double rms_p1 = p1a.n ? std::sqrt(p1a.yy / (double)p1a.n) : 0, rms_sym = sya.n ? std::sqrt(sya.yy / (double)sya.n) : 0;
    const double ref_p1 = p1a.n ? std::sqrt(p1a.rr / (double)p1a.n) : 1, ref_sym = sya.n ? std::sqrt(sya.rr / (double)sya.n) : 1;
    std::printf("[t2_tb] delay %ld samples, gain %.2f LSB per unit (nominal %.2f, ratio %.5f, phase %.5f rad); gain on P1 %.2f, on symbols %.2f\n",
                best_d, std::abs(g), nominal, std::abs(g) / nominal, std::arg(g), std::abs(p1a.gain()), std::abs(sya.gain()));
    std::printf("[t2_tb] RMS: P1 %.1f LSB (expected signal %.4f), symbols %.1f LSB (expected signal %.4f)\n", rms_p1, ref_p1, rms_sym, ref_sym);
    std::printf("[t2_tb] EVM: all %.1f dB, P1 %.1f dB (worst P1 %.1f dB), symbols %.1f dB (worst symbol %.1f dB), %zu of %zu records compared, %d gaps (%zu silent samples)\n",
                evm_all, evm_p1, db(worst_p1), evm_sym, db(worst_sym), maps.size(), n_rec, gaps, gap_samples);

    // ------------------------------------------------------------------------------------------
    // 4. Verdict
    // ------------------------------------------------------------------------------------------
    const double EVM_LIMIT = -60.0;
    int fail = 0;
    auto check = [&](bool ok, const char* what) { if (!ok) { std::printf("[t2_tb] FAIL: %s\n", what); fail++; } };
    check(reg_ok, "CAP_VER bit 6 / CTRL bit 14");
    check(pack_clip == 0, "the packer clipped a value");
    check(sym_count == n_rec, "number of records sent");
    check(!short_out && maps.size() == n_rec, "output shorter than the expected signal");
    check(clips == 0, "clip counter");
    check(db(worst_p1) < EVM_LIMIT, "EVM of a P1");
    check(db(worst_sym) < EVM_LIMIT, "EVM of a symbol");
    check(std::fabs(std::abs(g) / nominal - 1.0) < 2e-3 && std::fabs(std::arg(g)) < 2e-3, "gain");
    check(std::fabs(std::abs(p1a.gain()) / std::abs(sya.gain()) - 1.0) < 2e-3, "P1 level against the symbols");
    check(hdr_err == (uint32_t)garbage, "header error counter");
    check(seq_err == (t_errors ? 1u : 0u), "sequence error counter");
    if (t_underrun) {
        // one gap in the stream, and the silence at the end of the stream counts as an underrun too
        check(gaps == 1 && gap_samples > 0, "one gap of silence expected");
        check(underruns == 2, "underrun counter (the gap and the end of the stream)");
    } else {
        check(gaps == 0, "silence inside the stream");
        check(underruns == 1, "underrun counter (only the end of the stream)");
    }
    std::printf("[t2_tb] VERDICT: %s  EVM %.1f dB (P1 %.1f dB, symbols %.1f dB)\n", fail ? "FAIL" : "PASS", evm_all, evm_p1, evm_sym);
    return fail ? 1 : 0;
}
