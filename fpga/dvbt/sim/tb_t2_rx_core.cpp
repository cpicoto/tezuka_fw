// Verilator bench of the DVB-T2 receive front end, rtl/dvbt2_rx_core.v (docs/t2_rx_front_end.md).
//
// Reads baseband samples of a 2K SISO T2 signal (fpga/dvbt/sim/grdtv/t2_tx_model.cpp or
// grdtv_t2_tx.py, complex float, unit power), impairs them, drives the core with a model of the
// 2K FFT, and then does what the receive daemon will do with the core's DMA words:
//
//   - unpack the records with app/dvbt/src/dvbt2_rxword.h
//   - per record: dvbt2_rxword_equalize (common factor and phase slope from the pilots of the
//     symbol, noise on those pilots), dvbt2_symbol_cells
//   - L1 from the 8 P2 records of a frame (dvbt2_rx_l1)
//   - from that frame on: dvbt2_rx_frame, and the transport stream compared with the
//     transmitter's input
//
//   tb IQ.cf32 --ref IN.ts [--gi 0..3] [--snr dB] [--cfo carriers] [--icfo N] [--lead N]
//      [--echo delay,dB,degrees] [--level rms] [--clip N] [--frames N] [--dump OUT.cf32]
//      [--lat clocks] [--sfo ppm] [--decim3] [--gap N] [--rec OUT.u32] [--quiet]
//
//   --gi      guard interval the core is set to (it does not search; the daemon will, as for DVB-T)
//   --snr     white noise, dB relative to the mean power of the signal after --echo
//   --cfo     carrier frequency offset in carrier spacings; the core finds the fraction, the
//             whole carriers are given to it with --icfo (software's job, see the document)
//   --lead    samples of noise before the signal: a timing offset
//   --echo    second path: delay in samples, level in dB relative to the first, phase
//   --level   RMS of the samples given to the core in LSB (default 400), --clip their limit (2047)
//   --frames  T2 frames that must decode (default 2)
//   --dump    the impaired samples as given to the core, before scaling, for t2_rx_model
//   --lat     latency of the FFT model in clocks (default 0)
//   --sfo     sample clock offset in ppm: the signal is resampled (windowed sinc) before the noise
//   --decim3  the 2 MHz path: the samples are interpolated by 3 and the core's decimator is on
//   --rec     every word the core sends, 32 bits each, as the DMA would carry them: input of
//             app/dvbt/test/dvbt2_demod_check (dvbt2_demod.h)
//   --gap     N clocks without a sample after each sample (default 0: a sample every clock)
//
// Exit code 0 and "VERDICT: PASS" when at least --frames consecutive frames decoded with every
// FEC block good, the recovered stream equals --ref and every record was well formed.
//
// Build: verilator --cc --exe --build --top-module dvbt2_rx_core rtl/dvbt2_rx_core.v ... \
//          sim/tb_t2_rx_core.cpp app/dvbt/src/dvbt2_rx.cpp app/zynqrx/src/{t2fec,t2fec_tables,ldpc}.cpp
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <string>
#include <vector>

#include "Vdvbt2_rx_core.h"
#include "verilated.h"

#include "dvbt2_rx.h"
#include "dvbt2_rxword.h"

typedef std::complex<double> cd;

template <class T>
static std::vector<T> load(const std::string& path) {
    std::vector<T> v;
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) { fprintf(stderr, "cannot open %s\n", path.c_str()); exit(2); }
    fseek(fp, 0, SEEK_END);
    size_t n = (size_t)ftell(fp) / sizeof(T);
    fseek(fp, 0, SEEK_SET);
    v.resize(n);
    if (n && fread(v.data(), sizeof(T), n, fp) != n) { fprintf(stderr, "%s: read error\n", path.c_str()); exit(2); }
    fclose(fp);
    return v;
}

static void fft2048(std::vector<cd>& x) {
    size_t n = x.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(x[i], x[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * M_PI / (double)len;
        cd wl(std::cos(ang), std::sin(ang));
        for (size_t i = 0; i < n; i += len) {
            cd w(1.0, 0.0);
            for (size_t k = 0; k < len / 2; k++) {
                cd u = x[i + k], v = x[i + k + len / 2] * w;
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

// y[n] = x(n * ratio), Kaiser-windowed sinc over 48 input samples
static std::vector<cd> resample(const std::vector<cd>& x, double ratio) {
    const int H = 24;
    const double beta = 8.0;
    auto bessel = [](double v) { double s = 1, t = 1; for (int k = 1; k < 40; k++) { t *= (v / (2.0 * k)) * (v / (2.0 * k)); s += t; } return s; };
    const double b0 = bessel(beta);
    size_t n_out = (size_t)((double)(x.size() - 1) / ratio);
    std::vector<cd> y(n_out);
    for (size_t n = 0; n < n_out; n++) {
        double t = (double)n * ratio;
        long c = (long)std::floor(t);
        cd acc(0, 0);
        for (long m = c - H + 1; m <= c + H; m++) {
            if (m < 0 || m >= (long)x.size()) continue;
            double d = t - (double)m, w = d / H;
            double s = std::fabs(d) < 1e-12 ? 1.0 : std::sin(M_PI * d) / (M_PI * d);
            acc += x[(size_t)m] * (s * bessel(beta * std::sqrt(std::max(0.0, 1.0 - w * w))) / b0);
        }
        y[n] = acc;
    }
    return y;
}

static inline int16_t sat16(double x) {
    long v = std::lround(x);
    return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 2) { fprintf(stderr, "usage: tb IQ.cf32 --ref IN.ts [options], see the source\n"); return 2; }
    std::string in = argv[1], refPath, dumpPath;
    int gi = 0, icfo = 0, lead = 0, needFrames = 2, lat = 0, echoDelay = 0;
    double snr = 1e9, cfo = 0, level = 400, clip = 2047, echoDb = 0, echoDeg = 0;
    bool quiet = false, echo = false, decim3 = false;
    std::string recPath;
    std::vector<uint32_t> recWords;
    int idle = 0;
    double sfo = 0;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return std::string(argv[++i]); };
        if (a == "--ref") refPath = val();
        else if (a == "--gi") gi = atoi(val().c_str());
        else if (a == "--snr") snr = atof(val().c_str());
        else if (a == "--cfo") cfo = atof(val().c_str());
        else if (a == "--icfo") icfo = atoi(val().c_str());
        else if (a == "--lead") lead = atoi(val().c_str());
        else if (a == "--level") level = atof(val().c_str());
        else if (a == "--clip") clip = atof(val().c_str());
        else if (a == "--frames") needFrames = atoi(val().c_str());
        else if (a == "--dump") dumpPath = val();
        else if (a == "--lat") lat = atoi(val().c_str());
        else if (a == "--sfo") sfo = atof(val().c_str());
        else if (a == "--gap") idle = atoi(val().c_str());
        else if (a == "--decim3") decim3 = true;
        else if (a == "--echo") {
            std::string s = val();
            if (sscanf(s.c_str(), "%d,%lf,%lf", &echoDelay, &echoDb, &echoDeg) < 2) { fprintf(stderr, "--echo delay,dB[,degrees]\n"); return 2; }
            echo = true;
        } else if (a == "--rec" && i + 1 < argc) {
            recPath = argv[++i];
        } else if (a == "--quiet") quiet = true;
        else if (a[0] == '+') continue;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }

    // ---- the signal and its impairments ----
    auto src = load<dvbt2_cf>(in);
    std::vector<cd> x((size_t)lead + src.size());
    for (size_t n = 0; n < src.size(); n++) x[(size_t)lead + n] = cd(src[n].re, src[n].im);
    if (echo) {
        cd a = std::polar(std::pow(10.0, echoDb / 20.0), echoDeg * M_PI / 180.0);
        for (size_t n = x.size(); n-- > (size_t)echoDelay;) x[n] += a * x[n - (size_t)echoDelay];
    }
    if (sfo != 0) x = resample(x, 1.0 + sfo * 1e-6);
    double p = 0;
    for (size_t n = (size_t)lead; n < x.size(); n++) p += std::norm(x[n]);
    p /= (double)(x.size() - (size_t)lead);
    if (cfo != 0)
        for (size_t n = 0; n < x.size(); n++) x[n] *= std::polar(1.0, 2.0 * M_PI * cfo * (double)n / DVBT2_FFT);
    if (snr < 1e8) {
        std::mt19937 rng(4321);
        std::normal_distribution<double> g(0.0, std::sqrt(0.5 * p * std::pow(10.0, -snr / 10.0)));
        for (auto& v : x) v += cd(g(rng), g(rng));
    }
    if (!dumpPath.empty()) {
        std::vector<dvbt2_cf> d(x.size());
        for (size_t n = 0; n < x.size(); n++) { d[n].re = (float)x[n].real(); d[n].im = (float)x[n].imag(); }
        FILE* fp = fopen(dumpPath.c_str(), "wb");
        if (!fp || fwrite(d.data(), sizeof(dvbt2_cf), d.size(), fp) != d.size()) { fprintf(stderr, "cannot write %s\n", dumpPath.c_str()); return 2; }
        fclose(fp);
    }
    if (decim3) x = resample(x, 1.0 / 3.0);
    double sc = level / std::sqrt(p);
    long clipped = 0;
    std::vector<int16_t> si(x.size()), sq(x.size());
    for (size_t n = 0; n < x.size(); n++) {
        double re = x[n].real() * sc, im = x[n].imag() * sc;
        if (std::fabs(re) > clip) { re = re > 0 ? clip : -clip; clipped++; }
        if (std::fabs(im) > clip) { im = im > 0 ? clip : -clip; clipped++; }
        si[n] = sat16(re);
        sq[n] = sat16(im);
    }

    // ---- software side: what the daemon knows before L1 ----
    static dvbt2_frame_t probe;
    {
        dvbt2_cfg_t c;
        memset(&c, 0, sizeof c);
        c.pp = 4; c.num_t2_frames = 2; c.data_symbols = 16; c.fec_blocks = 1;
        if (dvbt2_frame_init(&probe, &c)) { fprintf(stderr, "internal: probe configuration rejected\n"); return 2; }
    }
    dvbt2_rx_t* rx = nullptr;
    const dvbt2_frame_t* f = nullptr;
    dvbt2_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    std::vector<dvbt2_cf> p2((size_t)DVBT2_N_P2 * DVBT2_C_P2), cells, car(DVBT2_K_TOTAL);
    std::vector<uint8_t> ts;
    std::vector<uint32_t> rec;
    rec.reserve(DVBT2_RXWORD_RECORD);
    long stray = 0, records = 0, hdrErr = 0, l1Fail = 0, brokenFrames = 0;
    long blocks = 0, badBlocks = 0, crcErr = 0, packets = 0, badHdr = 0, iters = 0, l1Bad = 0;
    int frames = 0, expectSym = -1, lastFrameIdx = -1, fail = 0;
    bool frameOk = false, gap = false;
    size_t got = 0;
    double noiseSum = 0, n0Sum = 0, cpePrev = 0, cpeMax = 0, slopeMax = 0;
    float theta = 0;
    std::vector<uint8_t> csi(DVBT2_K_TOTAL);
    long noisePilots = 0;

    auto* dut = new Vdvbt2_rx_core;
    dut->clk = 0; dut->rst_n = 0; dut->enable = 1; dut->gi_sel = (uint8_t)gi; dut->decim3_en = decim3 ? 1 : 0;
    dut->icfo = (uint8_t)(int8_t)icfo; dut->p1_thr = 256;
    dut->in_valid = 0; dut->in_i = 0; dut->in_q = 0;
    dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tdata = 0; dut->s_axis_fft_tlast = 0;

    auto handle = [&](const uint32_t* r) {
        dvbt2_rxword_info_t info;
        if (dvbt2_rxword_unpack(r, car.data(), csi.data(), &info)) { stray++; return; }
        records++;
        int sym = info.sym;
        if (info.p2_used != (sym < DVBT2_N_P2 ? sym + 1 : DVBT2_N_P2) || info.is_p2 != (sym < DVBT2_N_P2)) {
            if (hdrErr++ < 5) printf("FAIL  record of symbol %d: header says P2 %d, %d P2 symbols in the channel estimate\n", sym, info.is_p2, info.p2_used);
        }
        if (sym == 0) {
            if (expectSym > 0 && frameOk && f && expectSym < f->symbols) brokenFrames++;
            expectSym = 0; frameOk = true; got = 0; noiseSum = 0; noisePilots = 0; theta = 0; cpePrev = 0;
        }
        if (sym != expectSym) frameOk = false;
        expectSym = sym + 1;
        if (!frameOk) return;
        const dvbt2_frame_t* lay = f ? f : &probe;
        if (sym >= DVBT2_N_P2 && (!f || sym >= f->symbols)) return;
        // software's part of the equalizer: common factor and phase slope from the symbol's pilots
        double noise = 0;
        float cpe = 0;
        int np = dvbt2_rxword_equalize(lay, sym, car.data(), csi.data(), &theta, &cpe, &noise);
        if (sym > 0) cpeMax = std::max(cpeMax, std::fabs(std::remainder((double)cpe - cpePrev, 2.0 * M_PI)));
        cpePrev = cpe;
        slopeMax = std::max(slopeMax, std::fabs((double)theta) * DVBT2_FFT / (2.0 * M_PI));
        if (sym < DVBT2_N_P2) {
            dvbt2_symbol_cells(lay, sym, car.data(), &p2[(size_t)sym * DVBT2_C_P2]);
            if (sym != DVBT2_N_P2 - 1) return;
            if (!rx) {
                dvbt2_l1_info_t li;
                int rc = dvbt2_rx_l1(p2.data(), 0.05f, &cfg, &li);
                if (rc) {
                    l1Fail++;
                    if (!quiet) printf("L1 not decoded from the P2 records (code %d)\n", rc);
                    frameOk = false;
                    return;
                }
                int err = 0;
                rx = dvbt2_rx_open(&cfg, &err);
                if (!rx) { printf("FAIL  dvbt2_rx_open returned error %d for the signalled mode\n", err); fail++; frameOk = false; return; }
                f = dvbt2_rx_layout(rx);
                cells.resize((size_t)f->frame_cells);
                static const char* mods[4] = {"QPSK", "16-QAM", "64-QAM", "256-QAM"};
                static const char* rates[6] = {"1/2", "3/5", "2/3", "3/4", "4/5", "5/6"};
                if (!quiet)
                    printf("L1 (frame index %d): guard 1/%d, PP%d, %d data symbols%s, PLP %s %s%s, %d FEC blocks per frame\n",
                           li.frame_idx, 32 >> cfg.gi, cfg.pp, cfg.data_symbols, f->n_fc ? " (the last one a frame closing symbol)" : "",
                           mods[cfg.plp_mod], rates[cfg.plp_cod], cfg.plp_rotation ? " rotated" : "", cfg.fec_blocks);
                if (cfg.gi != gi) { printf("FAIL  L1 says guard interval %d, the core is set to %d\n", cfg.gi, gi); fail++; }
            }
            memcpy(cells.data(), p2.data(), sizeof(dvbt2_cf) * p2.size());
            got = p2.size();
            return;
        }
        got += (size_t)dvbt2_symbol_cells(f, sym, car.data(), &cells[got]);
        noiseSum += noise; noisePilots += np;
        if (sym != f->symbols - 1) return;
        float n0 = dvbt2_rxword_n0(noiseSum, noisePilots, 0.01f);
        dvbt2_cfg_t c2;
        dvbt2_l1_info_t li;
        int rc = dvbt2_rx_l1(cells.data(), n0 < 0.02f ? 0.02f : n0, &c2, &li);
        if (rc) l1Bad++;
        else {
            if (lastFrameIdx >= 0 && frames > 0 && li.frame_idx != (lastFrameIdx + 1) % cfg.num_t2_frames) gap = true;
            lastFrameIdx = li.frame_idx;
        }
        size_t fb = (size_t)dvbt2_rx_frame_bytes(rx);
        ts.resize(ts.size() + fb);
        dvbt2_rx_stats_t st;
        dvbt2_rx_frame(rx, cells.data(), n0, &ts[ts.size() - fb], &st);
        if (!quiet)
            printf("frame %d: L1 %s (FRAME_IDX %d), %d of %d FEC blocks decoded, %.1f LDPC iterations per block, %d packets, "
                   "%d CRC errors, noise %.1f dB below the cells\n",
                   frames, rc == 0 ? "ok" : "FAILED", li.frame_idx, st.blocks - st.bad_blocks, st.blocks,
                   (double)st.ldpc_iterations / st.blocks, st.packets, st.crc_errors, -10.0 * std::log10(2.0 * n0));
        blocks += st.blocks; badBlocks += st.bad_blocks; crcErr += st.crc_errors; packets += st.packets;
        badHdr += st.bad_headers; iters += st.ldpc_iterations;
        n0Sum += n0;
        frames++;
        frameOk = false;
    };

    // ---- run ----
    std::vector<cd> fftIn;
    fftIn.reserve(DVBT2_FFT);
    struct Beat { uint32_t data; bool last; long at; };
    std::deque<Beat> fftOut;
    long clk = 0, fftFrames = 0, fftShort = 0;
    size_t total = (x.size() + 12000) * (size_t)(idle + 1), sp = 0;
    for (size_t n = 0; n < total + 8; n++) {
        if (n == 4) dut->rst_n = 1;
        bool beat = n >= 8 && (n - 8) % (size_t)(idle + 1) == 0;
        if (beat && sp < x.size()) {
            dut->in_valid = 1; dut->in_i = (uint16_t)si[sp]; dut->in_q = (uint16_t)sq[sp];
            sp++;
        } else {
            dut->in_valid = beat; dut->in_i = 0; dut->in_q = 0;
        }
        if (!fftOut.empty() && fftOut.front().at <= clk) {
            dut->s_axis_fft_tvalid = 1; dut->s_axis_fft_tdata = fftOut.front().data; dut->s_axis_fft_tlast = fftOut.front().last;
            fftOut.pop_front();
        } else {
            dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tdata = 0; dut->s_axis_fft_tlast = 0;
        }
        dut->clk = 1; dut->eval();
        if (dut->m_axis_fft_tvalid) {
            uint32_t w = dut->m_axis_fft_tdata;
            fftIn.emplace_back((double)(int16_t)(w & 0xffff), (double)(int16_t)(w >> 16));
            if (dut->m_axis_fft_tlast) {
                if (fftIn.size() == DVBT2_FFT) {
                    fft2048(fftIn);
                    for (int k = 0; k < DVBT2_FFT; k++) {
                        uint32_t re = (uint16_t)sat16(fftIn[(size_t)k].real() / 32.0), im = (uint16_t)sat16(fftIn[(size_t)k].imag() / 32.0);
                        fftOut.push_back({(im << 16) | re, k == DVBT2_FFT - 1, clk + 1 + lat});
                    }
                    fftFrames++;
                } else fftShort++;
                fftIn.clear();
            }
        }
        if (dut->out_valid) {
            uint32_t w = ((uint32_t)dut->out_q << 16) | dut->out_i;
            if (!recPath.empty()) recWords.push_back(w);
            if (rec.empty() && !dvbt2_rxword_is_header(w)) stray++;
            else {
                rec.push_back(w);
                if (rec.size() == DVBT2_RXWORD_RECORD) { handle(rec.data()); rec.clear(); }
            }
        }
        dut->clk = 0; dut->eval();
        clk++;
    }

    if (!recPath.empty()) {
        FILE* fp = fopen(recPath.c_str(), "wb");
        if (fp) { fwrite(recWords.data(), 4, recWords.size(), fp); fclose(fp); }
        else { printf("FAIL  cannot write %s\n", recPath.c_str()); fail++; }
    }
    // ---- verdict ----
    double cfoEst = (double)(int32_t)dut->cfo_phase_inc / 4294967296.0 * DVBT2_FFT;
    printf("core: gi_locked %d, frame_sync %d, %d P1 symbols (last peak %.0f x mean power), %ld FFT windows, %u records, "
           "%u FFT frames dropped, CFO estimate %+.3f carriers; %ld samples clipped\n",
           (int)dut->gi_locked, (int)dut->frame_sync, (int)dut->p1_count, dut->p1_peak * 256.0 / (level * level), fftFrames, (unsigned)dut->rec_count,
           (unsigned)dut->drop_count, cfoEst, clipped);
    if (stray) { printf("FAIL  %ld words outside a record\n", stray); fail++; }   // a record cut short by the end of the run is not one
    if (fftShort) { printf("FAIL  %ld FFT windows were not 2048 samples\n", fftShort); fail++; }
    if (hdrErr) { printf("FAIL  %ld records with a wrong header\n", hdrErr); fail++; }
    if (!rx) { printf("FAIL  L1 was never decoded (%ld attempts, %ld records)\n", l1Fail, records); fail++; }
    if (frames < needFrames) { printf("FAIL  %d frames decoded, %d needed (%ld broken)\n", frames, needFrames, brokenFrames); fail++; }
    if (badBlocks || crcErr || badHdr) { printf("FAIL  %ld of %ld FEC blocks not decoded, %ld bad BB headers, %ld packet CRC errors\n", badBlocks, blocks, badHdr, crcErr); fail++; }
    if (l1Bad) { printf("FAIL  L1 of %ld decoded frames did not pass its CRC\n", l1Bad); fail++; }
    if (gap) { printf("FAIL  the decoded frames are not consecutive\n"); fail++; }
    size_t cmp = 0, bad = 0, where = 0;
    if (!refPath.empty() && !ts.empty()) {
        auto ref = load<uint8_t>(refPath);
        size_t probeLen = std::min<size_t>(ts.size(), 564);
        where = ref.size();
        for (size_t o = 0; o + probeLen <= ref.size(); o++)
            if (memcmp(&ref[o], ts.data(), probeLen) == 0) { where = o; break; }
        if (where == ref.size()) { printf("FAIL  the recovered stream does not occur in %s\n", refPath.c_str()); fail++; }
        else {
            cmp = std::min(ts.size(), ref.size() - where);
            for (size_t i = 0; i < cmp; i++) bad += ts[i] != ref[where + i];
            if (bad || cmp != ts.size()) { printf("FAIL  transport stream: %zu of %zu bytes differ from the transmitter's input (%zu recovered)\n", bad, cmp, ts.size()); fail++; }
        }
    } else if (!refPath.empty()) {
        fail++;
    }
    double noiseDb = frames ? -10.0 * std::log10(2.0 * n0Sum / frames) : 0.0;
    if (fail)
        printf("VERDICT: FAIL\n");
    else
        printf("VERDICT: PASS  %d frames, %ld FEC blocks all decoded (%.1f LDPC iterations each), %zu TS bytes equal the transmitter's "
               "(from its byte %zu), noise %.1f dB below the cells, largest phase step between symbols %.2f rad, largest timing drift in a frame %.2f samples\n",
               frames, blocks, blocks ? (double)iters / (double)blocks : 0.0, cmp, where, noiseDb, cpeMax, slopeMax);
    if (rx) dvbt2_rx_close(rx);
    dut->final();
    delete dut;
    return fail ? 1 : 0;
}
