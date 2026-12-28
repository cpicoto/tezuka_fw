// Closed loop of the DVB-T2 receive front end (rtl/dvbt2_rx_core.v) and the software that finds the
// signal: dvbt2_demod.h on the DMA words, dvbt2_search.h for guard interval, whole carriers of
// offset and restarts of the core, polled every 50 ms as rx_t2_run() of dvbt_rx_daemon.c does.
//
// The FFT model counts samples and ignores TLAST, as the Xilinx xfft does: a window cut short when the
// core loses its guard interval lock shifts every window after it (issue 62). It is reset with the
// core (enable = 0), as fft_aresetn of dvbt_rx_axi.v does.
//
//   tb IQ.cf32 [--cfo carriers] [--gi START] [--snr dB] [--fs HZ] [--off N]... [--on S] [--seconds S]
//      [--start N] [--old] [--max-lock S] [--min-mer dB] [--kick S] [--no-side] [--max-gap S]
//
//   --gi       guard interval the core starts with; --start: first sample of IQ played
//   --off N    the signal goes away for N samples (noise), each time after --on seconds of signal (1)
//   --old      the search as it was before issues 61 and 62: 3.6 s for an offset, 1.8 s for a guard
//              interval, no restarts but those of a change of guard interval
//   --kick S   the core is restarted every S seconds, as for a low MER (t2_align_poll())
//   --no-side  without t2_search_side(): near half a carrier a restart can leave the offset one off
//   --max-gap  limit for the longest time between two good frames of a signal
//   --max-lock, --min-mer   limits for the exit code: seconds from the start of the signal to the first
//              good frame, every time; MER of the frames of the last half second of signal
//
// IQ is played around and around (whole T2 superframes: no seam). Build as tb_t2_rx_core.cpp.
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <string>
#include <vector>

#include "Vdvbt2_rx_core.h"
#include "verilated.h"

#include "dvbt2_demod.h"
#include "dvbt2_search.h"

typedef std::complex<double> cd;

static void fft2048(std::vector<cd>& x) {
    static std::vector<cd> tw;
    const size_t n = x.size();
    if (tw.empty()) for (size_t k = 0; k < n / 2; k++) tw.push_back(std::polar(1.0, -2.0 * M_PI * (double)k / (double)n));
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(x[i], x[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1)
        for (size_t i = 0; i < n; i += len)
            for (size_t k = 0; k < len / 2; k++) {
                cd u = x[i + k], v = x[i + k + len / 2] * tw[k * (n / len)];
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
            }
}
static int16_t sat16(double v) { return (int16_t)std::lround(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 2) { fprintf(stderr, "usage: see the source\n"); return 2; }
    double cfo = 0, snr = 25, fs = 131e6 / 71, seconds = 2, on = 1, maxLock = 1e9, minMer = -1e9, kick = 0, maxGap = 1e9;
    int gi = 0; bool old = false, side = true; size_t start = 0;
    std::vector<long> offs;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&] { if (i + 1 >= argc) exit(2); return atof(argv[++i]); };
        if (a == "--cfo") cfo = val(); else if (a == "--gi") gi = (int)val(); else if (a == "--snr") snr = val();
        else if (a == "--fs") fs = val(); else if (a == "--off") offs.push_back((long)val());
        else if (a == "--seconds") seconds = val(); else if (a == "--on") on = val(); else if (a == "--start") start = (size_t)val();
        else if (a == "--kick") kick = val(); else if (a == "--max-gap") maxGap = val(); else if (a == "--no-side") side = false;
        else if (a == "--old") old = true; else if (a == "--max-lock") maxLock = val(); else if (a == "--min-mer") minMer = val();
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    std::vector<std::complex<float>> x;
    if (FILE* fp = fopen(argv[1], "rb")) {
        fseek(fp, 0, SEEK_END); x.resize((size_t)ftell(fp) / sizeof x[0]); fseek(fp, 0, SEEK_SET);
        if (fread(x.data(), sizeof x[0], x.size(), fp) != x.size()) return 2;
        fclose(fp);
    }
    if (x.empty()) { fprintf(stderr, "cannot read %s\n", argv[1]); return 2; }
    double p = 0;
    for (auto& v : x) p += std::norm(v);
    const double scale = 400.0 / std::sqrt(p / (double)x.size()), sigma = 400.0 * std::sqrt(0.5) * std::pow(10.0, -snr / 20.0);
    std::mt19937 rng(99);
    std::normal_distribution<double> g(0.0, sigma);

    // what is on the air: signal or not, in samples
    std::vector<std::pair<long, bool>> plan;
    for (long o : offs) { plan.push_back({(long)(on * fs), true}); plan.push_back({o, false}); }
    plan.push_back({(long)(seconds * fs), true});

    dvbt2_demod_t* d = dvbt2_demod_open();
    const dvbt2_demod_status_t* s = dvbt2_demod_status(d);
    auto* dut = new Vdvbt2_rx_core;
    int giSel = gi, hold = 8, restarts = 0, wasLocked = 0, fail = 0, sides = 0;
    t2_search_t srch; t2_align_t al;
    memset(&srch, 0, sizeof srch); memset(&al, 0, sizeof al);
    t2_search_start(&srch, 0, 0);
    t2_align_restarted(&al, 0);
    std::vector<uint32_t> blk;
    std::vector<uint8_t> ts(188 * 4096);
    std::vector<cd> in;
    std::deque<std::pair<uint32_t, bool>> out;
    dut->enable = 1; dut->p1_thr = 256; dut->decim3_en = 0; dut->clk = 0;
    const size_t blockWords = (size_t)DVBT2_RXWORD_RECORD * 48;
    const double slow = 3.0;    // the 1.7 and 2 MHz channels use the 3x decimator
    const double loss = 1.5 * slow;
    long n = 0, nextPoll = 0;
    size_t sp = start;
    double ph = 0, tL1 = 0, tKick = kick;
    uint32_t l1Prev = 0;
    auto restart = [&] { hold = (int)(0.002 * fs); restarts++; };
    for (size_t leg = 0; leg < plan.size(); leg++) {
        const double tOn = (double)n / fs;
        const uint32_t framesOn = s->frames;
        uint32_t good = s->frames - s->frames_bad;
        double tGood = -1, merSum = 0, tLast = -1, gap = 0; int merN = 0; uint32_t fr = framesOn;
        for (long k = 0; k < plan[leg].first; k++, n++) {
            cd v(g(rng), g(rng));
            if (plan[leg].second) v += std::polar(scale, ph) * cd(x[sp].real(), x[sp].imag());
            if (++sp == x.size()) sp = 0;
            ph = std::remainder(ph + 2.0 * M_PI * cfo / 2048.0, 2.0 * M_PI);
            const bool off = hold > 0;
            if (off) { hold--; in.clear(); out.clear(); }
            dut->rst_n = !off; dut->gi_sel = (uint8_t)giSel; dut->icfo = (uint8_t)(int8_t)srch.icfo;
            dut->in_valid = 1; dut->in_i = (uint16_t)sat16(v.real()); dut->in_q = (uint16_t)sat16(v.imag());
            dut->s_axis_fft_tvalid = !out.empty();
            if (!out.empty()) { dut->s_axis_fft_tdata = out.front().first; dut->s_axis_fft_tlast = out.front().second; out.pop_front(); }
            dut->clk = 1; dut->eval();
            if (dut->m_axis_fft_tvalid && !off) {
                const uint32_t w = dut->m_axis_fft_tdata;
                in.emplace_back((double)(int16_t)(w & 0xffff), (double)(int16_t)(w >> 16));
                if (in.size() == 2048) {    // by count, not by TLAST
                    fft2048(in);
                    for (int b = 0; b < 2048; b++)
                        out.push_back({((uint32_t)(uint16_t)sat16(in[(size_t)b].imag() / 32) << 16) | (uint16_t)sat16(in[(size_t)b].real() / 32), b == 2047});
                    in.clear();
                }
            }
            if (dut->out_valid && !off) blk.push_back(((uint32_t)dut->out_q << 16) | dut->out_i);
            dut->clk = 0; dut->eval();
            if (blk.size() == blockWords) { dvbt2_demod_push(d, blk.data(), blk.size(), ts.data(), ts.size()); blk.clear(); }
            if (n < nextPoll) continue;
            // ---- every 50 ms, as rx_t2_run() ----
            nextPoll = n + (long)(0.05 * fs);
            const double now = (double)n / fs;
            if (s->l1_ok != l1Prev) { l1Prev = s->l1_ok; tL1 = now; }
            if (s->frames - s->frames_bad != good) { good = s->frames - s->frames_bad; t2_search_good(&srch); if (tGood < 0) tGood = now;
                if (tLast >= 0 && now - tLast > gap) gap = now - tLast;
                tLast = now;
                if (side && s->locked && dut->gi_locked && now - al.t0 >= 1.0) t2_search_total(&srch, (double)(int32_t)dut->cfo_phase_inc / 2097152.0); }
            if (s->frames != fr) { fr = s->frames; if ((double)(plan[leg].first - k) < 0.5 * fs) { merSum += s->mer_db; merN++; } }
            if (wasLocked && !s->locked) t2_search_start(&srch, s->l1_fail, now);
            if (s->locked && !wasLocked) t2_search_locked(&srch, s->l1_ok, s->l1_fail);
            else if (s->locked) t2_search_confirm(&srch, s->l1_ok, s->l1_fail);
            wasLocked = s->locked;
            if (s->locked && now - tL1 >= loss) { dvbt2_demod_unlock(d); wasLocked = 0; t2_search_start(&srch, s->l1_fail, now); }
            if (side && dut->gi_locked && now - al.t0 >= 0.04 && t2_search_side(&srch, (double)(int32_t)dut->cfo_phase_inc / 2097152.0)) {
                sides++;
                t2_search_try(&srch, s->l1_fail, now);
            }
            if (kick > 0 && now >= tKick) {
                tKick += kick;
                restart(); t2_align_restarted(&al, now); t2_search_try(&srch, s->l1_fail, now);
            } else if (old) {
                int step = 0;
                if (s->locked) srch.t0 = now;
                else if (!dut->gi_locked && now - srch.t0 >= 0.6 * slow) step = 2;
                else if (dut->gi_locked && now - srch.t0 >= 1.2 * slow) {
                    step = 1;
                    if (++srch.step > 16) { srch.step = 0; step = 2; }
                    srch.icfo = (srch.step & 1) ? (srch.step + 1) / 2 : -(srch.step / 2);
                }
                if (step) srch.t0 = now;
                if (step == 2) { giSel = (giSel + 1) & 3; restart(); }
            } else if (t2_align_poll(&al, dut->gi_locked, s->locked, s->frames_broken, s->mer_db, now)) {
                restart(); t2_align_restarted(&al, now); t2_search_try(&srch, s->l1_fail, now);
            } else if (s->locked) t2_search_try(&srch, s->l1_fail, now);
            else {
                const int todo = t2_search_poll(&srch, dut->gi_locked, s->l1_fail, 8, slow, now);
                if (todo == T2_SEARCH_GI) giSel = (giSel + 1) & 3;
                if (todo == T2_SEARCH_GI || todo == T2_SEARCH_AGAIN) { restart(); t2_align_restarted(&al, now); }
            }
        }
        if (!plan[leg].second) continue;
        if (tLast >= 0 && (double)n / fs - tLast > gap) gap = (double)n / fs - tLast;
        const double mer = merN ? merSum / merN : -99.0;
        printf("signal %zu: first good frame after %.2f s, %u frames, MER at the end %.1f dB, offset %d, %d restarts so far, longest gap %.2f s, %d times from the other side\n",
               leg / 2 + 1, tGood < 0 ? -1.0 : tGood - tOn, s->frames - framesOn, mer, srch.icfo, restarts, gap, sides);
        if (tGood < 0 || tGood - tOn > maxLock || mer < minMer || gap > maxGap) fail = 1;
    }
    printf("VERDICT: %s\n", fail ? "FAIL" : "PASS");
    dvbt2_demod_close(d);
    dut->final();
    delete dut;
    return fail;
}
