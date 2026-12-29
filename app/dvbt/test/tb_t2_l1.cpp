// L1 of a DVB-T2 signal from the words of the FPGA front end: it decodes down to low signal without all
// the iterations of the decoder, a wrong frequency offset fails, and frames received before a change of
// the settings are passed over without a decode (dvbt2_demod_hold).
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "dvbt2_demod.h"

static int fails = 0;
static void check(bool ok, const char* what) { printf("%s  %s\n", ok ? "PASS" : "FAIL", what); fails += !ok; }

// The P2 symbols of a frame, `offset` carriers out of place
static std::vector<uint32_t> frame(const dvbt2_frame_t& f, const std::vector<dvbt2_cf>& cells, double snr, int offset, std::mt19937& rng) {
    std::normal_distribution<float> g(0.f, (float)std::sqrt(0.5 * std::pow(10.0, -snr / 10.0)));
    std::vector<dvbt2_cf> car(DVBT2_K_TOTAL);
    std::vector<uint32_t> w((size_t)DVBT2_N_P2 * DVBT2_RXWORD_RECORD);
    size_t at = 0;
    for (int s = 0; s < DVBT2_N_P2; s++) {
        uint32_t* r = &w[(size_t)s * DVBT2_RXWORD_RECORD];
        at += (size_t)dvbt2_symbol_carriers(&f, s, &cells[at], car.data());
        r[0] = (DVBT2_RXWORD_MAGIC << 20) | 1u << 16 | (uint32_t)(s + 1) << 12 | (uint32_t)s;
        for (int k = 0; k < DVBT2_K_TOTAL; k++) {
            const int from = k + offset;
            const double p = 0.4 + 0.003 * s;
            dvbt2_cf v = from >= 0 && from < DVBT2_K_TOTAL ? car[(size_t)from] : dvbt2_cf{0, 0};
            v.re += g(rng);
            v.im += g(rng);
            long i = std::lround(500 * (v.re * std::cos(p) - v.im * std::sin(p))), q = std::lround(500 * (v.re * std::sin(p) + v.im * std::cos(p)));
            i = i > 2047 ? 2047 : i < -2048 ? -2048 : i;
            q = q > 2047 ? 2047 : q < -2048 ? -2048 : q;
            r[1 + k] = ((uint32_t)i & 0xfffu) | ((uint32_t)q & 0xfffu) << 12 | 40u << 24;
        }
    }
    return w;
}

static void run(const dvbt2_frame_t& f, const std::vector<dvbt2_cf>& cells, double snr, int offset, bool want) {
    const int FRAMES = 40;
    std::mt19937 rng(5);
    uint32_t ok = 0, fail = 0;
    int most = 0;
    double t = 0;
    for (int n = 0; n < FRAMES; n++) {
        const std::vector<uint32_t> w = frame(f, cells, snr, offset, rng);
        dvbt2_demod_t* d = dvbt2_demod_open();      // without a mode, as in the search
        uint8_t ts[188 * 8];
        if (!d) { fails++; return; }
        auto a = std::chrono::steady_clock::now();
        dvbt2_demod_push(d, w.data(), w.size(), ts, sizeof ts);
        t += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a).count();
        ok += d->st.l1_ok;
        fail += d->st.l1_fail;
        most = std::max(most, std::max(d->st.l1.pre_iterations, d->st.l1.post_iterations));
        dvbt2_demod_close(d);
    }
    const bool pass = want ? ok == (uint32_t)FRAMES && most <= 8 : ok == 0 && fail == (uint32_t)FRAMES;
    printf("%s  %5.1f dB, offset %2d carriers: L1 ok %u, failed %u, iterations %d at most, %.1f ms per frame\n",
           pass ? "PASS" : "FAIL", snr, offset, ok, fail, most, t / FRAMES);
    if (!pass) fails++;
}

int main() {
    static dvbt2_frame_t f;
    dvbt2_cfg_t c;
    std::mt19937 rng(1);
    memset(&c, 0, sizeof c);
    c.pp = 4; c.num_t2_frames = 2; c.data_symbols = 64; c.fec_blocks = 1; c.plp_mod = 1; c.plp_cod = 2;
    if (dvbt2_frame_init(&f, &c)) return 2;
    std::vector<dvbt2_cf> plp((size_t)f.frame_cells), raw((size_t)f.frame_cells), cells((size_t)f.frame_cells);
    for (auto& v : plp) { v.re = (rng() & 1) ? .7071f : -.7071f; v.im = (rng() & 1) ? .7071f : -.7071f; }
    dvbt2_frame_map(&f, 0, plp.data(), raw.data());
    dvbt2_freq_interleave(&f, raw.data(), cells.data());
    for (double snr : {25.0, 10.0, 5.0, 2.5}) run(f, cells, snr, 0, true);
    for (int o : {1, -1, 2, -6}) run(f, cells, 25, o, false);

    // frames to pass over, with a hold that ends in the middle of one
    const std::vector<uint32_t> bad = frame(f, cells, 25, 3, rng), good = frame(f, cells, 25, 0, rng);
    uint8_t ts[188 * 8];
    dvbt2_demod_t* d = dvbt2_demod_open();
    if (!d) return 2;
    dvbt2_demod_hold(d, 1);
    for (int n = 0; n < 5; n++) dvbt2_demod_push(d, bad.data(), bad.size(), ts, sizeof ts);
    check(d->st.l1_decodes == 0 && d->st.l1_fail == 0, "held: no decode, and nothing counted as failed");
    dvbt2_demod_push(d, bad.data(), bad.size() / 2, ts, sizeof ts);
    dvbt2_demod_hold(d, 0);
    dvbt2_demod_push(d, bad.data() + bad.size() / 2, bad.size() - bad.size() / 2, ts, sizeof ts);
    check(d->st.l1_decodes == 0, "the frame that was under way is passed over as well");
    dvbt2_demod_push(d, good.data(), good.size(), ts, sizeof ts);
    check(d->st.l1_ok == 1 && d->st.l1_fail == 0 && d->st.locked, "the next one gives the mode");
    dvbt2_demod_hold(d, 1);
    dvbt2_demod_push(d, good.data(), good.size(), ts, sizeof ts);
    check(d->st.l1_ok == 2, "with a mode there is no hold");
    dvbt2_demod_close(d);
    // a frame larger than any real one is refused before its tables are built; the largest real one opens
    {
        dvbt2_cfg_t big = c;
        int err = 0, found = 0;
        for (int pp : {7, 5, 4, 3, 2, 1}) {
            static dvbt2_frame_t bf;
            big.pp = pp;
            big.data_symbols = DVBT2_PN_CHIPS - DVBT2_N_P2;
            if (dvbt2_frame_init(&bf, &big) != 0 || bf.frame_cells <= 2000000) continue;
            found = 1;
            err = 0;
            dvbt2_rx_t* rx = dvbt2_rx_open(&big, &err);
            check(rx == nullptr && err == -2, "a frame of more than 2 million cells is refused");
            if (rx) dvbt2_rx_close(rx);
            rx = dvbt2_rx_open_blocks(&big, &err);
            check(rx == nullptr && err == -2, "and so is it for the hardware back end");
            if (rx) dvbt2_rx_close(rx);
            break;
        }
        check(found, "a mode with more than 2 million cells exists to test with");
        big = c;
        big.data_symbols = 1000;                 // about 250 ms at 8 MHz, the longest frame of the standard
        static dvbt2_frame_t rf;
        if (dvbt2_frame_init(&rf, &big) == 0) {
            dvbt2_rx_t* rx = dvbt2_rx_open(&big, &err);
            check(rx != nullptr && rf.frame_cells < 2000000, "a frame of the longest real length opens");
            if (rx) dvbt2_rx_close(rx);
        }
    }
    printf(fails ? "%d FAILED\n" : "ALL PASS\n", fails);
    return fails != 0;
}
