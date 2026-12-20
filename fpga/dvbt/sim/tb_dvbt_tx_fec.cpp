#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "Vdvbt_tx_fec.h"
#include "verilated.h"
#include "dvbt_tx_fec.h"

// Bit-exact verification of rtl/dvbt_tx_fec.v against golden C app/dvbt/src/dvbt_tx_fec.h
// across ALL 3 modulations (QPSK, 16-QAM, 64-QAM) x ALL 5 code rates (1/2..7/8) = 15 modes!
static bool test_mode(int mod_code, int fec_code) {
    const char* mnames[3] = {"QPSK", "16-QAM", "64-QAM"};
    const char* fnames[5] = {"1/2", "2/3", "3/4", "5/6", "7/8"};

    // 1. Generate golden reference symbol words from app/dvbt/src/dvbt_tx_fec.h
    DvbtTxFec ref;
    dvbt_tx_fec_init_ex(&ref, fec_code, mod_code);
    const int sym_w = dvbt_tx_fec_sym_words(mod_code);
    const int target_syms = 12;

    std::vector<uint8_t> ts_stream;
    std::vector<uint32_t> ref_words;
    uint32_t sym_tmp[2 * DVBT_TX_MAX_SYM_WORDS];

    uint32_t pkt_seq = 0;
    int syms_got = 0;
    while (syms_got < target_syms) {
        uint8_t pkt[188];
        pkt[0] = 0x47;
        pkt[1] = (uint8_t)(0x40 | ((pkt_seq >> 8) & 0x1F));
        pkt[2] = (uint8_t)(pkt_seq & 0xFF);
        pkt[3] = (uint8_t)(0x10 | (pkt_seq & 0x0F));
        for (int i = 4; i < 188; ++i) pkt[i] = (uint8_t)((pkt_seq * 73 + i * 29 + 11) & 0xFF);
        pkt_seq++;
        ts_stream.insert(ts_stream.end(), pkt, pkt + 188);
        int ns = dvbt_tx_fec_feed_ts(&ref, pkt, sym_tmp);
        for (int s = 0; s < ns && syms_got < target_syms; ++s) {
            ref_words.insert(ref_words.end(), sym_tmp + s * sym_w, sym_tmp + (s + 1) * sym_w);
            syms_got++;
        }
    }

    // 2. Drive rtl/dvbt_tx_fec.v with the exact same 32-bit little-endian MPEG-TS words
    auto* dut = new Vdvbt_tx_fec;
    dut->clk = 0; dut->rst_n = 0;
    dut->fec_code = (uint8_t)fec_code;
    dut->mod_sel  = (uint8_t)mod_code;
    dut->upack_rd_valid = 0;
    dut->upack_i_in = 0;
    dut->upack_q_in = 0;
    dut->out_ready = 1;

    std::vector<uint32_t> hw_words;
    hw_words.reserve(ref_words.size());
    size_t word_idx = 0;
    size_t total_in_words = ts_stream.size() / 4;
    bool prev_req = false;

    auto tick = [&]() {
        // Model util_ad9361_dac_upack 1-cycle latency from upack_rd_en -> upack_rd_valid
        if (prev_req && word_idx < total_in_words) {
            uint32_t w = (uint32_t)ts_stream[4 * word_idx + 0] |
                         ((uint32_t)ts_stream[4 * word_idx + 1] << 8) |
                         ((uint32_t)ts_stream[4 * word_idx + 2] << 16) |
                         ((uint32_t)ts_stream[4 * word_idx + 3] << 24);
            dut->upack_rd_valid = 1;
            dut->upack_i_in = (uint16_t)(w & 0xFFFF);
            dut->upack_q_in = (uint16_t)((w >> 16) & 0xFFFF);
            word_idx++;
        } else {
            dut->upack_rd_valid = 0;
        }
        dut->eval();
        prev_req = (dut->upack_rd_en != 0);

        dut->clk = 1; dut->eval();
        if (dut->out_valid && hw_words.size() < ref_words.size()) {
            hw_words.push_back(dut->out_word);
        }
        dut->clk = 0; dut->eval();
    };

    for (int i = 0; i < 8; ++i) tick();
    dut->rst_n = 1;

    // Run up to 200k cycles until all target symbols emitted
    for (int cyc = 0; cyc < 200000 && hw_words.size() < ref_words.size(); ++cyc) {
        tick();
    }

    bool ok = (hw_words.size() == ref_words.size());
    size_t first_diff = 0;
    if (ok) {
        for (size_t i = 0; i < ref_words.size(); ++i) {
            if (hw_words[i] != ref_words[i]) {
                ok = false;
                first_diff = i;
                break;
            }
        }
    }

    if (ok) {
        std::printf("[tx_fec] %-6s FEC %-3s : PASS (%zu/%zu 32-bit words BIT-EXACT across %d symbols!)\n",
                    mnames[mod_code], fnames[fec_code], hw_words.size(), ref_words.size(), target_syms);
    } else {
        std::printf("[tx_fec] %-6s FEC %-3s : FAIL (got %zu / exp %zu words; first diff at word %zu [sym %zu w %zu]: hw=0x%08X ref=0x%08X)\n",
                    mnames[mod_code], fnames[fec_code], hw_words.size(), ref_words.size(),
                    first_diff, first_diff / sym_w, first_diff % sym_w,
                    (first_diff < hw_words.size()) ? hw_words[first_diff] : 0u,
                    (first_diff < ref_words.size()) ? ref_words[first_diff] : 0u);
    }

    delete dut;
    return ok;
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    int pass = 0, total = 0;
    for (int m = 0; m < 3; ++m) {
        for (int f = 0; f < 5; ++f) {
            total++;
            if (test_mode(m, f)) pass++;
        }
    }
    std::printf("\n=== dvbt_tx_fec Summary: %d/%d modulation x FEC modes BIT-EXACT ===\n", pass, total);
    return (pass == total) ? 0 : 1;
}
