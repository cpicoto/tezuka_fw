// DVB-T2 throughput on this processor: the transmit chain of the daemon and the software
// receive back end, one thread each, no FPGA and no RF involved. Meant to be run on the board
// (issue 5, phase T0: does the Zynq keep up?), but it runs anywhere.
//
//   dvbt2_bench [--bw MHz] [--gi 0..3] [--frame-ms N] [--frames N] [--margin dB] [--mode M R] [--threads N] [--ti 0|1]
//
// For each mode (all 24 constellation and code rate pairs, or the one given with --mode, M 0..3
// = QPSK..256-QAM, R 0..5 = 1/2..5/6) at the bandwidth given (default 6 MHz):
//   tx   time to turn the transport stream of one T2 frame into DMA words (dvbt2_mod.h), as a
//        share of the frame's duration. Above 100 % the transmitter cannot keep up on one core.
//   rx   time to decode the frame's cells (dvbt2_rx_put and dvbt2_rx_decode: de-interleavers, soft de-mapper, LDPC,
//        BCH) with white noise `--margin` dB (default 2) above the mode's threshold, same share;
//        mean LDPC iterations, and the blocks that did not decode.
// The receive figure leaves out what the FPGA front end will do (FFT, equalizer).
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "dvbt2_mod.h"
#include "dvbt2_rx.h"

static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

int main(int argc, char** argv) {
    double bw = 6.0, frame_ms = 0.0, margin = 2.0;
    int ti = 0, gi = 0, frames = 4, one_mod = -1, one_cod = -1, threads = 1;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return atof(argv[++i]); };
        if (a == "--bw") bw = val();
        else if (a == "--gi") gi = (int)val();
        else if (a == "--frame-ms") frame_ms = val();
        else if (a == "--frames") frames = (int)val();
        else if (a == "--ti") ti = (int)val();
        else if (a == "--threads") threads = (int)val();
        else if (a == "--margin") margin = val();
        else if (a == "--mode") { one_mod = (int)val(); one_cod = (int)val(); }
        else { fprintf(stderr, "usage: dvbt2_bench [--bw MHz] [--gi 0..3] [--frame-ms N] [--frames N] [--margin dB] [--mode M R] [--threads N] [--ti 0|1]\n"); return 2; }
    }
    // SNR in dB at which each mode decodes on a flat channel (EN 302 755 table, 16200-bit frames, rounded up; 1/3 and 2/5, T2-Lite: approximate)
    static const double thr[4][8] = {{1.0, 2.2, 3.1, 4.1, 4.7, 5.2, -1.0, 0.1}, {6.0, 7.6, 8.9, 10.0, 10.8, 11.3, 3.6, 4.8},
                                     {9.9, 12.0, 13.5, 15.1, 16.1, 16.7, 7.0, 8.4}, {13.2, 16.1, 17.8, 20.0, 21.3, 22.0, 10.0, 11.7}};
    static const char* mods[4] = {"QPSK", "16-QAM", "64-QAM", "256-QAM"};
    static const char* rates[8] = {"1/2", "3/5", "2/3", "3/4", "4/5", "5/6", "1/3", "2/5"};
    printf("dvbt2_bench: %.3g MHz, guard 1/%d, %d frames per mode, noise %.1f dB above threshold\n", bw, 32 >> gi, frames, margin);
    printf("%-12s %6s %7s %9s | %8s %7s | %8s %7s %6s %5s\n", "mode", "blocks", "frame", "TS", "tx", "tx", "rx", "rx", "LDPC", "bad");
    printf("%-12s %6s %7s %9s | %8s %7s | %8s %7s %6s %5s\n", "", "", "ms", "kbit/s", "ms", "share", "ms", "share", "iter", "");
    std::mt19937 rng(99);
    int worst_tx = 0, worst_rx = 0;
    for (int mod = 0; mod < 4; mod++)
        for (int cod = 0; cod < 8; cod++) {
            if (one_mod >= 0 && (mod != one_mod || cod != one_cod)) continue;
            dvbt2_cfg_t c;
            if (dvbt2_mod_default_cfg(&c, mod, cod, gi, 0, bw, frame_ms)) { printf("%s %s: no valid frame\n", mods[mod], rates[cod]); continue; }
            dvbt2_mod_set_ti(&c, ti);
            static Dvbt2Mod m;
            int err = 0;
            if (dvbt2_mod_open(&m, &c)) { printf("%s %s: modulator did not open\n", mods[mod], rates[cod]); continue; }
            dvbt2_tx_t* tx = dvbt2_tx_open(&c, &err);
            dvbt2_rx_t* rx = dvbt2_rx_open(&c, &err);
            if (rx && threads > 1) dvbt2_rx_set_threads(rx, threads);
            if (!tx || !rx) { printf("%s %s: chain did not open (%d)\n", mods[mod], rates[cod], err); return 1; }
            const double frame_s = (double)dvbt2_mod_cfg_frame_samples(&c) / dvbt2_mod_fs_hz(bw);
            const int fb = m.frame_bytes, fc = m.f->frame_cells;
            std::vector<uint8_t> ts((size_t)fb + 188), out((size_t)fb);
            for (size_t i = 0; i < ts.size(); i++) ts[i] = (i % 188) ? (uint8_t)rng() : 0x47;
            std::vector<dvbt2_cf> cells((size_t)fc), noisy((size_t)fc);
            std::vector<uint32_t> words((size_t)fc), plp((size_t)dvbt2_rx_plp_cells(rx));
            // transmit: packets in, words out, as the daemon does
            uint8_t pkt[188];
            for (int i = 0; i < 188; i++) pkt[i] = i ? (uint8_t)rng() : 0x47;
            if (threads > 1) dvbt2_tx_set_threads(m.tx, threads);
            double t0 = now();
            for (uint64_t f0 = m.frames; m.frames < f0 + (uint64_t)frames;)
                if (dvbt2_mod_feed_ts(&m, pkt)) m.avail = 0;
            double tx_ms = (now() - t0) / frames * 1e3;
            // receive: the cells of a frame with noise
            double snr = thr[mod][cod] + margin, n0 = 0.5 * std::pow(10.0, -snr / 10.0), rx_s = 0;
            std::normal_distribution<float> g(0.f, (float)std::sqrt(n0));
            long it = 0, bad = 0, blocks = 0;
            for (int f = 0; f < frames; f++) {
                dvbt2_tx_frame(tx, ts.data(), cells.data());
                for (int i = 0; i < fc; i++) { noisy[(size_t)i].re = cells[(size_t)i].re + g(rng); noisy[(size_t)i].im = cells[(size_t)i].im + g(rng); }
                dvbt2_rx_stats_t st;
                for (int i = 0; i < fc; i++) words[(size_t)i] = dvbt2_rx_cell(noisy[(size_t)i]);
                double t1 = now();
                for (int l = 0, first = 0; l < m.f->symbols; l++) {
                    const int n = dvbt2_symbol_size(m.f, l);
                    dvbt2_rx_put(rx, l, first, n, nullptr, &words[(size_t)first], plp.data());
                    first += n;
                }
                dvbt2_rx_decode(rx, plp.data(), (float)n0, out.data(), &st);
                rx_s += now() - t1;
                it += st.ldpc_iterations; bad += st.bad_blocks; blocks += st.blocks;
            }
            double rx_ms = rx_s / frames * 1e3, txp = 100.0 * tx_ms / (frame_s * 1e3), rxp = 100.0 * rx_ms / (frame_s * 1e3);
            char name[24];
            snprintf(name, sizeof name, "%s %s", mods[mod], rates[cod]);
            printf("%-12s %6d %7.1f %9.1f | %8.2f %6.0f%% | %8.2f %6.0f%% %6.1f %5ld%s\n", name, c.fec_blocks, frame_s * 1e3,
                   dvbt2_mod_ts_bps(&c, bw) / 1e3, tx_ms, txp, rx_ms, rxp, blocks ? (double)it / blocks : 0.0, bad,
                   dvbt2_tx_fast(tx) ? "" : "  (slow encoders!)");
            if (txp > worst_tx) worst_tx = (int)txp;
            if (rxp > worst_rx) worst_rx = (int)rxp;
            dvbt2_mod_close(&m);
            dvbt2_tx_close(tx);
            dvbt2_rx_close(rx);
        }
    printf("largest share of real time on one core: transmit %d %%, receive back end %d %%\n", worst_tx, worst_rx);
    return 0;
}
