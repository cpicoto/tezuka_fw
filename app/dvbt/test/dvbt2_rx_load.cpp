// The software DVB-T2 receiver (dvbt2_demod.h) under load, without FPGA, RF or recordings
// (issue 60: receivers lost frames while every frame that was decoded was good).
//
//   dvbt2_rx_load [--bw MHz] [--mode M R] [--snr dB] [--frames N] [--speed X] [--threads N]
//                 [--queue N] [--lose N] [--max-lost N] [--hit N] [--ti 0|1]
//
// Makes the words of the FPGA front end for a signal of its own (dvbt2_tx.h, pilots, noise, a
// drifting FFT window), then
//   1. gives them to the demodulator as fast as it takes them and prints how much faster than
//      the signal that is, and
//   2. plays them at X times the speed of the signal (default 1) through a model of the receive
//      DMA: 8 blocks of 48 records; a block that finds no free place is lost, as in hardware.
// --queue N: frames that wait for the decoder while the next ones are received
//      (dvbt2_demod_set_async), 0 = decode in the thread that reads the DMA.
// --lose N: in part 2 every Nth block loses 700 words from its middle: the reception after that.
// --hit N: in part 2 every Nth frame is noise (a burst of interference): the frames after it must not be
//      lost while the decoder tries to repair it.
// Exit code 0 when every transport stream byte given out is right, no block failed, and at most
// --max-lost frames (default 0) were lost.
// To see a board's load on a PC: X = the PC's speed over the board's, on two processors
// (taskset -c 0,2).
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "dvbt2_demod.h"
#include "dvbt2_mod.h"

typedef std::chrono::steady_clock Clock;
static double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

static const size_t BLK = (size_t)DVBT2_RXWORD_RECORD * 48;
static const int NBLK = 8;

struct Sink { // the transport stream given out, packet by packet: a counter in each packet
    long packets = 0, wrong = 0, gaps = 0;
    long last = -1;
    void take(const uint8_t* p, size_t n, long period) {
        for (size_t o = 0; o < n; o += 188) {
            const uint8_t* q = p + o;
            long id = (long)q[4] << 16 | (long)q[5] << 8 | q[6];
            uint8_t x = (uint8_t)(id * 31 + 7);
            bool ok = q[0] == 0x47 && id < period;
            for (int i = 7; i < 188 && ok; i++) ok = q[i] == (uint8_t)(x + i);
            packets++;
            if (!ok) { wrong++; last = -1; continue; }
            if (last >= 0 && id != (last + 1) % period) gaps++;
            last = id;
        }
    }
};

int main(int argc, char** argv) {
    double bw = 1.7, snr = 25, speed = 1;
    int mod = 0, cod = 2, frames = 100, threads = 2, queue = 4, lose = 0, max_lost = 0, hit = 0, ti = 0, fail = 0;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) exit(2); return atof(argv[++i]); };
        if (a == "--bw") bw = val();
        else if (a == "--mode") { mod = (int)val(); cod = (int)val(); }
        else if (a == "--snr") snr = val();
        else if (a == "--frames") frames = (int)val();
        else if (a == "--speed") speed = val();
        else if (a == "--threads") threads = (int)val();
        else if (a == "--queue") queue = (int)val();
        else if (a == "--lose") lose = (int)val();
        else if (a == "--ti") ti = (int)val();
        else if (a == "--hit") hit = (int)val();
        else if (a == "--max-lost") max_lost = (int)val();
        else { fprintf(stderr, "see the head of test/dvbt2_rx_load.cpp for the options\n"); return 2; }
    }
    dvbt2_cfg_t c;
    int err = 0;
    if (dvbt2_mod_default_cfg(&c, mod, cod, 0, 0, bw, 0)) return 2;
    dvbt2_mod_set_ti(&c, ti);
    dvbt2_tx_t* tx = dvbt2_tx_open(&c, &err);
    static dvbt2_frame_t f;
    if (!tx || dvbt2_frame_init(&f, &c)) return 2;
    const double frame_s = (double)dvbt2_mod_cfg_frame_samples(&c) / dvbt2_mod_fs_hz(bw);

    // the signal: LOOP frames, played round and round; the stream in them is whole packets and the
    // frame index runs on over the joint because LOOP is a multiple of the superframe
    const int fb = dvbt2_mod_cfg_frame_bytes(&c), LOOP = 188; // frames that hold whole packets, whatever the mode
    const long period = (long)fb * LOOP / 188;
    const size_t fw = (size_t)f.symbols * DVBT2_RXWORD_RECORD;
    if ((long)fb * LOOP % 188) { fprintf(stderr, "the loop does not hold whole packets\n"); return 2; }
    std::vector<uint8_t> ts((size_t)fb * LOOP + 188);
    for (long p = 0; p <= period; p++) {
        uint8_t* q = &ts[(size_t)p * 188];
        long id = p % period;
        if ((size_t)(p + 1) * 188 > ts.size()) break;
        q[0] = 0x47; q[1] = 1; q[2] = 0; q[3] = 0x10;
        q[4] = (uint8_t)(id >> 16); q[5] = (uint8_t)(id >> 8); q[6] = (uint8_t)id;
        for (int i = 7; i < 188; i++) q[i] = (uint8_t)(id * 31 + 7 + i);
    }
    std::vector<uint32_t> words(fw * LOOP);
    {
        std::vector<dvbt2_cf> cells((size_t)f.frame_cells), car(DVBT2_K_TOTAL);
        std::vector<float> noise(1 << 16);
        std::mt19937 rng(7);
        std::normal_distribution<float> g(0.f, (float)std::sqrt(0.5 * std::pow(10.0, -snr / 10.0)));
        for (auto& v : noise) v = g(rng);
        for (int n = 0; n < LOOP; n++) {
            size_t at = 0, r = rng();
            dvbt2_tx_frame(tx, &ts[(size_t)fb * n], cells.data());
            for (int s = 0; s < f.symbols; s++) {
                uint32_t* w = &words[fw * n + (size_t)s * DVBT2_RXWORD_RECORD];
                const double theta = 2e-5 * s, cpe = 0.4 + 0.003 * s; // window drift and common phase
                at += (size_t)dvbt2_symbol_carriers(&f, s, &cells[at], car.data());
                w[0] = (DVBT2_RXWORD_MAGIC << 20) | (s < DVBT2_N_P2 ? 1u << 16 : 0u) |
                       (uint32_t)(s < DVBT2_N_P2 ? s + 1 : 8) << 12 | (uint32_t)s;
                for (int k = 0; k < DVBT2_K_TOTAL; k++) {
                    double p = cpe + theta * (k - 852), re = car[k].re + noise[r++ & 0xffff], im = car[k].im + noise[r++ & 0xffff];
                    long i = std::lround(700 * (re * std::cos(p) - im * std::sin(p))), q = std::lround(700 * (re * std::sin(p) + im * std::cos(p)));
                    i = i > 2047 ? 2047 : i < -2048 ? -2048 : i;
                    q = q > 2047 ? 2047 : q < -2048 ? -2048 : q;
                    w[1 + k] = ((uint32_t)i & 0xfffu) | ((uint32_t)q & 0xfffu) << 12 | (uint32_t)(40 + (k >> 7)) << 24;
                }
            }
        }
    }
    printf("%g MHz, %d data symbols, %d FEC blocks, modulation %d rate %d, %.0f dB: frame %.1f ms, %d threads, queue %d\n", bw,
           c.data_symbols, c.fec_blocks, mod, cod, snr, frame_s * 1e3, threads, queue);
    static uint8_t out[188 * 256];
    for (int part = 1; part <= 2; part++) {
        dvbt2_demod_t* d = dvbt2_demod_open();
        const dvbt2_demod_status_t* s = dvbt2_demod_status(d);
        dvbt2_demod_set_threads(d, threads);
        dvbt2_demod_set_async(d, queue, part == 1); // part 1 waits for the decoder, part 2 drops
        Sink sink;
        const size_t total = fw * (size_t)frames, loop = words.size();
        auto push = [&](const uint32_t* w, size_t n) {
            size_t got;
            do {
                got = dvbt2_demod_push(d, w, n, out, sizeof out);
                sink.take(out, got, period);
                n = 0;
            } while (got == sizeof out);
        };
        long lost = 0, sent = 0;
        auto t0 = Clock::now();
        if (part == 1) {
            for (size_t o = 0; o < total;) {
                size_t n = std::min(std::min(BLK, loop - o % loop), total - o);
                push(&words[o % loop], n);
                o += n;
            }
        } else {
            // the DMA: a block is filled in its own time whether or not somebody waits for it
            std::vector<std::vector<uint32_t>> buf((size_t)NBLK, std::vector<uint32_t>(BLK));
            std::vector<size_t> len((size_t)NBLK);
            std::mutex mu;
            std::condition_variable cv;
            long wr = 0, rd = 0;
            bool end = false;
            std::thread dma([&]() {
                const double blk_s = frame_s / (double)fw * (double)BLK / speed;
                for (size_t o = 0; o < total; o += BLK, sent++) {
                    std::this_thread::sleep_until(t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(blk_s * (double)(sent + 1))));
                    std::unique_lock<std::mutex> lk(mu);
                    if (wr - rd >= NBLK) { lost++; continue; }
                    lk.unlock();
                    size_t n = std::min(BLK, total - o), m = 0;
                    std::vector<uint32_t>& b = buf[(size_t)(wr % NBLK)];
                    const bool hole = lose && sent % lose == lose - 1;
                    for (size_t i = 0; i < n; i++) {
                        if (hole && i >= BLK / 2 && i < BLK / 2 + 700) continue;
                        uint32_t w = words[(o + i) % loop];
                        const size_t at = (o + i) % fw;
                        if (hit && (o + i) / fw % (size_t)hit == (size_t)hit - 1 && at >= 8 * (size_t)DVBT2_RXWORD_RECORD && at % DVBT2_RXWORD_RECORD)
                            w ^= (uint32_t)((o + i) * 2654435761u >> 7) & 0xffffffu;
                        b[m++] = w;
                    }
                    len[(size_t)(wr % NBLK)] = m;
                    lk.lock();
                    wr++;
                    cv.notify_one();
                }
                std::lock_guard<std::mutex> lk(mu);
                end = true;
                cv.notify_one();
            });
            for (;;) {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return wr > rd || end; });
                if (wr == rd) break;
                lk.unlock();
                push(buf[(size_t)(rd % NBLK)].data(), len[(size_t)(rd % NBLK)]);
                lk.lock();
                rd++;
            }
            dma.join();
        }
        dvbt2_demod_finish(d);
        push(nullptr, 0);
        double t = since(t0);
        long missing = (long)frames - (long)s->frames;
        if (part == 1) printf("  as fast as it goes: %.1f times the speed of the signal\n", frames * frame_s / t);
        else printf("  at %g times the speed, %d DMA blocks%s: %ld blocks lost\n", speed, NBLK, lose ? ", words missing now and then" : "", lost);
        printf("    %d frames sent, %u decoded (%.0f %%), %u broken, %u skipped, %u resyncs, %llu of %llu FEC blocks bad, L1 decoded %u times for %u frames\n",
               frames, s->frames, 100.0 * s->frames / frames, s->frames_broken, s->frames_skipped, s->resyncs,
               (unsigned long long)s->bad_blocks, (unsigned long long)s->blocks, s->l1_decodes, s->l1_ok);
        printf("    %ld packets given out, %ld wrong, %ld gaps, MER %.1f dB\n", sink.packets, sink.wrong, sink.gaps, s->mer_db);
        const bool hits = part == 2 && hit;
        if ((s->bad_blocks && !hits) || sink.packets == 0) { printf("FAIL  blocks not decoded\n"); fail = 1; }
        if (!hits && sink.wrong > (long)s->frames_broken + (long)s->frames_skipped + lost) { printf("FAIL  wrong packets\n"); fail = 1; }
        if (missing > (part == 1 ? 0 : max_lost)) { printf("FAIL  %ld frames lost\n", missing); fail = 1; }
        dvbt2_demod_close(d);
    }
    dvbt2_tx_close(tx);
    printf("dvbt2_rx_load: %s\n", fail ? "FAILED" : "passed");
    return fail;
}
