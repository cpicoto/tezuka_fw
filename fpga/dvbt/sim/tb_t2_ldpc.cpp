// Bench of the DVB-T2 16k LDPC decoder rtl/dvbt2_ldpc_dec.v (docs/t2_ldpc_decoder.md).
//
//   tb rtl <rtl directory> [frames per rate] [seed]
//       For each of the six code rates: random codewords (software encoder), BPSK, white noise
//       near the decoding threshold, quantised to 6-bit LLRs, through the RTL (with pauses on
//       the input and on the output for part of the frames, and iteration limits 1 to 30) and
//       through the integer model t2_ldpc_model.h. The decoded bytes, the iteration count and
//       the parity flag must be identical; every frame the model reports as decoded is also
//       checked against the software library's own parity-check matrix. The rate changes from
//       frame to frame, frames are fed back to back. Prints the clocks of a frame.
//   tb fer [frames per point] [iterations] [target mean |LLR|] [P]
//       Frame error rate of the integer model against the software floating-point decoder
//       (LdpcCode::decodeFast, 50 iterations, its stall test off) on the same noise, and the loss in dB at a frame
//       error rate of 1e-2. No RTL (the RTL is bit-exact with the model, see above).
//   tb model <P>
//       The model alone for another number of lanes (clean and noisy frames decode).
//
// Build (run_t2_ldpc.sh): verilator --cc --exe --build ... --top-module dvbt2_ldpc_dec, with
// app/zynqrx/src/{ldpc,t2fec,t2fec_tables}.cpp; -DT2_LDPC_NO_RTL builds the fer and model parts alone.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "t2_ldpc_model.h"

#ifndef T2_LDPC_NO_RTL
#include "Vdvbt2_ldpc_dec.h"
#include "verilated.h"
#endif

static const char* kRate[6] = {"1/2", "3/5", "2/3", "3/4", "4/5", "5/6"};
// Es/N0 (dB, BPSK) where the frame error rate is about 1e-2, for each rate (rate 1/2: of the model, the float decoder needs 0.5 dB more)
static const double kThr[6] = {-1.9, -0.75, 0.15, 1.05, 1.65, 2.2};

static const dect2::LdpcCode& codeOf(int rate) {
    dect2::PlpFec f;
    f.shortFrame = true; f.rate = rate; f.mod = 0;
    return dect2::ldpcFor(f);
}

struct Channel {
    std::mt19937 rng;
    explicit Channel(unsigned seed) : rng(seed) {}
    // a random codeword through BPSK and white noise: float LLRs (2 y / sigma^2) and the 6-bit ones (mean magnitude `target`)
    void frame(const dect2::LdpcCode& c, double esn0, double target, std::vector<uint8_t>& bits, std::vector<float>& llr, std::vector<int8_t>& q) {
        const int n = c.n();
        bits.assign((size_t)n, 0);
        for (int i = 0; i < c.k(); i++) bits[(size_t)i] = (uint8_t)(rng() & 1);
        c.encode(bits);
        const double sigma = std::sqrt(0.5 / std::pow(10.0, esn0 / 10.0));
        std::normal_distribution<double> g(0.0, sigma);
        llr.resize((size_t)n);
        double sum = 0;
        for (int i = 0; i < n; i++) {
            const double y = (bits[(size_t)i] ? -1.0 : 1.0) + g(rng);
            llr[(size_t)i] = (float)(2.0 * y / (sigma * sigma));
            sum += std::fabs(llr[(size_t)i]);
        }
        const double scale = target * n / sum;
        q.resize((size_t)n);
        for (int i = 0; i < n; i++) {
            const long v = lround(llr[(size_t)i] * scale);
            q[(size_t)i] = (int8_t)(v > 31 ? 31 : (v < -31 ? -31 : v));
        }
    }
};

static bool parityOk(const dect2::LdpcCode& c, const std::vector<uint8_t>& hard) {
    const auto& st = c.chkStart();
    const auto& var = c.chkVar();
    for (size_t j = 0; j + 1 < st.size(); j++) {
        int p = 0;
        for (int e = st[j]; e < st[j + 1]; e++) p ^= hard[(size_t)var[(size_t)e]];
        if (p) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------- model alone
static int runModel(int P) {
    int bad = 0;
    Channel ch(7);
    for (int r = 0; r < 6; r++) {
        const dect2::LdpcCode& c = codeOf(r);
        t2ldpc::Code k = t2ldpc::build(r, P);
        t2ldpc::Model m(k);
        std::vector<uint8_t> bits, hard; std::vector<float> llr; std::vector<int8_t> q;
        int okClean = 0, okNoisy = 0, itSum = 0;
        for (int f = 0; f < 20; f++) {
            const bool clean = f < 2;
            ch.frame(c, clean ? 20.0 : kThr[r] + 0.3, 12.0, bits, llr, q);
            int it = 0;
            const bool ok = m.decode(q.data(), 30, hard, &it);
            const bool same = ok && std::equal(bits.begin(), bits.end(), hard.begin());
            if (ok && !parityOk(c, hard)) { printf("model P=%d rate %s: parity flag wrong\n", P, kRate[r]); bad++; }
            if (clean) { okClean += same && it == 1; } else { okNoisy += same; itSum += it; }
        }
        printf("model P=%d rate %s: clean %d/2 in one iteration, noisy (0.3 dB over the 1e-2 point) %d/18, mean %.1f iterations\n", P, kRate[r], okClean, okNoisy, itSum / 18.0);
        if (okClean != 2 || okNoisy < 17) bad++;
    }
    return bad;
}

// ---------------------------------------------------------------------------------------- frame error rate
static double crossing(const std::vector<double>& x, const std::vector<double>& fer, double target) {
    for (size_t i = 1; i < x.size(); i++)
        if (fer[i - 1] > target && fer[i] <= target) {
            const double a = std::log(fer[i - 1]), b = std::log(fer[i] > 0 ? fer[i] : target / 10), t = std::log(target);
            return x[i - 1] + (x[i] - x[i - 1]) * (a - t) / (a - b);
        }
    return NAN;
}

static int runFer(int frames, int iters, double target, int P) {
    // the software decoder gives up on frames that converge slowly (its stall test, there to keep a
    // Cortex-A9 from spending a second on a hopeless frame); as a reference it runs all its iterations
    setenv("DECT2_LDPC_STALL", "0", 1);
    printf("frame error rate, %d frames per point, model %d iterations (P = %d, mean |LLR| %.0f) against float decodeFast 50 iterations (stall test off)\n", frames, iters, P, target);
    double loss[6];
    std::string text[6];
    std::vector<std::thread> th;
    for (int r = 0; r < 6; r++) th.emplace_back([&, r] {
        const dect2::LdpcCode& c = codeOf(r);
        t2ldpc::Code k = t2ldpc::build(r, P);
        t2ldpc::Model m(k);
        Channel ch(1000u + (unsigned)r);
        std::vector<uint8_t> bits, hard; std::vector<float> llr; std::vector<int8_t> q;
        std::vector<double> xs, fm, ff;
        double itAt = 0;
        char line[256];
        for (int step = 0; step < 40; step++) {
            const double esn0 = kThr[r] - 0.4 + 0.1 * step;
            int em = 0, ef = 0; long its = 0;
            for (int f = 0; f < frames; f++) {
                ch.frame(c, esn0, target, bits, llr, q);
                int it = 0;
                bool ok = m.decode(q.data(), iters, hard, &it);
                its += it;
                if (!ok || !std::equal(bits.begin(), bits.begin() + c.k(), hard.begin())) em++;
                ok = c.decodeFast(llr, 50, hard, &it);
                if (!ok || !std::equal(bits.begin(), bits.begin() + c.k(), hard.begin())) ef++;
            }
            xs.push_back(esn0); fm.push_back((double)em / frames); ff.push_back((double)ef / frames);
            snprintf(line, sizeof line, "  rate %s Es/N0 %5.2f dB: model %.4f  float %.4f  (model mean %.1f iterations)\n", kRate[r], esn0, fm.back(), ff.back(), (double)its / frames);
            text[r] += line;
            if (fm.back() <= 0.01 && itAt == 0) itAt = (double)its / frames;
            if (em * 300 <= frames && ef * 300 <= frames) break;
        }
        const double cm = crossing(xs, fm, 0.01), cf = crossing(xs, ff, 0.01);
        snprintf(line, sizeof line, "rate %s: frame error rate 1e-2 at Es/N0 %.2f dB (model), %.2f dB (float); loss %.2f dB; %.1f iterations on average there\n", kRate[r], cm, cf, cm - cf, itAt);
        text[r] += line;
        loss[r] = cm - cf;
    });
    for (auto& t : th) t.join();
    int bad = 0;
    double worst = -9;
    for (int r = 0; r < 6; r++) {
        fputs(text[r].c_str(), stdout);
        if (!(loss[r] < 0.3)) bad++;
        if (loss[r] > worst) worst = loss[r];
    }
    printf("largest loss %.2f dB\n", worst);
    return bad;
}

// ---------------------------------------------------------------------------------------- RTL against the model
#ifndef T2_LDPC_NO_RTL
static int runRtl(const char* rtlDir, int framesPerRate, unsigned seed) {
    if (chdir(rtlDir)) { fprintf(stderr, "cannot enter %s\n", rtlDir); return 1; }   // the RTL reads dvbt2_ldpc_rom.mem from there
    auto top = std::make_unique<Vdvbt2_ldpc_dec>();
    std::vector<t2ldpc::Code> codes;
    for (int r = 0; r < 6; r++) codes.push_back(t2ldpc::build(r, 40));
    std::vector<std::unique_ptr<t2ldpc::Model>> models;
    for (int r = 0; r < 6; r++) models.push_back(std::make_unique<t2ldpc::Model>(codes[(size_t)r]));
    Channel ch(seed);
    std::mt19937 rng(seed * 31u + 5u);

    struct Frame { int rate, maxIter; bool gaps; std::vector<int8_t> q; std::vector<uint8_t> bytes; bool ok; int iters; };
    std::vector<Frame> frames;
    std::vector<uint8_t> bits, hard; std::vector<float> llr;
    int bad = 0, decoded = 0, failed = 0;
    for (int f = 0; f < framesPerRate * 6; f++) {
        Frame fr;
        fr.rate = (f * 5 + f / 6) % 6;                      // every rate, changing from frame to frame
        const int kind = f / 6;
        const dect2::LdpcCode& c = codeOf(fr.rate);
        double esn0 = kThr[fr.rate] - 0.1 + 0.1 * (double)(rng() % 6);
        fr.maxIter = 20;
        if (kind == 0) { esn0 = 20; fr.maxIter = 30; }       // clean: one iteration
        if (kind == 1) { esn0 = kThr[fr.rate] - 2.5; fr.maxIter = 6; }   // hopeless: runs to the limit
        if (kind == 2) fr.maxIter = 1;
        if (kind == 3) fr.maxIter = 30;
        fr.gaps = (kind % 3) == 1;
        ch.frame(c, esn0, 12.0, bits, llr, fr.q);
        if (kind == 4) for (auto& v : fr.q) if ((rng() & 15) == 0) v = (rng() & 1) ? -32 : 31;   // the extreme input values
        fr.ok = models[(size_t)fr.rate]->decode(fr.q.data(), fr.maxIter, hard, &fr.iters);
        if (fr.ok && !parityOk(c, hard)) { printf("frame %d: the model reports parity passed on a word that is not a codeword\n", f); bad++; }
        (fr.ok ? decoded : failed)++;
        fr.bytes.assign((size_t)c.k() / 8, 0);
        for (int i = 0; i < c.k(); i++) fr.bytes[(size_t)i / 8] |= (uint8_t)(hard[(size_t)i] << (7 - i % 8));
        frames.push_back(std::move(fr));
    }

    // drive: set the inputs, settle, look at the handshakes of the coming clock edge, clock
    size_t inF = 0, inI = 0, outF = 0, outI = 0, stF = 0;
    long clk = 0, lastActivity = 0;
    auto settle = [&]() { top->clk = 0; top->eval(); };
    auto edge = [&]() { top->clk = 1; top->eval(); clk++; };
    top->rst_n = 0; top->in_valid = 0; top->out_ready = 1; top->cfg_rate = 0; top->cfg_max_iter = 20; top->in_llr = 0;
    for (int i = 0; i < 8; i++) { settle(); edge(); }
    top->rst_n = 1;
    while (outF < frames.size() && bad < 10) {
        if (inF < frames.size()) {
            const Frame& fr = frames[inF];
            top->in_valid = !(fr.gaps && (rng() % 4 == 0));
            top->in_llr = (uint8_t)fr.q[inI] & 0x3f;
            top->cfg_rate = (uint8_t)fr.rate;
        } else top->in_valid = 0;
        // the iteration limit is read when a frame starts decoding: frames are decoded in order, give the limit of the frame whose status is next
        top->cfg_max_iter = (uint8_t)frames[stF < frames.size() ? stF : frames.size() - 1].maxIter;
        top->out_ready = !(frames[outF].gaps && (rng() % 3 == 0));
        settle();
        if (top->st_valid) {
            if (stF >= frames.size()) { printf("status without a frame\n"); bad++; }
            else {
                const Frame& fr = frames[stF];
                if ((int)top->st_iters != fr.iters || (bool)top->st_ok != fr.ok) {
                    printf("frame %zu rate %s: RTL %d iterations ok %d, model %d iterations ok %d\n", stF, kRate[fr.rate], (int)top->st_iters, (int)top->st_ok, fr.iters, (int)fr.ok);
                    bad++;
                }
                stF++;
            }
            lastActivity = clk;
        }
        if (top->out_valid && top->out_ready) {
            const Frame& fr = frames[outF];
            const bool last = outI + 1 == fr.bytes.size();
            if (stF <= outF) { printf("frame %zu: data before the status\n", outF); bad++; }
            if (top->out_data != fr.bytes[outI] || (bool)top->out_last != last) {
                printf("frame %zu rate %s byte %zu: RTL %02x last %d, model %02x last %d\n", outF, kRate[fr.rate], outI, (int)top->out_data, (int)top->out_last, (int)fr.bytes[outI], (int)last);
                bad++;
            }
            if (++outI == fr.bytes.size()) { outI = 0; outF++; }
            lastActivity = clk;
        }
        if (top->in_valid && top->in_ready) {
            if (++inI == (size_t)t2ldpc::kN) { inI = 0; inF++; }
            lastActivity = clk;
        }
        edge();
        if (clk - lastActivity > 200000) { printf("RTL stopped (frame %zu in, %zu out)\n", inF, outF); bad++; break; }
    }
    printf("RTL against the model: %zu frames (%d decoded, %d not), %ld clocks, %s\n", frames.size(), decoded, failed, clk, bad ? "MISMATCH" : "identical");

    // clocks of one frame at a fixed iteration count: a frame that cannot decode, limit 20, each rate
    for (int r = 0; r < 6 && !bad; r++) {
        const dect2::LdpcCode& c = codeOf(r);
        std::vector<int8_t> q;
        ch.frame(c, kThr[r] - 3.0, 12.0, bits, llr, q);
        top->cfg_rate = (uint8_t)r; top->cfg_max_iter = 20; top->out_ready = 1;
        long t0 = -1, tSt = -1, tEnd = -1; int i = 0;
        for (long guard = 0; guard < 400000 && tEnd < 0; guard++) {
            top->in_valid = i < t2ldpc::kN;
            top->in_llr = (uint8_t)q[(size_t)(i < t2ldpc::kN ? i : 0)] & 0x3f;
            settle();
            if (top->in_valid && top->in_ready) { i++; if (i == t2ldpc::kN) t0 = clk; }
            if (top->st_valid && tSt < 0) tSt = clk;
            if (top->out_valid && top->out_last) tEnd = clk;
            edge();
        }
        if (tEnd < 0 || tSt < 0 || (int)top->st_iters != 20) { printf("rate %s: no output, or not 20 iterations\n", kRate[r]); bad++; break; }
        const long perIt = codes[(size_t)r].clocksPerIteration();
        printf("rate %s: 20 iterations: last LLR in to status %ld clocks (%ld per iteration + %ld), status to last byte out %ld clocks; frame total %ld clocks\n",
               kRate[r], tSt - t0, perIt, tSt - t0 - 20 * perIt, tEnd - tSt, tEnd - t0);
        if (tSt - t0 != 20 * perIt + t2ldpc::kGroups * codes[(size_t)r].B + 5) { printf("rate %s: not the clocks the schedule says\n", kRate[r]); bad++; }
        for (int j = 0; j < 4; j++) { settle(); edge(); }
    }
    top->final();
    return bad;
}
#endif

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    int bad = 1;
    if (mode == "fer") bad = runFer(argc > 2 ? atoi(argv[2]) : 2000, argc > 3 ? atoi(argv[3]) : 20, argc > 4 ? atof(argv[4]) : 12.0, argc > 5 ? atoi(argv[5]) : 40);
    else if (mode == "model") bad = runModel(argc > 2 ? atoi(argv[2]) : 40);
#ifndef T2_LDPC_NO_RTL
    else if (mode == "rtl" && argc > 2) {
        Verilated::commandArgs(argc, argv);
        bad = runRtl(argv[2], argc > 3 ? atoi(argv[3]) : 6, argc > 4 ? (unsigned)atoi(argv[4]) : 1u);
    }
#endif
    else fprintf(stderr, "usage: tb rtl <rtl directory> [frames per rate] [seed] | tb fer [frames] [iterations] [mean |LLR|] [P] | tb model <P>\n");
    printf(bad ? "FAIL\n" : "PASS\n");
    return bad ? 1 : 0;
}
