// Verilator bench of the DVB-T2 receive front end behind the AXI wrapper, rtl/dvbt_rx_axi.v with
// ENABLE_T2 (docs/t2_rx_front_end.md): CTRL[16] t2_mode, T2_CFG 0x4C, T2_STAT 0x50, T2_P1_PEAK 0x54,
// T2_REC_COUNT 0x58, T2_DROP 0x5C, CAP_VER bit 7.
//
// Everything goes the way the receive daemon will do it: the registers over AXI-Lite (on a clock
// that is not the sample clock: 2.2 AXI clocks per sample clock, not locked to it, so the control
// handshake and the status snapshot of the wrapper are really crossed), the samples on the IQ
// port, the words of the DMA port into app/dvbt/src/dvbt2_demod.h (dvbt2_demod_push), and the
// transport stream that comes out compared with the transmitter's input. The status registers are
// read while the samples run, as a daemon polls them.
//
//   tb T2.cf32 --ref IN.ts [--gi 0..3] [--snr dB] [--cfo carriers] [--icfo N] [--level rms]
//      [--decim3] [--rx2] [--thr N] [--frames N] [--fftcfg HEX] [--lat clocks] [--bitrev]
//      [--dvbt DVBT.cs16 [--dvbt-gi 0..3] [--dvbt-samples N]] [--no-t2]
//      [--cic R:shift] [--words OUT.bin]
//
//   T2.cf32   2K SISO T2 samples from sim/grdtv/t2_tx_model.cpp (complex float, unit power)
//   --gi      guard interval written to CTRL[2:1] for the T2 signal
//   --snr     white noise, dB below the signal
//   --cfo     carrier frequency offset in carrier spacings; the whole carriers go to T2_CFG with
//             --icfo (software's job), the core finds the fraction (checked on CFO_INC)
//   --wander  FILE: a drifting oscillator, text with one offset in carrier spacings per useful symbol (2048 samples)
//   --cfoavg  0..3: averaging of the frequency estimate, T2_CFG[19:18]
//   --p1gate  T2_CFG[20]: refuse P1 detections at the wrong time
//   --false-p1 S[,S...]: the first P1 again on top of the signal, 2 dB below it, S useful symbols (2048 samples) from the start
//   --level   RMS of the samples in LSB (default 400)
//   --decim3  the 2 MHz path: samples interpolated by 3, CTRL[4]
//   --cic     a narrow channel: T2.cf32 is instead the DAC output of tb_t2_narrow_tx (complex int16), 3 R
//             samples per sample of the signal, and goes through the CIC decimator (CTRL[27:17]) and the 3x
//             FIR. --snr is then the SNR in the channel: the noise is 3 R times as strong over the ADC rate
//   --words   write the DMA words to this file
//   --rx2     the T2 samples on the RX2 inputs (CTRL[5]), garbage on RX1
//   --thr     P1 threshold written to T2_CFG (default: left at its reset value, checked to be 256)
//   --frames  T2 frames that must decode (default 4 of the 5 in the signals of run_checks.sh)
//   --fftcfg  FFT_CFG to write (0x1C); the FFT model takes its scaling from the configuration word
//             the wrapper sends (default: reset value 0x0AAB, /64, as for DVB-T)
//   --lat     latency of the FFT model in sample clocks (default 0)
//   --bitrev  the FFT model gives its bins in bit-reversed order (a core built with FFT_IN_BITREV=1)
//   --dvbt    a DVB-T signal (cs16, e.g. tb_tx_core's with noise; QPSK, rate found by the HW FEC's
//             search): received before the T2 signal and again after it, in one run, without a soft
//             reset in between: DVB-T -> DVB-T2 -> DVB-T. Both DVB-T passes must lock the HW FEC
//             with no bad packet.
//   --no-t2   for a core built with ENABLE_T2=0: CAP_VER bit 7 must be 0, CTRL[16] and 0x4C..0x5C
//             must read 0, and with --dvbt the DVB-T signal must decode with CTRL[16] written as 1
//
// Lines "dvbt[A]" / "dvbt[B]" give the DVB-T passes (packet counts and a hash of the stream) so
// that runs of different builds can be compared. Exit code 0 and "VERDICT: PASS" when all holds.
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

#include "Vdvbt_rx_axi.h"
#include "verilated.h"

#include "dvbt2_demod.h"
#include "lo_fault.h"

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

// y[n] = x(n * ratio), Kaiser-windowed sinc over 48 input samples (as in tb_t2_rx_core.cpp)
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

static inline int bitrev11(int k) {
    int r = 0;
    for (int b = 0; b < 11; b++) r = (r << 1) | ((k >> b) & 1);
    return r;
}

enum : uint32_t {
    R_CTRL = 0x00, R_MAGIC = 0x04, R_STATUS = 0x08, R_CFO = 0x0C, R_PEAK = 0x10, R_SYMS = 0x14, R_DMA = 0x18,
    R_FFT_CFG = 0x1C, R_CAP = 0x20, R_TS_OK = 0x24, R_TS_BAD = 0x28, R_TS_FIX = 0x2C,
    R_T2_CFG = 0x4C, R_T2_STAT = 0x50, R_T2_PEAK = 0x54, R_T2_REC = 0x58, R_T2_DROP = 0x5C, R_SLIDE = 0x7C
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 2) { fprintf(stderr, "usage: tb T2.cf32 --ref IN.ts [options], see the source\n"); return 2; }
    std::string in = argv[1], refPath, dvbtPath;
    int gi = 0, icfo = 0, needFrames = 4, lat = 0, thr = -1, dvbtGi = 0, fftCfgArg = -1;
    size_t dvbtSamples = 400000;
    double snr = 1e9, cfo = 0, level = 400;
    std::string wanderPath; int cfoAvg = 0;
    bool p1Gate = false; std::vector<double> falseP1;
    bool decim3 = false, rx2 = false, noT2 = false, bitrev = false;
    int cicR = 0, cicShift = 0, slide = 0;
    bool loFault = false;
    std::string wordsPath;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return std::string(argv[++i]); };
        if (a == "--ref") refPath = val();
        else if (a == "--gi") gi = atoi(val().c_str()) & 3;
        else if (a == "--snr") snr = atof(val().c_str());
        else if (a == "--cfo") cfo = atof(val().c_str());
        else if (a == "--icfo") icfo = atoi(val().c_str());
        else if (a == "--wander") wanderPath = val();
        else if (a == "--p1gate") p1Gate = true;
        else if (a == "--false-p1") { std::string v = val(); for (size_t b = 0; b < v.size();) { size_t e = std::min(v.find(',', b), v.size()); falseP1.push_back(atof(v.substr(b, e - b).c_str())); b = e + 1; } }
        else if (a == "--cfoavg") cfoAvg = atoi(val().c_str()) & 3;
        else if (a == "--level") level = atof(val().c_str());
        else if (a == "--frames") needFrames = atoi(val().c_str());
        else if (a == "--thr") thr = atoi(val().c_str());
        else if (a == "--lat") lat = atoi(val().c_str());
        else if (a == "--fftcfg") fftCfgArg = (int)strtol(val().c_str(), nullptr, 16);
        else if (a == "--dvbt") dvbtPath = val();
        else if (a == "--dvbt-gi") dvbtGi = atoi(val().c_str()) & 3;
        else if (a == "--dvbt-samples") dvbtSamples = strtoull(val().c_str(), nullptr, 10);
        else if (a == "--decim3") decim3 = true;
        else if (a == "--cic") { std::string v = val(); if (sscanf(v.c_str(), "%d:%d", &cicR, &cicShift) != 2) return 2; decim3 = true; }
        else if (a == "--words") wordsPath = val();
        else if (a == "--rx2") rx2 = true;
        else if (a == "--slide") slide = atoi(val().c_str());   // LO beside the channel by this / 1024 of the rate, RX_SLIDE
        else if (a == "--lo-fault") loFault = true;             // DC, notch and image of the radio (lo_fault.h)
        else if (a == "--no-t2") noT2 = true;
        else if (a == "--bitrev") bitrev = true;
        else if (a[0] == '+') continue;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    int fail = 0;
    auto check = [&](bool cond, const char* fmt, auto... args) {
        if (cond) return;
        printf("FAIL  ");
        printf(fmt, args...);
        printf("\n");
        fail++;
    };

    // ---- the T2 signal and its impairments ----
    std::vector<int16_t> t2i, t2q;
    size_t t2Signal = 0;   // samples before the zeros that flush the pipeline
    if (!noT2) {
        std::vector<cd> x;
        if (cicR) {
            auto src = load<int16_t>(in);
            x.resize(src.size() / 2);
            for (size_t n = 0; n < x.size(); n++) x[n] = cd(src[2 * n], src[2 * n + 1]);
        } else {
            auto src = load<dvbt2_cf>(in);
            x.resize(src.size());
            for (size_t n = 0; n < src.size(); n++) x[n] = cd(src[n].re, src[n].im);
        }
        const double os = cicR ? 3.0 * cicR : 1.0;   // samples here per sample of the signal
        double p = 0;
        for (auto& v : x) p += std::norm(v);
        p /= (double)x.size();
        const size_t p1Len = std::min((size_t)(2150 * os), x.size());   // with the filters' delay
        const std::vector<cd> p1Copy(x.begin(), x.begin() + (falseP1.empty() ? 0 : p1Len));
        for (double at : falseP1)
            for (size_t n = 0, o = (size_t)(at * DVBT2_FFT * os); n < p1Len && o + n < x.size(); n++) x[o + n] += 0.8 * p1Copy[n];
        if (!wanderPath.empty()) {
            FILE* wf = fopen(wanderPath.c_str(), "r"); if (!wf) { perror("wander"); return 2; }
            std::vector<double> w; double v; while (fscanf(wf, "%lf", &v) == 1) w.push_back(v);
            fclose(wf); if (w.size() < 2) return 2;
            double ph = 0;
            for (size_t n = 0; n < x.size(); n++) {
                double u = std::min((double)n / (DVBT2_FFT * os), (double)w.size() - 1.001); size_t k = (size_t)u;
                x[n] *= std::polar(1.0, 2.0 * M_PI * ph); ph += (w[k] + (w[k + 1] - w[k]) * (u - k)) / (DVBT2_FFT * os); ph -= std::floor(ph);
            }
        }
        if (cfo != 0)
            for (size_t n = 0; n < x.size(); n++) x[n] *= std::polar(1.0, 2.0 * M_PI * cfo * (double)n / (DVBT2_FFT * os));
        if (snr < 1e8) {
            std::mt19937 rng(4321);
            std::normal_distribution<double> g(0.0, std::sqrt(0.5 * p * os * std::pow(10.0, -snr / 10.0)));
            for (auto& v : x) v += cd(g(rng), g(rng));
        }
        if (decim3 && !cicR) x = resample(x, 1.0 / 3.0);
        double sc = level / std::sqrt(p);
        t2Signal = x.size();
        if (slide || loFault) lo_beside(x, slide, loFault);
        size_t flush = cicR ? (size_t)12000 * 3 * (size_t)cicR : decim3 ? 36000 : 12000;
        t2i.assign(x.size() + flush, 0);
        t2q.assign(x.size() + flush, 0);
        for (size_t n = 0; n < x.size(); n++) {
            t2i[n] = sat16(std::clamp(x[n].real() * sc, -2047.0, 2047.0));
            t2q[n] = sat16(std::clamp(x[n].imag() * sc, -2047.0, 2047.0));
        }
    }
    std::vector<int16_t> dvbt;
    if (!dvbtPath.empty()) {
        dvbt = load<int16_t>(dvbtPath);
        if (dvbt.size() / 2 < dvbtSamples) { fprintf(stderr, "%s: fewer than %zu samples\n", dvbtPath.c_str(), dvbtSamples); return 2; }
    }

    // ---- the core, its three clocks, the FFT model, the DMA ----
    auto* dut = new Vdvbt_rx_axi;
    dut->s_axi_aclk = 0; dut->iq_clk = 0; dut->fec_clk_sim = 0;
    dut->s_axi_aresetn = 0; dut->iq_rst_n = 0;
    dut->s_axi_awaddr = 0; dut->s_axi_awvalid = 0; dut->s_axi_wdata = 0; dut->s_axi_wstrb = 0; dut->s_axi_wvalid = 0;
    dut->s_axi_bready = 0; dut->s_axi_araddr = 0; dut->s_axi_arvalid = 0; dut->s_axi_rready = 0;
    dut->strobe_in = 0; dut->re_in = 0; dut->im_in = 0; dut->re2_in = 0; dut->im2_in = 0;
    dut->m_axis_fft_cfg_tready = 1; dut->m_axis_fft_tready = 1;
    dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tdata = 0; dut->s_axis_fft_tlast = 0;

    // half periods in time units: sample clock 42, HW FEC clock 21 (2x, as tb_dvbt_rx_axi's
    // default; only DVB-T uses it), AXI clock 19 (2.2x, drifting against the sample clock)
    const uint64_t hIq = 42, hAxi = 19, hFec = dvbtPath.empty() ? 420 : 21;
    uint64_t nIq = hIq, nAxi = 7, nFec = 11;
    long iqClocks = 0;

    const int16_t *srcI = nullptr, *srcQ = nullptr;   // samples being fed, one per sample clock
    size_t srcN = 0, srcPos = 0;
    bool srcRx2 = false;

    std::vector<cd> fftIn;
    fftIn.reserve(DVBT2_FFT);
    struct Beat { uint32_t data; bool last; long at; };
    std::deque<Beat> fftOut;
    int fftCfgWord = -1, fftCfgCount = 0;
    long fftFrames = 0, fftResets = 0;
    bool fftInReset = true;
    std::vector<uint32_t> dma;   // words of the DMA port since the last clear

    // one event: every clock whose edge is due toggles. Returns bit 0 = sample clock rose, bit 1 = AXI clock rose.
    auto step = [&]() -> int {
        uint64_t t = std::min(nIq, std::min(nAxi, nFec));
        int rose = 0;
        bool iqRise = false;
        if (nIq == t) { nIq += hIq; iqRise = !dut->iq_clk; dut->iq_clk = !dut->iq_clk; }
        if (nAxi == t) { nAxi += hAxi; if (!dut->s_axi_aclk) rose |= 2; dut->s_axi_aclk = !dut->s_axi_aclk; }
        if (nFec == t) { nFec += hFec; dut->fec_clk_sim = !dut->fec_clk_sim; }
        if (iqRise) {
            rose |= 1;
            // what the core shows before the edge is what the FFT takes at the edge
            if (dut->m_axis_fft_cfg_tvalid) { fftCfgWord = dut->m_axis_fft_cfg_tdata; fftCfgCount++; }
            if (!dut->fft_aresetn) {
                if (!fftInReset) fftResets++;
                fftInReset = true;
                fftIn.clear(); fftOut.clear();
            } else fftInReset = false;
            if (srcPos < srcN) {
                uint16_t si = (uint16_t)srcI[srcPos], sq = (uint16_t)srcQ[srcPos];
                uint16_t ji = (uint16_t)(0x5A5A ^ (srcPos * 77)), jq = (uint16_t)(0xA5A5 ^ (srcPos * 31));   // the other input: junk
                dut->strobe_in = 1;
                dut->re_in = srcRx2 ? ji : si; dut->im_in = srcRx2 ? jq : sq;
                dut->re2_in = srcRx2 ? si : ji; dut->im2_in = srcRx2 ? sq : jq;
                srcPos++;
            } else {
                dut->strobe_in = 0; dut->re_in = 0; dut->im_in = 0; dut->re2_in = 0; dut->im2_in = 0;
            }
            if (!fftOut.empty() && fftOut.front().at <= iqClocks) {
                dut->s_axis_fft_tvalid = 1; dut->s_axis_fft_tdata = fftOut.front().data; dut->s_axis_fft_tlast = fftOut.front().last;
                fftOut.pop_front();
            } else {
                dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tdata = 0; dut->s_axis_fft_tlast = 0;
            }
        }
        dut->eval();
        if (iqRise) {
            if (dut->m_axis_fft_tvalid && !fftInReset) {
                uint32_t w = dut->m_axis_fft_tdata;
                fftIn.emplace_back((double)(int16_t)(w & 0xffff), (double)(int16_t)(w >> 16));
                if (dut->m_axis_fft_tlast || fftIn.size() == DVBT2_FFT) {
                    if (fftIn.size() == DVBT2_FFT) {
                        // scaling schedule of the xfft configuration word: 2 bits per radix-4 stage
                        int sh = 0;
                        for (int s = 0; s < 6; s++) sh += (fftCfgWord >> (1 + 2 * s)) & 3;
                        double div = (double)(1 << sh);
                        fft2048(fftIn);
                        for (int k = 0; k < DVBT2_FFT; k++) {
                            size_t idx = (size_t)(bitrev ? bitrev11(k) : k);
                            uint32_t re = (uint16_t)sat16(fftIn[idx].real() / div), im = (uint16_t)sat16(fftIn[idx].imag() / div);
                            fftOut.push_back({(im << 16) | re, k == DVBT2_FFT - 1, iqClocks + 1 + lat});
                        }
                        fftFrames++;
                    }
                    fftIn.clear();
                }
            }
            if (dut->strobe_out) dma.push_back(((uint32_t)dut->im_out << 16) | dut->re_out);
            iqClocks++;
        }
        return rose;
    };
    auto axi_edge = [&]() { while (!(step() & 2)) {} };
    auto iq_run = [&](long n) { while (n > 0) if (step() & 1) n--; };

    auto axi_write = [&](uint32_t addr, uint32_t val) {
        dut->s_axi_awaddr = addr; dut->s_axi_awvalid = 1;
        dut->s_axi_wdata = val; dut->s_axi_wstrb = 0xF; dut->s_axi_wvalid = 1;
        dut->s_axi_bready = 1;
        for (int t = 0; t < 64; t++) {
            bool awr = dut->s_axi_awready, wr = dut->s_axi_wready, bv = dut->s_axi_bvalid;
            axi_edge();
            if (awr) dut->s_axi_awvalid = 0;
            if (wr) dut->s_axi_wvalid = 0;
            if (bv) { dut->s_axi_bready = 0; return; }
        }
        printf("FAIL  AXI write to 0x%02X: no response\n", addr);
        fail++;
    };
    auto axi_read = [&](uint32_t addr) -> uint32_t {
        dut->s_axi_araddr = addr; dut->s_axi_arvalid = 1; dut->s_axi_rready = 1;
        for (int t = 0; t < 64; t++) {
            bool arr = dut->s_axi_arready, rv = dut->s_axi_rvalid;
            uint32_t data = dut->s_axi_rdata;
            axi_edge();
            if (arr) dut->s_axi_arvalid = 0;
            if (rv) { dut->s_axi_rready = 0; return data; }
        }
        printf("FAIL  AXI read of 0x%02X: no response\n", addr);
        fail++;
        return 0;
    };
    // a control write has crossed to the sample clock and the status snapshot has come back
    auto settle = [&]() { iq_run(40); };

    iq_run(8);
    dut->s_axi_aresetn = 1; dut->iq_rst_n = 1;
    iq_run(8);

    // ---- registers ----
    uint32_t magic = axi_read(R_MAGIC), cap = axi_read(R_CAP);
    printf("MAGIC 0x%08X, CAP_VER 0x%08X (T2 front end: %s)\n", magic, cap, (cap >> 7) & 1 ? "yes" : "no");
    check(magic == 0x44564254, "MAGIC 0x%08X", magic);
    check(((cap >> 7) & 1) == (noT2 ? 0u : 1u), "CAP_VER bit 7 is %u", (cap >> 7) & 1);
    check((cap & 0x7F) == 0x7F, "CAP_VER 0x%08X: a DVB-T capability bit is missing", cap);
    check((cap >> 16) == (noT2 ? 6u : 7u), "CAP_VER version %u", cap >> 16);
    {
        uint32_t cfg0 = axi_read(R_T2_CFG);
        check(cfg0 == (noT2 ? 0u : 256u << 8), "T2_CFG after reset reads 0x%08X", cfg0);
        axi_write(R_T2_CFG, 0xFFFFFFFFu);
        uint32_t cfg1 = axi_read(R_T2_CFG);
        check(cfg1 == (noT2 ? 0u : 0x001FFFFFu), "T2_CFG written with all ones reads 0x%08X", cfg1);
        axi_write(R_T2_CFG, cfg0);
        // CTRL: bit 16 is stored (with the T2 front end), bits 27:17 are (the CIC decimator of the narrow
        // channels, CAP_VER bit 9), bits 31:28 are not, the low bits are untouched by it
        axi_write(R_SLIDE, 0xFFFFFFFFu);
        uint32_t sl1 = axi_read(R_SLIDE);
        axi_write(R_SLIDE, 0);
        check(sl1 == 0x3FFu && axi_read(R_SLIDE) == 0 && ((cap >> 10) & 1) == 1u, "RX_SLIDE written with all ones reads 0x%08X, CAP_VER bit 10 is %u", sl1, (cap >> 10) & 1);
        axi_write(R_CTRL, 0xFFFF0000u);
        uint32_t c1 = axi_read(R_CTRL);
        axi_write(R_CTRL, 0x00000620u);
        uint32_t c2 = axi_read(R_CTRL);
        axi_write(R_CTRL, 0);
        uint32_t c3 = axi_read(R_CTRL);
        check(c1 == (noT2 ? 0x0FFE0000u : 0x0FFF0000u), "CTRL written with 0xFFFF0000 reads 0x%08X", c1);
        check(((cap >> 9) & 1) == 1u, "CAP_VER bit 9 is %u", (cap >> 9) & 1);
        check(c2 == 0x00000620u && c3 == 0, "CTRL written with 0x620 reads 0x%08X, then with 0 reads 0x%08X", c2, c3);
        settle();
        uint32_t s0 = axi_read(R_T2_STAT), s1 = axi_read(R_T2_PEAK), s2 = axi_read(R_T2_REC), s3 = axi_read(R_T2_DROP);
        check((s0 | s1 | s2 | s3) == 0, "T2 status registers with the core off: 0x%08X 0x%08X 0x%08X 0x%08X", s0, s1, s2, s3);
        printf("registers: T2_CFG reset 0x%08X, all ones -> 0x%08X; CTRL 0xFFFF0000 -> 0x%08X\n", cfg0, cfg1, c1);
    }
    if (fftCfgArg >= 0) axi_write(R_FFT_CFG, (uint32_t)fftCfgArg);

    // ---- a DVB-T pass: HW FEC, code rate search, as tb_dvbt_rx_axi's third part ----
    struct DvbtResult { bool ok; uint32_t okp, badp, fixes, dwords; uint64_t hash; };
    auto dvbt_pass = [&](const char* tag, uint32_t extraCtrl) -> DvbtResult {
        DvbtResult r{};
        std::vector<int16_t> di(dvbtSamples), dq(dvbtSamples);
        for (size_t n = 0; n < dvbtSamples; n++) { di[n] = dvbt[2 * n]; dq[n] = dvbt[2 * n + 1]; }
        uint32_t ctrl = 0x141u | ((uint32_t)dvbtGi << 1) | extraCtrl;   // enable, HW FEC, rate search
        axi_write(R_CTRL, ctrl);
        uint32_t rb = axi_read(R_CTRL);
        settle();
        dma.clear();
        srcI = di.data(); srcQ = dq.data(); srcN = dvbtSamples; srcPos = 0; srcRx2 = false;
        while (srcPos < srcN) step();
        srcN = 0;
        iq_run(64);
        std::vector<uint32_t> words;
        words.swap(dma);
        settle();
        uint32_t st = axi_read(R_STATUS), dw = axi_read(R_DMA);
        r.okp = axi_read(R_TS_OK); r.badp = axi_read(R_TS_BAD); r.fixes = axi_read(R_TS_FIX); r.dwords = dw;
        uint32_t t2s = axi_read(R_T2_STAT), t2r = axi_read(R_T2_REC);
        size_t s47 = 0;
        r.hash = 1469598103934665603ull;
        for (size_t n = 0; n < words.size(); n++) {
            if (n % 47 == 0 && (words[n] & 0xFF) == 0x47) s47++;
            r.hash = (r.hash ^ words[n]) * 1099511628211ull;
        }
        r.ok = ((st >> 16) & 1) && (st & 3) == 3 && !((st >> 26) & 1) && r.okp > 50 && r.badp == 0 && dw == r.okp * 47u &&
               words.size() == dw && s47 * 47 == words.size() && t2s == 0 && t2r == 0 && rb == (noT2 ? ctrl & 0xFFFFu : ctrl);
        printf("dvbt[%s]: gi_locked=%u eq_locked=%u ts_locked=%u rate=%u ok_pkts=%u bad_pkts=%u rs_fixes=%u dwords=%u sync=%zu hash=%016llx\n",
               tag, st & 1, (st >> 1) & 1, (st >> 16) & 1, (st >> 20) & 7, r.okp, r.badp, r.fixes, dw, s47, (unsigned long long)r.hash);
        check(r.ok, "DVB-T pass %s: CTRL 0x%08X read 0x%08X, STATUS 0x%08X, %u packets, %u bad, %u DMA words (%zu seen, %zu sync bytes), "
                    "T2_STAT 0x%08X, T2_REC_COUNT %u", tag, ctrl, rb, st, r.okp, r.badp, dw, words.size(), s47, t2s, t2r);
        return r;
    };

    DvbtResult da{}, db{};
    if (!dvbt.empty()) da = dvbt_pass("A", noT2 ? 0x10000u : 0u);   // without the T2 front end bit 16 must do nothing

    // ---- the T2 signal ----
    long t2Frames = 0;
    size_t tsBytes = 0, tsAt = 0;
    double mer = 0;
    if (!noT2) {
        dvbt2_demod_t* dm = dvbt2_demod_open();
        if (!dm) { fprintf(stderr, "dvbt2_demod_open failed\n"); return 2; }
        std::vector<uint8_t> ts, buf((size_t)188 * 4096);
        long resets0 = fftResets;
        int cfgCount0 = fftCfgCount;
        uint32_t t2cfg = ((uint32_t)p1Gate << 20) | ((uint32_t)cfoAvg << 18) | ((uint32_t)(thr < 0 ? 256 : thr) << 8) | (uint32_t)(uint8_t)(int8_t)icfo;
        if (thr >= 0 || icfo != 0 || cfoAvg || p1Gate) axi_write(R_T2_CFG, t2cfg);
        uint32_t ctrl = 0x10001u | ((uint32_t)gi << 1) | (decim3 ? 0x10u : 0u) | (rx2 ? 0x20u : 0u) |
                        (cicR ? ((uint32_t)(cicR - 1) << 17) | ((uint32_t)cicShift << 23) : 0u);
        if (slide) axi_write(R_SLIDE, (uint32_t)slide & 0x3FFu);
        axi_write(R_CTRL, ctrl);   // from DVB-T (when --dvbt) straight to T2: no soft reset
        uint32_t rbCtrl = axi_read(R_CTRL), rbCfg = axi_read(R_T2_CFG);
        check(rbCtrl == ctrl && rbCfg == t2cfg, "CTRL reads 0x%08X (written 0x%08X), T2_CFG reads 0x%08X (expected 0x%08X)", rbCtrl, ctrl, rbCfg, t2cfg);
        settle();
        if (!dvbt.empty())
            check(fftResets == resets0 + 1 && fftCfgCount > cfgCount0, "the change of mode gave %ld FFT resets and %d configuration words",
                  fftResets - resets0, fftCfgCount - cfgCount0);
        dma.clear();
        srcI = t2i.data(); srcQ = t2q.data(); srcN = t2i.size(); srcPos = 0; srcRx2 = rx2;
        // status polled while the samples run, as the daemon does; the words go to the demodulator in pieces
        uint32_t lastRec = 0, lastP1 = 0, stEnd = 0, t2sEnd = 0, cfoEnd = 0, peakEnd = 0;
        size_t words = 0;
        FILE* fw = wordsPath.empty() ? nullptr : fopen(wordsPath.c_str(), "wb");
        int polls = 0, pollBad = 0;
        bool endRead = false, cfoRead = false;
        // with less averaging CFO_INC follows the last symbols, which are not whole: read it 6 symbols earlier
        const size_t cfoEarly = 3000 + (cfoAvg ? (size_t)(6 * 2560 * (cicR ? 3 * cicR : 1)) : 0);
        auto drain = [&]() {
            size_t got = dvbt2_demod_push(dm, dma.data(), dma.size(), buf.data(), buf.size());
            words += dma.size();
            if (fw) fwrite(dma.data(), 4, dma.size(), fw);
            dma.clear();
            ts.insert(ts.end(), buf.begin(), buf.begin() + (long)got);
            while ((got = dvbt2_demod_push(dm, nullptr, 0, buf.data(), buf.size())) != 0) ts.insert(ts.end(), buf.begin(), buf.begin() + (long)got);
        };
        long nextPoll = iqClocks + 30000;
        while (srcPos < srcN) {
            step();
            if (!cfoRead && srcPos + cfoEarly >= t2Signal) { cfoRead = true; cfoEnd = axi_read(R_CFO); }
            if (!endRead && srcPos >= t2Signal - 3000) {   // near the end of the signal, before the zeros
                endRead = true;
                stEnd = axi_read(R_STATUS); t2sEnd = axi_read(R_T2_STAT); peakEnd = axi_read(R_PEAK);
            }
            if (iqClocks >= nextPoll) {
                nextPoll += 30000;
                uint32_t s = axi_read(R_T2_STAT), rc = axi_read(R_T2_REC);
                if (rc < lastRec || (s >> 16) < lastP1) pollBad++;
                lastRec = rc; lastP1 = s >> 16;
                polls++;
                drain();
            }
        }
        srcN = 0;
        iq_run(8000 + lat);   // the last record leaves the equalizer
        drain();
        settle();
        uint32_t t2s = axi_read(R_T2_STAT), p1peak = axi_read(R_T2_PEAK), rec = axi_read(R_T2_REC), drop = axi_read(R_T2_DROP);
        uint32_t syms = axi_read(R_SYMS), dw = axi_read(R_DMA), st = axi_read(R_STATUS);
        if (fw) fclose(fw);
        const dvbt2_demod_status_t* s = dvbt2_demod_status(dm);
        double cfoEst = (double)(int32_t)cfoEnd / 4294967296.0 * DVBT2_FFT;
        double peakRel = (double)p1peak * 256.0 / (level * level);
        printf("status near the end of the signal: STATUS 0x%08X (gi_locked %u), T2_STAT 0x%08X (frame_sync %u, %u P1), "
               "CFO_INC %+.3f carriers, CORR_PEAK %u\n", stEnd, stEnd & 1, t2sEnd, t2sEnd & 1, t2sEnd >> 16, cfoEst, peakEnd);
        printf("status at the end: T2_STAT 0x%08X (%u P1), T2_P1_PEAK %u (%.0f x mean power), T2_REC_COUNT %u, T2_DROP %u, "
               "SYM_COUNT %u, DMA_WORDS %u (%zu words seen, %ld FFT frames), %d polls\n",
               t2s, t2s >> 16, p1peak, peakRel, rec, drop, syms, dw, words, fftFrames, polls);
        static const char* mods[4] = {"QPSK", "16-QAM", "64-QAM", "256-QAM"};
        static const char* rates[6] = {"1/2", "3/5", "2/3", "3/4", "4/5", "5/6"};
        if (s->locked)
            printf("dvbt2_demod: guard 1/%d, PP%d, %d symbols per frame, PLP %s %s; %u frames (%u bad, %u broken), L1 ok %u failed %u, "
                   "%llu records, %llu stray words, %llu FEC blocks (%llu bad), %.1f dB\n",
                   32 >> s->cfg.gi, s->cfg.pp, s->symbols, mods[s->cfg.plp_mod & 3], rates[s->cfg.plp_cod % 6], s->frames, s->frames_bad,
                   s->frames_broken, s->l1_ok, s->l1_fail, (unsigned long long)s->records, (unsigned long long)s->stray_words,
                   (unsigned long long)s->blocks, (unsigned long long)s->bad_blocks, (double)s->mer_db);
        // status registers
        check((stEnd & 1) == 1, "STATUS near the end of the signal: gi_locked is 0 (0x%08X)", stEnd);
        check((stEnd & 0x00010002u) == 0, "STATUS in T2 mode: eq_locked or ts_locked set (0x%08X)", stEnd);
        check((t2sEnd & 1) == 1, "T2_STAT near the end of the signal: frame_sync is 0 (0x%08X)", t2sEnd);
        check((t2s >> 16) >= (uint32_t)needFrames && (cicR || (t2s >> 16) <= (uint32_t)needFrames + 2), "T2_STAT: %u P1 symbols", t2s >> 16);
        check(cicR || (peakRel > 256 && peakRel < 2000), "T2_P1_PEAK %u is %.0f x the mean power", p1peak, peakRel);
        check(rec >= (uint32_t)needFrames * (cicR ? 24u : 32u) && (uint64_t)rec * DVBT2_RXWORD_RECORD == words && dw == words,
              "T2_REC_COUNT %u, DMA_WORDS %u, %zu words seen on the DMA port", rec, dw, words);
        check(s->records == rec, "dvbt2_demod found %llu records, T2_REC_COUNT is %u", (unsigned long long)s->records, rec);
        printf("P1 detections refused: %u\n", drop >> 16);
        check((drop >> 16) == (p1Gate ? (uint32_t)falseP1.size() : 0u), "%u P1 detections refused, %zu false ones sent", drop >> 16, falseP1.size());
        check((drop & 0xffffu) == 0, "T2_DROP %u", drop & 0xffffu);
        check(syms >= rec && syms <= rec + 2, "SYM_COUNT %u with %u records", syms, rec);
        if (wanderPath.empty()) check(std::fabs(cfoEst - (cfo - icfo)) < (cfoAvg == 3 ? 0.10 : 0.05), "CFO_INC says %+.3f carriers, the offset left after ICFO is %+.3f", cfoEst, cfo - icfo);
        check(peakEnd > 0, "CORR_PEAK is 0");
        check(polls > 3 && pollBad == 0, "%d polls, %d with a counter that went back", polls, pollBad);
        check((st & 0x00010002u) == 0, "STATUS at the end: eq_locked or ts_locked set (0x%08X)", st);
        // the stream
        check(s->locked == 1, "dvbt2_demod did not find the mode (L1 ok %u, failed %u)", s->l1_ok, s->l1_fail);
        check((long)s->frames >= needFrames, "%u frames decoded, %d needed", s->frames, needFrames);
        check(s->frames_bad == 0 && s->frames_broken == 0 && s->bad_blocks == 0 && s->crc_errors == 0 && s->bad_headers == 0,
              "%u bad frames, %u broken, %llu bad FEC blocks, %llu CRC errors", s->frames_bad, s->frames_broken,
              (unsigned long long)s->bad_blocks, (unsigned long long)s->crc_errors);
        check(s->stray_words == 0, "%llu words outside a record", (unsigned long long)s->stray_words);
        check(s->locked && s->cfg.gi == gi, "L1 says guard interval %d, CTRL has %d", s->cfg.gi, gi);
        check(!refPath.empty(), "no --ref");
        if (!refPath.empty()) {
            auto ref = load<uint8_t>(refPath);
            size_t probeLen = std::min<size_t>(ts.size(), 564), where = ref.size(), bad = 0;
            for (size_t o = 0; probeLen && o + probeLen <= ref.size(); o++)
                if (memcmp(&ref[o], ts.data(), probeLen) == 0) { where = o; break; }
            if (where == ref.size()) check(false, "the %zu bytes of transport stream do not occur in %s", ts.size(), refPath.c_str());
            else {
                size_t cmp = std::min(ts.size(), ref.size() - where);
                for (size_t i = 0; i < cmp; i++) bad += ts[i] != ref[where + i];
                check(bad == 0 && cmp == ts.size(), "transport stream: %zu of %zu bytes differ from the transmitter's input", bad, cmp);
                tsAt = where;
            }
            check(ts.size() % 188 == 0 && ts.size() >= 188, "%zu bytes of transport stream", ts.size());
        }
        t2Frames = (long)s->frames; tsBytes = ts.size(); mer = (double)s->mer_db;
        dvbt2_demod_close(dm);
    }

    // ---- DVB-T again: only CTRL is written ----
    if (!dvbt.empty() && !noT2) {
        long resets0 = fftResets;
        db = dvbt_pass("B", 0);
        check(fftResets == resets0 + 1, "the change back to DVB-T gave %ld FFT resets", fftResets - resets0);
        printf("DVB-T after T2 against DVB-T before: %s\n",
               da.hash == db.hash && da.okp == db.okp ? "the same packets, bit for bit" : "not the same words (both locked and clean: see the checks)");
    }
    {
        axi_write(R_CTRL, 0);
        settle();
        uint32_t s0 = axi_read(R_T2_STAT), s2 = axi_read(R_T2_REC), s3 = axi_read(R_T2_DROP);
        check((s0 | s2 | s3) == 0, "T2 status registers after enable = 0: 0x%08X %u %u", s0, s2, s3);
    }

    if (fail) printf("VERDICT: FAIL\n");
    else if (noT2)
        printf("VERDICT: PASS  no T2 front end: CAP_VER 0x%08X, CTRL[16] and 0x4C..0x5C read 0%s\n", cap,
               dvbt.empty() ? "" : "; DVB-T decodes with CTRL[16] written as 1");
    else {
        char sw[160] = "";
        if (!dvbt.empty())
            snprintf(sw, sizeof sw, "; DVB-T before %u packets, after %u packets, 0 bad%s", da.okp, db.okp,
                     da.hash == db.hash ? " (the same words)" : "");
        printf("VERDICT: PASS  %ld frames, %zu TS bytes equal the transmitter's (from its byte %zu), noise %.1f dB below the cells; "
               "registers consistent%s\n", t2Frames, tsBytes, tsAt, mer, sw);
    }
    dut->final();
    delete dut;
    return fail ? 1 : 0;
}
