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

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);

    // "chan2": stream the DMA symbols on channel 2 (upack_*2_in -> dac_*2_out, CTRL[12]=1)
    // with junk on channel 1, and check that TX1 stays zero while the core is enabled.
    const bool use2 = (argc > 1 && std::string(argv[1]) == "chan2");
    auto* dut = new Vdvbt_tx_axi;
    dut->s_axi_aclk = 0; dut->s_axi_aresetn = 0;
    dut->s_axi_awaddr = 0; dut->s_axi_awvalid = 0;
    dut->s_axi_wdata = 0; dut->s_axi_wstrb = 0; dut->s_axi_wvalid = 0;
    dut->s_axi_bready = 0;
    dut->s_axi_araddr = 0; dut->s_axi_arvalid = 0; dut->s_axi_rready = 0;
    dut->iq_clk = 0; dut->iq_rst_n = 0;
    dut->upack_rd_valid = 0; dut->upack_i_in = 0; dut->upack_q_in = 0;
    dut->upack_i2_in = 0; dut->upack_q2_in = 0;
    dut->dac_rd_req = 0;
    uint64_t on_samples = 0, sel_nonzero = 0, other_nonzero = 0;
    dut->m_axis_fft_cfg_tready = 1;
    dut->m_axis_fft_tready = 1;
    dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tdata = 0; dut->s_axis_fft_tlast = 0;

    // Asynchronous dual-clock scheduler: s_axi_aclk = 100 MHz (10 ns), iq_clk = 6.857 MHz (~145.8 ns)
    // Ratio ~ 14.583333 -> step iq_clk every 14 or 15 s_axi_aclk ticks!
    uint64_t axi_ticks = 0;
    uint64_t iq_ticks = 0;
    uint32_t fft_cfg_count = 0;
    uint16_t last_fft_cfg = 0;

    // Stream state for iq_clk domain
    std::vector<uint32_t> dma_words;
    size_t rd_idx = 0;
    bool prev_upack_req = false;
    bool feed_stream = false;
    std::vector<std::complex<double>> ifft_in;
    ifft_in.reserve(N_FFT);
    struct Beat { uint32_t d; bool last; };
    std::deque<Beat> ifft_q;

    auto step_iq_edge = [&]() {
        if (feed_stream) {
            if (prev_upack_req && rd_idx < dma_words.size()) {
                uint32_t w = dma_words[rd_idx++];
                dut->upack_rd_valid = 1;
                uint16_t wi = static_cast<uint16_t>(w & 0xFFFF);
                uint16_t wq = static_cast<uint16_t>((w >> 16) & 0xFFFF);
                if (use2) {
                    dut->upack_i2_in = wi; dut->upack_q2_in = wq;
                    dut->upack_i_in = 0xDEAD; dut->upack_q_in = 0xBEEF;   // must never reach the core
                } else {
                    dut->upack_i_in = wi; dut->upack_q_in = wq;
                    dut->upack_i2_in = 0xDEAD; dut->upack_q2_in = 0xBEEF;
                }
            } else {
                dut->upack_rd_valid = 0;
            }
            dut->dac_rd_req = 1;
            if (!ifft_q.empty()) {
                dut->s_axis_fft_tvalid = 1;
                dut->s_axis_fft_tdata = ifft_q.front().d;
                dut->s_axis_fft_tlast = ifft_q.front().last ? 1 : 0;
                ifft_q.pop_front();
            } else {
                dut->s_axis_fft_tvalid = 0;
                dut->s_axis_fft_tdata = 0;
                dut->s_axis_fft_tlast = 0;
            }
            prev_upack_req = (dut->upack_rd_en != 0);
        }

        bool cap_cfg = (dut->m_axis_fft_cfg_tvalid && dut->m_axis_fft_cfg_tready && dut->fft_aresetn);
        uint16_t cfg_val = dut->m_axis_fft_cfg_tdata;
        bool cap_fft = (dut->m_axis_fft_tvalid && dut->m_axis_fft_tready && dut->fft_aresetn);
        uint32_t cap_fft_d = dut->m_axis_fft_tdata;
        bool cap_fft_l = (dut->m_axis_fft_tlast != 0);

        dut->iq_clk = 1; dut->eval();
        dut->iq_clk = 0; dut->eval();
        iq_ticks++;

        if (feed_stream && dut->dac_valid_out) {
            on_samples++;
            bool s1 = dut->dac_i_out != 0 || dut->dac_q_out != 0;
            bool s2 = dut->dac_i2_out != 0 || dut->dac_q2_out != 0;
            if (use2 ? s2 : s1) sel_nonzero++;
            if (use2 ? s1 : s2) other_nonzero++;
        }

        if (cap_cfg) {
            fft_cfg_count++;
            last_fft_cfg = cfg_val;
        }
        if (cap_fft) {
            int16_t re = static_cast<int16_t>(cap_fft_d & 0xFFFF);
            int16_t im = static_cast<int16_t>((cap_fft_d >> 16) & 0xFFFF);
            ifft_in.emplace_back(static_cast<double>(re), static_cast<double>(im));
            if (cap_fft_l || ifft_in.size() == N_FFT) {
                if (ifft_in.size() == N_FFT) {
                    ifft2048_scaled(ifft_in, 256.0);
                    for (int k = 0; k < N_FFT; ++k) {
                        uint16_t oi = static_cast<uint16_t>(sat16(ifft_in[br11(k)].real()));
                        uint16_t oq = static_cast<uint16_t>(sat16(ifft_in[br11(k)].imag()));
                        ifft_q.push_back({ (static_cast<uint32_t>(oq) << 16) | oi, k == N_FFT - 1 });
                    }
                }
                ifft_in.clear();
            }
        }
    };

    auto step_axi = [&]() {
        dut->s_axi_aclk = 1; dut->eval();
        dut->s_axi_aclk = 0; dut->eval();
        axi_ticks++;
        // True 100 MHz / 6.857143 MHz = 175 / 12 ratio -> tick iq_clk whenever (axi_ticks*12)/175 advances
        if ((axi_ticks * 12) / 175 > iq_ticks) {
            step_iq_edge();
        }
    };

    auto axi_write = [&](uint32_t addr, uint32_t val) {
        dut->s_axi_awaddr = addr; dut->s_axi_awvalid = 1;
        dut->s_axi_wdata = val; dut->s_axi_wstrb = 0xF; dut->s_axi_wvalid = 1;
        dut->s_axi_bready = 1;
        for (int t = 0; t < 32; ++t) {
            bool aw_ok = dut->s_axi_awvalid && dut->s_axi_awready;
            bool w_ok  = dut->s_axi_wvalid  && dut->s_axi_wready;
            bool b_ok  = dut->s_axi_bvalid  && dut->s_axi_bready;
            step_axi();
            if (aw_ok) dut->s_axi_awvalid = 0;
            if (w_ok)  dut->s_axi_wvalid = 0;
            if (b_ok) break;
        }
        dut->s_axi_awvalid = 0; dut->s_axi_wvalid = 0; dut->s_axi_bready = 0;
    };

    auto axi_read = [&](uint32_t addr) -> uint32_t {
        dut->s_axi_araddr = addr; dut->s_axi_arvalid = 1; dut->s_axi_rready = 1;
        uint32_t val = 0;
        for (int t = 0; t < 32; ++t) {
            bool ar_ok = dut->s_axi_arvalid && dut->s_axi_arready;
            bool r_ok  = dut->s_axi_rvalid  && dut->s_axi_rready;
            if (r_ok) val = dut->s_axi_rdata;
            step_axi();
            if (ar_ok) dut->s_axi_arvalid = 0;
            if (r_ok) break;
        }
        dut->s_axi_arvalid = 0; dut->s_axi_rready = 0;
        return val;
    };

    // Reset both domains
    for (int i = 0; i < 80; ++i) step_axi();
    dut->s_axi_aresetn = 1;
    dut->iq_rst_n = 1;
    for (int i = 0; i < 80; ++i) step_axi();

    // 1. Check MAGIC and CAP_VER
    uint32_t magic = axi_read(0x04);
    uint32_t cap   = axi_read(0x24);
    std::printf("[tx_axi] MAGIC=0x%08X CAP_VER=0x%08X\n", magic, cap);
    if (magic != 0x44565458U || ((cap >> 16) < 4U) || ((cap & 0x7U) != 0x7U)) {
        std::fprintf(stderr, "[tx_axi] FAIL: MAGIC/CAP_VER mismatch!\n");
        return 1;
    }

    // 2. Check bypass mode (enable=0)
    dut->upack_rd_valid = 1; dut->upack_i_in = 0x1234; dut->upack_q_in = 0x5678; dut->dac_rd_req = 1;
    dut->eval();
    dut->upack_i2_in = 0x9ABC; dut->upack_q2_in = 0xDEF0;
    dut->eval();
    bool bypass_ok = (dut->dac_valid_out == 1) && (dut->dac_i_out == 0x1234) &&
                     (dut->dac_q_out == 0x5678) && (dut->upack_rd_en == 1) &&
                     (dut->dac_i2_out == 0x9ABC) && (dut->dac_q2_out == 0xDEF0);
    std::printf("[tx_axi] Bypass mode check: %s\n", bypass_ok ? "PASS" : "FAIL");
    if (!bypass_ok) return 1;
    dut->upack_rd_valid = 0; dut->dac_rd_req = 0;

    // 3. Generate 120 TS packets -> ~97 OFDM symbols, with 4 garbage words at front
    //    AND drop 1 full symbol in the middle to verify BOTH hdr_err_count and seq_err_count!
    DvbtTxFec fec;
    dvbt_tx_fec_init(&fec, 1);
    dma_words.push_back(0x11111111U);
    dma_words.push_back(0x22222222U);
    dma_words.push_back(0x33333333U);
    dma_words.push_back(0x44444444U);
    uint32_t sym_tmp[2 * DVBT_TX_SYM_WORDS];
    int sym_counter = 0;
    for (int p = 0; p < 120; ++p) {
        uint8_t pkt[188];
        pkt[0] = 0x47; pkt[1] = 0x01; pkt[2] = 0x00; pkt[3] = static_cast<uint8_t>(0x10 | (p & 0xF));
        for (int b = 4; b < 188; ++b) pkt[b] = static_cast<uint8_t>((p * 31 + b * 17) & 0xFF);
        int ns = dvbt_tx_fec_feed_ts(&fec, pkt, sym_tmp);
        for (int s = 0; s < ns; ++s) {
            sym_counter++;
            if (sym_counter == 10) continue; // intentionally drop symbol 10 to trigger seq_err_count == 1!
            dma_words.insert(dma_words.end(), sym_tmp + s * DVBT_TX_SYM_WORDS, sym_tmp + (s + 1) * DVBT_TX_SYM_WORDS);
        }
    }

    // 4. Hammer back-to-back AXI writes (faster than 1 iq_clk period!) to verify coalescing CDC:
    //    Write TX_GAIN = 25800 (+16 dB relative to 1.0x -> guaranteed clipping!),
    //    Write FFT_CFG = 0x0AB4,
    //    Write CTRL = enable=1, gi=00, interp3=1 (bit4), fec=001 (bits7:5), win_sel=10 (bits9:8 -> 16-samp RC)!
    axi_write(0x14, 25800U); // +16 dB -> intentional clipping
    axi_write(0x18, 0x0AB4U);
    uint32_t ctrl_val = (2U << 8) | (1U << 5) | (1U << 4) | 1U; // 0x231
    if (use2) ctrl_val |= (1U << 12);                             // 0x1231: TX2
    axi_write(0x00, ctrl_val);
    uint32_t ctrl_rb = axi_read(0x00);
    uint32_t gain_rb = axi_read(0x14);
    std::printf("[tx_axi] Back-to-back write readback: CTRL=0x%08X (exp 0x%03X) GAIN=%u (exp 25800)\n",
                ctrl_rb, ctrl_val, gain_rb);
    if (ctrl_rb != ctrl_val || gain_rb != 25800U) return 1;

    // 5. Wait 80 AXI cycles for iq_enable=1 to cross CDC, then stream ~16 symbols past dropped sym #10!
    for (int i = 0; i < 80; ++i) step_axi();
    feed_stream = true;
    uint32_t prev_syms = 0;
    bool monotonic_ok = true;
    for (int cyc = 0; cyc < 1500000; ++cyc) {
        step_axi();
        if ((cyc % 10000) == 9999) {
            uint32_t s = axi_read(0x0C);
            if (s < prev_syms) monotonic_ok = false; // torn read would jump backward!
            prev_syms = s;
        }
    }

    uint32_t status = axi_read(0x08);
    uint32_t syms   = axi_read(0x0C);
    uint32_t und    = axi_read(0x10);
    uint32_t clips  = axi_read(0x1C);
    uint32_t errs   = axi_read(0x20);
    uint16_t hdr_e  = static_cast<uint16_t>(errs & 0xFFFF);
    uint16_t seq_e  = static_cast<uint16_t>((errs >> 16) & 0xFFFF);

    std::printf("[tx_axi] Dual-clock results: status=0x%05X syms=%u und=%u clips=%u hdr_err=%u seq_err=%u fft_cfgs=%u (0x%04X) mono=%d\n",
                status, syms, und, clips, hdr_e, seq_e, fft_cfg_count, last_fft_cfg, monotonic_ok ? 1 : 0);

    std::printf("[tx_axi] Channel %s: %llu valid DAC samples, selected channel non-zero %llu, other channel non-zero %llu\n",
                use2 ? "TX2" : "TX1", (unsigned long long)on_samples,
                (unsigned long long)sel_nonzero, (unsigned long long)other_nonzero);
    bool ok = (syms >= 2) && (clips > 0) && (hdr_e == 4) && (seq_e == 1) &&
              (fft_cfg_count >= 1) && (last_fft_cfg == 0x0AB4) && monotonic_ok &&
              (sel_nonzero > on_samples / 2) && (other_nonzero == 0);
    std::printf("[tx_axi] VERDICT: %s\n", ok ? "PASS" : "FAIL");
    delete dut;
    return ok ? 0 : 1;
}
