// DVB-T2 in a narrow channel (62.5 to 667 kHz), transmit side: a transport stream through app/dvbt/src/dvbt2_mod.h,
// with the frame layout the transmit daemon would choose, into rtl/dvbt_tx_core.v in symbol mode with the 3x FIR
// and the CIC interpolator behind it. Writes what goes to the DAC, for tb_t2_rx_axi --cic.
//
//   tb OUT.cs16 OUT.ts BW_MHZ MOD(0..3) COD(0..7) GI(0..3) FRAMES [frame_ms]
//
// The core must send every record, with no underrun, no clipping and no header or sequence error.
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

#include "Vdvbt_tx_core.h"
#include "verilated.h"
#include "dvbt2_mod.h"
#include "dvbt_narrow.h"

typedef std::complex<double> cd;
static constexpr int N = 2048;
static int br11(int n) { int r = 0; for (int b = 0; b < 11; ++b) r |= ((n >> b) & 1) << (10 - b); return r; }
static void ifft(std::vector<cd>& a) {
    static std::vector<cd> tw;
    if (tw.empty()) for (int k = 0; k < N / 2; k++) tw.push_back(std::polar(1.0, 2.0 * M_PI * k / N));
    for (int i = 0; i < N; i++) { int j = br11(i); if (i < j) std::swap(a[(size_t)i], a[(size_t)j]); }
    for (int len = 2; len <= N; len <<= 1)
        for (int i = 0; i < N; i += len)
            for (int j = 0; j < len / 2; ++j) {
                cd u = a[(size_t)(i + j)], v = a[(size_t)(i + j + len / 2)] * tw[(size_t)(j * (N / len))];
                a[(size_t)(i + j)] = u + v;
                a[(size_t)(i + j + len / 2)] = u - v;
            }
}
static uint16_t sat16(double v) { long r = std::lround(v); return (uint16_t)(int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r); }

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 8) { std::fprintf(stderr, "usage: see the source\n"); return 2; }
    const double bw = std::atof(argv[3]);
    const int mod = std::atoi(argv[4]), cod = std::atoi(argv[5]), gi = std::atoi(argv[6]), frames = std::atoi(argv[7]);
    const dvbt_narrow_t* nb = dvbt_narrow_find(bw);
    dvbt2_cfg_t c;
    if (!nb || dvbt2_mod_default_cfg(&c, mod, cod, gi, 0, bw, argc > 8 ? std::atof(argv[8]) : 0.0)) { std::fprintf(stderr, "no such mode\n"); return 2; }
    Dvbt2Mod m;
    if (dvbt2_mod_open(&m, &c)) { std::fprintf(stderr, "dvbt2_mod_open failed\n"); return 2; }
    const double sec = (double)dvbt2_mod_cfg_frame_samples(&c) / dvbt2_mod_fs_hz(bw);
    std::printf("[tx] %.3g MHz: %d data symbols, PP%d, %d FEC blocks, frame %.3f s, %.0f bit/s\n", bw, c.data_symbols, c.pp, c.fec_blocks,
                sec, dvbt2_mod_ts_bps(&c, bw));
    std::vector<uint32_t> words;
    FILE* ft = std::fopen(argv[2], "wb");
    FILE* fo = std::fopen(argv[1], "wb");
    if (!ft || !fo) { std::fprintf(stderr, "cannot write\n"); return 2; }
    uint32_t lcg = 12345;
    for (int fr = 0; fr < frames;) {
        uint8_t p[188] = {0x47, 0x01, 0x00, 0x10};
        for (int i = 4; i < 188; i++) { lcg = lcg * 1664525u + 1013904223u; p[i] = (uint8_t)(lcg >> 24); }
        std::fwrite(p, 1, 188, ft);
        if (!dvbt2_mod_feed_ts(&m, p)) continue;
        const uint32_t n = dvbt2_mod_avail(&m);
        const uint32_t* w = dvbt2_mod_take(&m, n);
        words.insert(words.end(), w, w + n);
        fr++;
    }
    std::fclose(ft);

    Vdvbt_tx_core dut;
    auto tick = [&]() { dut.clk = 1; dut.eval(); dut.clk = 0; dut.eval(); };
    dut.clk = 0; dut.rst_n = 0; dut.enable = 1; dut.gi_sel = (uint8_t)gi; dut.interp3_en = 1; dut.fec_code = 1; dut.mod_sel = 0;
    dut.hw_fec_en = 0; dut.sym_mode = 1; dut.win_sel = 2; dut.tx_gain = 4096;
    dut.cic_ratio_m1 = (uint8_t)(nb->cic - 1); dut.cic_shift = (uint8_t)nb->sh_tx;
    dut.upack_rd_valid = 0; dut.upack_i_in = 0; dut.upack_q_in = 0; dut.dac_rd_req = 0;
    dut.m_axis_fft_tready = 1; dut.s_axis_fft_tvalid = 0; dut.s_axis_fft_tdata = 0; dut.s_axis_fft_tlast = 0;
    for (int i = 0; i < 16; i++) tick();
    dut.rst_n = 1;

    std::vector<cd> in;
    std::deque<uint32_t> out;
    size_t rd = 0, sent = 0;
    bool prev = false;
    const size_t total = ((size_t)dvbt2_mod_cfg_frame_samples(&c) * (size_t)frames + 6000) * 3 * (size_t)nb->cic;
    double pw = 0; long peak = 0; size_t on = 0;
    std::vector<int16_t> obuf;
    for (size_t cyc = 0; cyc < total; cyc++) {
        dut.upack_rd_valid = prev && rd < words.size();
        if (dut.upack_rd_valid) { dut.upack_i_in = (uint16_t)words[rd]; dut.upack_q_in = (uint16_t)(words[rd] >> 16); rd++; }
        dut.dac_rd_req = 1;
        dut.s_axis_fft_tvalid = !out.empty();
        dut.s_axis_fft_tlast = 0;
        if (!out.empty()) { dut.s_axis_fft_tdata = out.front(); out.pop_front(); dut.s_axis_fft_tlast = ++sent % N == 0; }
        prev = dut.upack_rd_en;
        const bool cap = dut.m_axis_fft_tvalid;
        const uint32_t beat = dut.m_axis_fft_tdata;
        tick();
        if (cap) {
            in.emplace_back((double)(int16_t)beat, (double)(int16_t)(beat >> 16));
            if ((int)in.size() == N) {
                ifft(in);
                for (int k = 0; k < N; k++) {
                    const cd v = in[(size_t)br11(k)] / 256.0;
                    out.push_back(((uint32_t)sat16(v.imag()) << 16) | sat16(v.real()));
                }
                in.clear();
            }
        }
        const int16_t i = dut.dac_valid_out ? (int16_t)dut.dac_i_out : 0, q = dut.dac_valid_out ? (int16_t)dut.dac_q_out : 0;
        obuf.push_back(i); obuf.push_back(q);
        if (obuf.size() >= 65536) { std::fwrite(obuf.data(), 2, obuf.size(), fo); obuf.clear(); }
        if (i || q) { pw += (double)i * i + (double)q * q; on++; peak = std::max(peak, std::max(std::labs((long)i), std::labs((long)q))); }
    }
    std::fwrite(obuf.data(), 2, obuf.size(), fo);
    std::fclose(fo);
    const uint32_t want = (uint32_t)(frames * (1 + DVBT2_N_P2 + c.data_symbols));
    // the core runs dry once, behind the last frame
    const bool ok = dut.sym_count == want && dut.underrun_count <= 1 && dut.clip_count == 0 && dut.hdr_err_count == 0 && dut.seq_err_count == 0;
    std::printf("[tx] %s: %u of %u records, %u underruns, %u clips, %u header and %u sequence errors, rms %.0f, peak %ld\n", ok ? "OK" : "FAIL",
                dut.sym_count, want, dut.underrun_count, dut.clip_count, dut.hdr_err_count, dut.seq_err_count, std::sqrt(pw / (double)(on ? on : 1)), peak);
    dut.final();
    return ok ? 0 : 1;
}
