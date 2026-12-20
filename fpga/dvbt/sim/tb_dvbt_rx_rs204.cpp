#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "Vdvbt_rx_rs204.h"
#include "verilated.h"

// Reference GF(2^8) poly 0x11D + DVB-T RS(204,188) encoder + PRBS scrambler
static uint8_t gf_exp[512], gf_log[256];
static uint8_t rs_gen[17];
static uint8_t g_prbs[8 * 188];

static inline uint8_t gmul(uint8_t a, uint8_t b) {
    return (a && b) ? gf_exp[gf_log[a] + gf_log[b]] : 0;
}

static void init_tables() {
    int x = 1;
    for (int i = 0; i < 255; ++i) {
        gf_exp[i] = (uint8_t)x;
        gf_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
    }
    for (int i = 255; i < 512; ++i) gf_exp[i] = gf_exp[i - 255];
    gf_log[0] = 0;

    // g(x) = prod_{j=0..15} (x - alpha^j)
    std::memset(rs_gen, 0, sizeof(rs_gen));
    rs_gen[0] = 1;
    for (int j = 0; j < 16; ++j) {
        uint8_t r = gf_exp[j];
        for (int k = j + 1; k >= 1; --k)
            rs_gen[k] = rs_gen[k - 1] ^ gmul(rs_gen[k], r);
        rs_gen[0] = gmul(rs_gen[0], r);
    }

    uint8_t reg[15] = {1,0,0,1,0,1,0,1,0,0,0,0,0,0,0};
    for (int pkt = 0; pkt < 8; ++pkt) {
        for (int b = 0; b < 188; ++b) {
            uint8_t mask = 0;
            if (!(pkt == 0 && b == 0)) {
                for (int bit = 0; bit < 8; ++bit) {
                    uint8_t fb = reg[13] ^ reg[14];
                    for (int k = 14; k > 0; --k) reg[k] = reg[k - 1];
                    reg[0] = fb;
                    mask = (uint8_t)((mask << 1) | fb);
                }
                if (b == 0) mask = 0;
            }
            g_prbs[pkt * 188 + b] = mask;
        }
    }
}

static void rs204_encode(const uint8_t msg[188], uint8_t cw[204]) {
    uint8_t rem[16] = {0};
    for (int i = 0; i < 188; ++i) {
        cw[i] = msg[i];
        uint8_t fb = msg[i] ^ rem[15];
        for (int k = 15; k >= 1; --k)
            rem[k] = rem[k - 1] ^ gmul(fb, rs_gen[k]);
        rem[0] = gmul(fb, rs_gen[0]);
    }
    for (int k = 0; k < 16; ++k) cw[188 + k] = rem[15 - k];
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    init_tables();

    auto* dut = new Vdvbt_rx_rs204;
    dut->clk = 0; dut->rst_n = 0; dut->flush = 0;
    dut->in_valid = 0; dut->in_byte = 0; dut->in_pos = 0; dut->in_sf_idx = 0;

    std::vector<uint8_t> rx_bytes;
    auto tick = [&]() {
        dut->clk = 1; dut->eval();
        if (dut->out_valid) {
            rx_bytes.push_back(dut->out_i & 0xFF);
            rx_bytes.push_back((dut->out_i >> 8) & 0xFF);
            rx_bytes.push_back(dut->out_q & 0xFF);
            rx_bytes.push_back((dut->out_q >> 8) & 0xFF);
        }
        dut->clk = 0; dut->eval();
    };

    for (int i = 0; i < 8; ++i) tick();
    dut->rst_n = 1;
    for (int i = 0; i < 4; ++i) tick();

    // Feed 32 back-to-back packets at worst-case 6 MHz Rate-2/3 arrival spacing (9 clks/byte = 1836 clks/pkt)
    // Testing 0, 1, 2, 3, 4, 5, 6, 7, 8 errors (including pos=0, pos=203, adjacent 8-byte burst) + 9-byte reject!
    uint32_t rng = 0x12345678u;
    auto next_rng = [&]() -> uint32_t {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        return rng;
    };

    const int n_cases = 24;
    std::vector<std::vector<uint8_t>> expected_pkts;
    uint32_t expected_fixes = 0;
    uint32_t expected_bad = 0;

    for (int tc = 0; tc < n_cases; ++tc) {
        int sf = tc & 7;
        uint8_t plain[188];
        plain[0] = 0x47;
        for (int b = 1; b < 188; ++b) plain[b] = (uint8_t)(next_rng() & 0xFF);

        // PRBS scramble + inverted sync on sf==0
        uint8_t scram[188];
        for (int b = 0; b < 188; ++b) scram[b] = plain[b] ^ g_prbs[sf * 188 + b];
        if (sf == 0) scram[0] = 0xB8;

        uint8_t cw[204];
        rs204_encode(scram, cw);

        // Inject errors based on test case
        int n_inj = 0;
        if (tc < 9) n_inj = tc;                // 0..8 errors
        else if (tc == 9) n_inj = 8;           // 8 errors including pos 0 and pos 203
        else if (tc == 10) n_inj = 8;          // 8 adjacent burst errors at pos 100..107
        else if (tc == 11) n_inj = 9;          // 9 errors -> MUST be rejected!
        else if (tc == 12) n_inj = 9;          // 9 errors -> MUST be rejected!
        else n_inj = (tc % 9);                 // more 0..8 cases

        bool used[204] = {false};
        if (tc == 9) {
            int pos_list[8] = {0, 1, 50, 100, 150, 187, 188, 203};
            for (int e = 0; e < 8; ++e) cw[pos_list[e]] ^= (uint8_t)((next_rng() % 255) + 1);
        } else if (tc == 10) {
            for (int e = 0; e < 8; ++e) cw[100 + e] ^= (uint8_t)((next_rng() % 255) + 1);
        } else {
            for (int e = 0; e < n_inj; ++e) {
                int p;
                do { p = (int)(next_rng() % 204); } while (used[p]);
                used[p] = true;
                cw[p] ^= (uint8_t)((next_rng() % 255) + 1);
            }
        }

        if (n_inj <= 8) {
            expected_pkts.emplace_back(plain, plain + 188);
            expected_fixes += (uint32_t)n_inj;
        } else {
            expected_bad++;
        }

        // Stream 204 bytes at 1 byte per 9 clocks (1836 clks/pkt, faster than 6MHz 1/2!)
        for (int p = 0; p < 204; ++p) {
            dut->in_valid  = 1;
            dut->in_byte   = cw[p];
            dut->in_pos    = (uint8_t)p;
            dut->in_sf_idx = (uint8_t)sf;
            tick();
            dut->in_valid  = 0;
            for (int d = 0; d < 8; ++d) tick();
        }
    }

    // Drain final codeword
    for (int d = 0; d < 2000; ++d) tick();

    std::printf("[rs204] ok_pkts=%u (exp %zu) | bad_pkts=%u (exp %u) | rs_fixes=%u (exp %u) | out_bytes=%zu\n",
                dut->ok_pkts, expected_pkts.size(), dut->bad_pkts, expected_bad,
                dut->rs_fixes, expected_fixes, rx_bytes.size());

    bool pass = (dut->ok_pkts == expected_pkts.size()) &&
                (dut->bad_pkts == expected_bad) &&
                (dut->rs_fixes == expected_fixes) &&
                (rx_bytes.size() == expected_pkts.size() * 188);

    if (pass) {
        for (size_t i = 0; i < expected_pkts.size(); ++i) {
            if (std::memcmp(&rx_bytes[i * 188], expected_pkts[i].data(), 188) != 0) {
                std::fprintf(stderr, "[rs204] MISMATCH on packet %zu!\n", i);
                pass = false;
                break;
            }
        }
    }

    std::printf("[rs204] VERDICT: %s\n", pass ? "PASS (0..8 byte errors + 9-byte reject + PRBS bit-exact!)" : "FAIL");
    delete dut;
    return pass ? 0 : 1;
}
