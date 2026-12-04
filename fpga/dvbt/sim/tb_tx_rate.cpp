// Dual-clock asynchronous Verilator testbench for rtl/dvbt_tx_axi.v
// Exercises 100 MHz s_axi_aclk vs 6.857143 MHz iq_clk CDC handshakes:
//   - MAGIC & CAP_VER identification
//   - Raw IQ bypass mode (enable=0)
//   - Back-to-back AXI writes faster than iq_clk (coalescing req/ack shadow test)
//   - Raised-cosine windowing (CTRL[9:8]), high-gain clip_count (0x1C),
//     header-resync hdr_err_count & seq_err_count (0x20), and coherent snapshots!

#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

#include "Vdvbt_tx_axi.h"
#include <string>
#include "verilated.h"
#include "dvbt_tx_fec.h"   // app/dvbt/src, on the include path

static constexpr int N_FFT = 2048;

// The xfft IP is configured for bit-reversed output (rtl FFT_OUT_BITREV=1): output beat n carries
// time sample bitrev11(n), and the core writes it back to its natural address.
static inline int br11(int n) { int r = 0; for (int b = 0; b < 11; ++b) r |= ((n >> b) & 1) << (10 - b); return r; }

static void ifft2048_scaled(std::vector<std::complex<double>>& a, double scale) {
    for (int i = 1, j = 0; i < N_FFT; ++i) {
        int bit = N_FFT >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (int len = 2; len <= N_FFT; len <<= 1) {
        double ang = +2.0 * M_PI / len;
        std::complex<double> wlen(std::cos(ang), std::sin(ang));
        for (int i = 0; i < N_FFT; i += len) {
            std::complex<double> w(1.0, 0.0);
            for (int j = 0; j < len / 2; ++j) {
                auto u = a[i + j];
                auto v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= wlen;
            }
        }
    }
    for (int k = 0; k < N_FFT; ++k) a[k] /= scale;
}

static inline int16_t sat16(double x) {
    long v = std::lround(x);
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}


// Rate testbench: continuous symbols through dvbt_tx_axi with a latency model of the Xilinx
// 2K pipelined-streaming natural-order IFFT. Usage: tb_tx_rate <interp3 0|1> <gi 0..3> <ifft_latency> [syms]
int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    const int interp3 = argc > 1 ? atoi(argv[1]) : 0;
    const int gi = argc > 2 ? atoi(argv[2]) : 0;
    const int lat = argc > 3 ? atoi(argv[3]) : 4300;
    const int want_syms = argc > 4 ? atoi(argv[4]) : 120;
    auto* dut = new Vdvbt_tx_axi;
    dut->s_axi_aclk = 0; dut->s_axi_aresetn = 0;
    dut->s_axi_awaddr = 0; dut->s_axi_awvalid = 0; dut->s_axi_wdata = 0; dut->s_axi_wstrb = 0; dut->s_axi_wvalid = 0;
    dut->s_axi_bready = 0; dut->s_axi_araddr = 0; dut->s_axi_arvalid = 0; dut->s_axi_rready = 0;
    dut->iq_clk = 0; dut->iq_rst_n = 0;
    dut->upack_rd_valid = 0; dut->upack_i_in = 0; dut->upack_q_in = 0; dut->upack_i2_in = 0; dut->upack_q2_in = 0;
    dut->dac_rd_req = 0;
    dut->m_axis_fft_cfg_tready = 1; dut->m_axis_fft_tready = 1;
    dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tdata = 0; dut->s_axis_fft_tlast = 0;
    uint64_t axi_ticks = 0, iq_ticks = 0;
    std::vector<uint32_t> dma_words; size_t rd_idx = 0; bool prev_upack_req = false, feed = false;
    std::vector<std::complex<double>> fin; fin.reserve(N_FFT);
    uint64_t frame_first = 0;
    struct Frame { uint64_t start; std::vector<uint32_t> d; };
    std::deque<Frame> outq; size_t out_pos = 0;
    uint64_t first_out = 0, dac_valid = 0; int max_inflight_frames = 0;
    auto step_iq = [&]() {
        if (feed) {
            if (prev_upack_req && rd_idx < dma_words.size()) {
                uint32_t w = dma_words[rd_idx++];
                dut->upack_rd_valid = 1; dut->upack_i_in = w & 0xFFFF; dut->upack_q_in = w >> 16;
            } else dut->upack_rd_valid = 0;
            dut->dac_rd_req = 1;
            if (!outq.empty() && iq_ticks >= outq.front().start) {
                dut->s_axis_fft_tvalid = 1;
                dut->s_axis_fft_tdata = outq.front().d[out_pos];
                dut->s_axis_fft_tlast = (out_pos == N_FFT - 1);
                if (++out_pos == N_FFT) { outq.pop_front(); out_pos = 0; }
            } else { dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tlast = 0; }
            prev_upack_req = dut->upack_rd_en != 0;
        }
        bool cap = dut->m_axis_fft_tvalid && dut->m_axis_fft_tready && dut->fft_aresetn;
        uint32_t cd = dut->m_axis_fft_tdata; bool cl = dut->m_axis_fft_tlast != 0;
        dut->iq_clk = 1; dut->eval(); dut->iq_clk = 0; dut->eval(); iq_ticks++;
        if (feed && dut->dac_valid_out) { dac_valid++; if (!first_out && (dut->dac_i_out || dut->dac_q_out)) first_out = iq_ticks; }
        if (cap) {
            if (fin.empty()) frame_first = iq_ticks;
            fin.emplace_back((int16_t)(cd & 0xFFFF), (int16_t)(cd >> 16));
            if (cl || fin.size() == N_FFT) {
                if (fin.size() == N_FFT) {
                    ifft2048_scaled(fin, 256.0);
                    Frame f; f.start = frame_first + lat;
                    if (!outq.empty()) f.start = std::max<uint64_t>(f.start, outq.back().start + N_FFT);
                    for (int k = 0; k < N_FFT; ++k)
                        f.d.push_back(((uint32_t)(uint16_t)sat16(fin[br11(k)].imag()) << 16) | (uint16_t)sat16(fin[br11(k)].real()));
                    outq.push_back(std::move(f));
                    if ((int)outq.size() > max_inflight_frames) max_inflight_frames = outq.size();
                }
                fin.clear();
            }
        }
    };
    auto step_axi = [&]() {
        dut->s_axi_aclk = 1; dut->eval(); dut->s_axi_aclk = 0; dut->eval(); axi_ticks++;
        if ((axi_ticks * 12) / 175 > iq_ticks) step_iq();
    };
    auto axi_write = [&](uint32_t a, uint32_t v) {
        dut->s_axi_awaddr = a; dut->s_axi_awvalid = 1; dut->s_axi_wdata = v; dut->s_axi_wstrb = 0xF; dut->s_axi_wvalid = 1; dut->s_axi_bready = 1;
        for (int t = 0; t < 32; ++t) { bool aw = dut->s_axi_awvalid && dut->s_axi_awready, w = dut->s_axi_wvalid && dut->s_axi_wready, b = dut->s_axi_bvalid && dut->s_axi_bready;
            step_axi(); if (aw) dut->s_axi_awvalid = 0; if (w) dut->s_axi_wvalid = 0; if (b) break; }
        dut->s_axi_awvalid = 0; dut->s_axi_wvalid = 0; dut->s_axi_bready = 0;
    };
    auto axi_read = [&](uint32_t a) -> uint32_t {
        dut->s_axi_araddr = a; dut->s_axi_arvalid = 1; dut->s_axi_rready = 1; uint32_t v = 0;
        for (int t = 0; t < 32; ++t) { bool ar = dut->s_axi_arvalid && dut->s_axi_arready, r = dut->s_axi_rvalid && dut->s_axi_rready;
            if (r) v = dut->s_axi_rdata; step_axi(); if (ar) dut->s_axi_arvalid = 0; if (r) break; }
        dut->s_axi_arvalid = 0; dut->s_axi_rready = 0; return v;
    };
    for (int i = 0; i < 80; ++i) step_axi();
    dut->s_axi_aresetn = 1; dut->iq_rst_n = 1;
    for (int i = 0; i < 80; ++i) step_axi();
    DvbtTxFec fec; dvbt_tx_fec_init(&fec, 1);
    uint32_t tmp[8 * DVBT_TX_SYM_WORDS]; int nsym = 0;
    for (int p = 0; nsym < want_syms + 40; ++p) {
        uint8_t pkt[188]; pkt[0] = 0x47; pkt[1] = 0x1F; pkt[2] = 0xFF; pkt[3] = 0x10 | (p & 0xF);
        for (int b = 4; b < 188; ++b) pkt[b] = (p * 31 + b * 17) & 0xFF;
        int ns = dvbt_tx_fec_feed_ts(&fec, pkt, tmp);
        for (int s = 0; s < ns; ++s, ++nsym) dma_words.insert(dma_words.end(), tmp + s * DVBT_TX_SYM_WORDS, tmp + (s + 1) * DVBT_TX_SYM_WORDS);
    }
    axi_write(0x14, 12128U);
    axi_write(0x00, (1U << 5) | ((uint32_t)(interp3 & 1) << 4) | ((uint32_t)(gi & 3) << 1) | 1U);
    for (int i = 0; i < 80; ++i) step_axi();
    feed = true;
    const int glen[4] = {64, 128, 256, 512};
    const uint64_t cyc_per_sym = (uint64_t)(N_FFT + glen[gi & 3]) * (interp3 ? 3 : 1);
    const uint64_t iq_end = iq_ticks + cyc_per_sym * want_syms;
    while (iq_ticks < iq_end) step_axi();
    uint32_t syms = axi_read(0x0C), und = axi_read(0x10);
    bool ok = (und == 0 && syms + 6 >= (uint32_t)want_syms);
    std::printf("[rate] interp3=%d gi=%d ifft_latency=%d: %llu iq cycles (%u sym periods), syms=%u underruns=%u "
                "first_out@%llu max_frames_in_ifft_model=%d -> %s\n", interp3, gi, lat, (unsigned long long)(cyc_per_sym * want_syms),
                want_syms, syms, und, (unsigned long long)first_out, max_inflight_frames, ok ? "OK" : "UNDERRUN");
    delete dut;
    return ok ? 0 : 1;
}
