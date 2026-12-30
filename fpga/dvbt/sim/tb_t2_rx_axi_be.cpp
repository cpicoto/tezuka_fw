// Verilator bench of the DVB-T2 hardware receive back end behind the AXI wrapper: rtl/dvbt_rx_axi.v
// built with ENABLE_T2_BE = 1 (docs/t2_rx_back_end.md, section 8): T2_BE_CTRL 0x60, T2_BE_FRAME 0x64,
// T2_BE_CELLS 0x68, T2_BE_STAT 0x6C, T2_BE_SLOPE 0x70, T2_BE_GAIN 0x74, T2_BE_RECS 0x78, CAP_VER bit 8.
//
// Four clocks that are not locked to each other: the sample clock, the AXI clock (2.2 per sample
// clock), the decoder clock dclk (14.6 per sample clock: 100 MHz against 48/7 MS/s) and the HW FEC
// clock of DVB-T. The 2K FFT is a model in the bench, as in tb_t2_rx_axi.cpp.
//
// The bench is the driver and the software behind the DMA, the way the receive daemon has to do it:
//   - T2 mode on (CTRL), symbol records come: it decodes L1 from the records of the P2 symbols
//     (dvbt2_rxword_equalize, dvbt2_rx_l1), works out the back end's configuration (as onP2 of
//     tb_t2_rx_be.cpp), writes T2_BE_FRAME, T2_BE_CELLS, then T2_BE_CTRL with enable, while the
//     samples run;
//   - from then on it takes the stream apart by the record headers (0xD2E symbol records, 0xD2B FEC
//     block and frame records), does BCH, BB de-scrambling and de-framing on the FEC block records
//     and compares the transport stream with the transmitter's input;
//   - it polls the status registers while the samples run.
// Symbol records that are not handled by the hardware (before enable, after it is cleared, a core
// without the back end) go through the software chain (dvbt2_rx_frame), also to a transport stream.
//
//   tb T2.cf32 --ref IN.ts --gi G [--snr dB] [--sfo ppm] [--cfo carriers] [--icfo N] [--frames N]
//      [--iters N] [--dclk H] [--nofwd] [--seq [--rewrite] [--delay N]]
//      [--dvbt DVBT.cs16 [--dvbt-gi g] [--dvbt-samples N]] [--idle] [--no-be]
//
//   --frames  T2 frames the hardware must decode (default 3 of the 5 in the signals of run_checks.sh:
//             one goes to the guard interval lock, one to L1)
//   --iters   LDPC iteration limit written to T2_BE_CTRL (default: its reset value, checked to be 22)
//   --dclk    half period of dclk in units of 1/292 sample clock (default 10: 14.6 decoder clocks
//             per sample clock; 17: 8.6; 7: 20.9)
//   --nofwd   T2_BE_CTRL[1] = 0 when the back end is enabled: no P2 records in its stream
//   --seq     the sequence in one run: symbol records until the software chain has decoded a frame,
//             back end enabled for --frames frames, back end disabled (T2_BE_CTRL = 0), symbol
//             records again until the software chain has decoded another frame; no record cut at
//             either change. With --dvbt a DVB-T signal (HW FEC) is received after that, writing
//             CTRL only, and must lock with no bad packet.
//   --rewrite with --seq: after the --frames frames T2_BE_CTRL is written with another iteration
//             limit and enable still 1 (a change of configuration on a running back end): the core
//             must take it down and start it again by itself, and one more frame must decode
//   --delay   with --seq: sample clocks between the moment the bench decides to write and the
//             write (default 0: the writes then fall right after a record; 900 puts them in the
//             middle of one). The enable write waits 1600 more: its moment is the end of a frame,
//             and the P1 symbol that follows has no record.
//   --idle    the back end is never enabled: all symbol records, decoded in software. Prints the
//             number of DMA words and a hash of them ("dma: ...").
//   --no-be   for a core built with ENABLE_T2_BE = 0: CAP_VER bit 8 must be 0, 0x60..0x78 must read 0
//             whatever is written; then as --idle. The "dma:" lines of the two must be equal.
//
// Run it in fpga/dvbt/rtl (the back end reads its .mem files from the working directory).
// Exit code 0 and "VERDICT: PASS" when all holds.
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

#include "dect2/t2fec.h"
#include "dvbt2_rx.h"
#include "dvbt2_rxword.h"
#include "t2_be_model.h"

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

// y[n] = x(n * ratio), Kaiser-windowed sinc over 48 input samples (as tb_t2_rx_core.cpp)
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

enum : uint32_t {
    R_CTRL = 0x00, R_MAGIC = 0x04, R_STATUS = 0x08, R_DMA = 0x18, R_CAP = 0x20, R_TS_OK = 0x24, R_TS_BAD = 0x28, R_TS_FIX = 0x2C,
    R_T2_CFG = 0x4C, R_T2_STAT = 0x50, R_T2_REC = 0x58, R_T2_DROP = 0x5C,
    R_BE_CTRL = 0x60, R_BE_FRAME = 0x64, R_BE_CELLS = 0x68, R_BE_STAT = 0x6C, R_BE_SLOPE = 0x70, R_BE_GAIN = 0x74, R_BE_RECS = 0x78,
    R_SLIDE = 0x7C
};

// The software chain on symbol records: tb_t2_rx_core.cpp's, without its extra checks
struct SwChain {
    dvbt2_frame_t* probe;
    dvbt2_rx_t* rx = nullptr;
    const dvbt2_frame_t* f = nullptr;
    dvbt2_cfg_t cfg;
    dvbt2_l1_info_t li;
    std::vector<dvbt2_cf> p2, cells, car;
    std::vector<uint8_t> csi, ts;
    int expectSym = -1, frames = 0;
    bool frameOk = false;
    size_t got = 0;
    double noiseSum = 0;
    long noisePilots = 0, l1Fail = 0, blocks = 0, badBlocks = 0, crcErr = 0, badHdr = 0, openErr = 0;
    float theta = 0;
    explicit SwChain(dvbt2_frame_t* pr) : probe(pr), p2((size_t)DVBT2_N_P2 * DVBT2_C_P2), car(DVBT2_K_TOTAL), csi(DVBT2_K_TOTAL) {
        memset(&cfg, 0, sizeof cfg);
        memset(&li, 0, sizeof li);
    }
    ~SwChain() { if (rx) dvbt2_rx_close(rx); }
    void handle(const uint32_t* r) {
        dvbt2_rxword_info_t info;
        if (dvbt2_rxword_unpack(r, car.data(), csi.data(), &info)) return;
        int sym = info.sym;
        if (sym == 0) { expectSym = 0; frameOk = true; got = 0; noiseSum = 0; noisePilots = 0; theta = 0; }
        if (sym != expectSym) frameOk = false;
        expectSym = sym + 1;
        if (!frameOk) return;
        const dvbt2_frame_t* lay = f ? f : probe;
        if (sym >= DVBT2_N_P2 && (!f || sym >= f->symbols)) return;
        double noise = 0;
        int np = dvbt2_rxword_equalize(lay, sym, car.data(), csi.data(), &theta, nullptr, &noise);
        if (sym < DVBT2_N_P2) {
            dvbt2_symbol_cells(lay, sym, car.data(), &p2[(size_t)sym * DVBT2_C_P2]);
            if (sym != DVBT2_N_P2 - 1) return;
            if (!rx) {
                if (dvbt2_rx_l1(p2.data(), 0.05f, &cfg, &li)) { l1Fail++; frameOk = false; return; }
                int err = 0;
                rx = dvbt2_rx_open(&cfg, &err);
                if (!rx) { openErr++; frameOk = false; return; }
                f = dvbt2_rx_layout(rx);
                cells.resize((size_t)f->frame_cells);
            }
            memcpy(cells.data(), p2.data(), sizeof(dvbt2_cf) * p2.size());
            got = p2.size();
            return;
        }
        got += (size_t)dvbt2_symbol_cells(f, sym, car.data(), &cells[got]);
        noiseSum += noise; noisePilots += np;
        if (sym != f->symbols - 1) return;
        float n0 = dvbt2_rxword_n0(noiseSum, noisePilots, 0.01f);
        size_t fb = (size_t)dvbt2_rx_frame_bytes(rx);
        ts.resize(ts.size() + fb);
        dvbt2_rx_stats_t st;
        dvbt2_rx_frame(rx, cells.data(), n0, &ts[ts.size() - fb], &st);
        blocks += st.blocks; badBlocks += st.bad_blocks; crcErr += st.crc_errors; badHdr += st.bad_headers;
        frames++;
        frameOk = false;
    }
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 2) { fprintf(stderr, "usage: tb T2.cf32 --ref IN.ts --gi G [options], see the source\n"); return 2; }
    std::string in = argv[1], refPath, dvbtPath;
    int gi = 0, icfo = 0, needFrames = 3, itersArg = -1, hD = 10, dvbtGi = 0, delay = 0;
    size_t dvbtSamples = 400000;
    double snr = 1e9, cfo = 0, sfo = 0, level = 400;
    bool seq = false, idle = false, noBe = false, noFwd = false, rewrite = false;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return std::string(argv[++i]); };
        if (a == "--ref") refPath = val();
        else if (a == "--gi") gi = atoi(val().c_str()) & 3;
        else if (a == "--snr") snr = atof(val().c_str());
        else if (a == "--sfo") sfo = atof(val().c_str());
        else if (a == "--cfo") cfo = atof(val().c_str());
        else if (a == "--icfo") icfo = atoi(val().c_str());
        else if (a == "--frames") needFrames = atoi(val().c_str());
        else if (a == "--iters") itersArg = atoi(val().c_str()) & 63;
        else if (a == "--dclk") hD = atoi(val().c_str());
        else if (a == "--dvbt") dvbtPath = val();
        else if (a == "--dvbt-gi") dvbtGi = atoi(val().c_str()) & 3;
        else if (a == "--dvbt-samples") dvbtSamples = strtoull(val().c_str(), nullptr, 10);
        else if (a == "--nofwd") noFwd = true;
        else if (a == "--seq") seq = true;
        else if (a == "--rewrite") rewrite = true;
        else if (a == "--delay") delay = atoi(val().c_str());
        else if (a == "--idle") idle = true;
        else if (a == "--no-be") noBe = true;
        else if (a[0] == '+') continue;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    if (hD < 1) hD = 1;
    const bool useBe = !idle && !noBe;
    int fail = 0;
    auto check = [&](bool cond, const char* fmt, auto... args) {
        if (cond) return;
        printf("FAIL  ");
        printf(fmt, args...);
        printf("\n");
        fail++;
    };

    // ---- the T2 signal and its impairments (as tb_t2_rx_be.cpp: same noise seed, same level) ----
    std::vector<int16_t> t2i, t2q;
    {
        auto src = load<dvbt2_cf>(in);
        std::vector<cd> x(src.size());
        for (size_t n = 0; n < src.size(); n++) x[n] = cd(src[n].re, src[n].im);
        if (sfo != 0) x = resample(x, 1.0 + sfo * 1e-6);
        double p = 0;
        for (auto& v : x) p += std::norm(v);
        p /= (double)x.size();
        if (cfo != 0)
            for (size_t n = 0; n < x.size(); n++) x[n] *= std::polar(1.0, 2.0 * M_PI * cfo * (double)n / DVBT2_FFT);
        if (snr < 1e8) {
            std::mt19937 rng(4321);
            std::normal_distribution<double> g(0.0, std::sqrt(0.5 * p * std::pow(10.0, -snr / 10.0)));
            for (auto& v : x) v += cd(g(rng), g(rng));
        }
        double sc = level / std::sqrt(p);
        t2i.assign(x.size() + 30000, 0);
        t2q.assign(x.size() + 30000, 0);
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
    std::vector<uint8_t> ref;
    if (!refPath.empty()) ref = load<uint8_t>(refPath);

    // ---- the core, its four clocks, the FFT model, the DMA ----
    auto* dut = new Vdvbt_rx_axi;
    dut->s_axi_aclk = 0; dut->iq_clk = 0; dut->fec_clk_sim = 0;
#ifndef TB_NO_DCLK
    dut->dclk = 0;
#endif
    dut->s_axi_aresetn = 0; dut->iq_rst_n = 0;
    dut->s_axi_awaddr = 0; dut->s_axi_awvalid = 0; dut->s_axi_wdata = 0; dut->s_axi_wstrb = 0; dut->s_axi_wvalid = 0;
    dut->s_axi_bready = 0; dut->s_axi_araddr = 0; dut->s_axi_arvalid = 0; dut->s_axi_rready = 0;
    dut->strobe_in = 0; dut->re_in = 0; dut->im_in = 0; dut->re2_in = 0; dut->im2_in = 0;
    dut->m_axis_fft_cfg_tready = 1; dut->m_axis_fft_tready = 1;
    dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tdata = 0; dut->s_axis_fft_tlast = 0;

    // half periods in time units: sample clock 146, AXI clock 66 (2.2x), HW FEC clock 73 (2x, as
    // tb_t2_rx_axi; only DVB-T uses it), decoder clock 10 (14.6x). A core without the back end
    // does not use dclk: it is left alone then.
    const uint64_t hIq = 146, hAxi = 66, hFec = dvbtPath.empty() ? 1460 : 73, hDec = noBe ? (uint64_t)1 << 60 : (uint64_t)hD;
    uint64_t nIq = hIq, nAxi = 23, nFec = 37, nDec = 3;
    long iqClocks = 0;

    const int16_t *srcI = nullptr, *srcQ = nullptr;   // samples being fed, one per sample clock
    size_t srcN = 0, srcPos = 0;

    std::vector<cd> fftIn;
    fftIn.reserve(DVBT2_FFT);
    struct Beat { uint32_t data; bool last; long at; };
    std::deque<Beat> fftOut;
    int fftCfgWord = -1;
    long fftResets = 0;
    bool fftInReset = true;
    std::vector<uint32_t> dma;   // words of the DMA port since the last clear

    // one event: every clock whose edge is due toggles. Returns bit 0 = sample clock rose, bit 1 = AXI clock rose.
    auto step = [&]() -> int {
        uint64_t t = std::min(std::min(nIq, nDec), std::min(nAxi, nFec));
        int rose = 0;
        bool iqRise = false;
        if (nIq == t) { nIq += hIq; iqRise = !dut->iq_clk; dut->iq_clk = !dut->iq_clk; }
        if (nAxi == t) { nAxi += hAxi; if (!dut->s_axi_aclk) rose |= 2; dut->s_axi_aclk = !dut->s_axi_aclk; }
        if (nFec == t) { nFec += hFec; dut->fec_clk_sim = !dut->fec_clk_sim; }
#ifndef TB_NO_DCLK
        if (nDec == t) { nDec += hDec; dut->dclk = !dut->dclk; }
#else
        if (nDec == t) nDec += hDec;
#endif
        if (iqRise) {
            rose |= 1;
            if (dut->m_axis_fft_cfg_tvalid) fftCfgWord = dut->m_axis_fft_cfg_tdata;
            if (!dut->fft_aresetn) {
                if (!fftInReset) fftResets++;
                fftInReset = true;
                fftIn.clear(); fftOut.clear();
            } else fftInReset = false;
            if (srcPos < srcN) {
                dut->strobe_in = 1;
                dut->re_in = (uint16_t)srcI[srcPos]; dut->im_in = (uint16_t)srcQ[srcPos];
                srcPos++;
            } else {
                dut->strobe_in = 0; dut->re_in = 0; dut->im_in = 0;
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
                        int sh = 0;   // scaling schedule of the xfft configuration word: 2 bits per radix-4 stage
                        for (int s = 0; s < 6; s++) sh += (fftCfgWord >> (1 + 2 * s)) & 3;
                        double div = (double)(1 << sh);
                        fft2048(fftIn);
                        for (int k = 0; k < DVBT2_FFT; k++) {
                            uint32_t re = (uint16_t)sat16(fftIn[(size_t)k].real() / div), im = (uint16_t)sat16(fftIn[(size_t)k].imag() / div);
                            fftOut.push_back({(im << 16) | re, k == DVBT2_FFT - 1, iqClocks + 1});
                        }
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
    printf("MAGIC 0x%08X, CAP_VER 0x%08X (T2 front end: %s, T2 back end: %s)\n", magic, cap, (cap >> 7) & 1 ? "yes" : "no", (cap >> 8) & 1 ? "yes" : "no");
    check(magic == 0x44564254, "MAGIC 0x%08X", magic);
    check(((cap >> 8) & 1) == (noBe ? 0u : 1u), "CAP_VER bit 8 is %u", (cap >> 8) & 1);
    check((cap & 0xFF) == 0xFF, "CAP_VER 0x%08X: an earlier capability bit is missing", cap);
    check((cap >> 16) == (noBe ? 7u : 8u), "CAP_VER version %u", cap >> 16);
    const uint32_t beCtrlReset = noBe ? 0u : 0x1602u;   // p2_fwd = 1, max_iter = 22
    {
        uint32_t r0 = axi_read(R_BE_CTRL), r1 = axi_read(R_BE_FRAME), r2 = axi_read(R_BE_CELLS);
        check(r0 == beCtrlReset && r1 == 0 && r2 == 0, "after reset T2_BE_CTRL 0x%08X, T2_BE_FRAME 0x%08X, T2_BE_CELLS 0x%08X", r0, r1, r2);
        // the receiver is off: enable must not stick, everything else is stored
        for (uint32_t a = R_BE_CTRL; a <= R_SLIDE; a += 4) axi_write(a, 0xFFFFFFFFu);
        uint32_t w0 = axi_read(R_BE_CTRL), w1 = axi_read(R_BE_FRAME), w2 = axi_read(R_BE_CELLS);
        check(w0 == (noBe ? 0u : 0x3F02u) && w1 == (noBe ? 0u : 0x0FFF03FFu) && w2 == (noBe ? 0u : 0xFFFFFFFFu),
              "written with all ones: T2_BE_CTRL 0x%08X, T2_BE_FRAME 0x%08X, T2_BE_CELLS 0x%08X", w0, w1, w2);
        const uint32_t sl = axi_read(R_SLIDE);     // the input shift, not of the back end: back to none
        axi_write(R_SLIDE, 0);
        check(sl == 0x3FFu && ((cap >> 10) & 1) == 1u, "RX_SLIDE written with all ones reads 0x%08X, CAP_VER bit 10 is %u", sl, (cap >> 10) & 1);
        settle();
        uint32_t s[5];
        for (int k = 0; k < 5; k++) s[k] = axi_read(R_BE_STAT + 4 * (uint32_t)k);
        check((s[0] | s[1] | s[2] | s[3] | s[4]) == 0, "0x6C..0x7C with the receiver off: 0x%08X 0x%08X 0x%08X 0x%08X 0x%08X", s[0], s[1], s[2], s[3], s[4]);
        axi_write(R_BE_FRAME, 0); axi_write(R_BE_CELLS, 0); axi_write(R_BE_CTRL, beCtrlReset);
        // enable sticks only in T2 mode with the receiver on, and goes with soft reset, a change of mode, enable = 0
        uint32_t e[6];
        axi_write(R_CTRL, 0x10001u); axi_write(R_BE_CTRL, beCtrlReset | 1); e[0] = axi_read(R_BE_CTRL);
        iq_run(150);   // the reset of the mode change, the sequencer's wait, the status snapshot
        uint32_t armed = axi_read(R_BE_STAT);
        axi_write(R_CTRL, 0x10009u); e[1] = axi_read(R_BE_CTRL);                                      // soft reset
        axi_write(R_BE_CTRL, beCtrlReset | 1); e[2] = axi_read(R_BE_CTRL);                            // not while in soft reset
        axi_write(R_CTRL, 0x10001u); axi_write(R_BE_CTRL, beCtrlReset | 1);
        axi_write(R_CTRL, 0x00001u); e[3] = axi_read(R_BE_CTRL);                                      // to DVB-T
        axi_write(R_BE_CTRL, beCtrlReset | 1); e[4] = axi_read(R_BE_CTRL);                            // not in DVB-T
        axi_write(R_CTRL, 0x10001u); axi_write(R_BE_CTRL, beCtrlReset | 1);
        axi_write(R_CTRL, 0); e[5] = axi_read(R_BE_CTRL);                                             // receiver off
        check(e[0] == (beCtrlReset | (noBe ? 0u : 1u)), "T2_BE_CTRL[0] set in T2 mode reads 0x%08X", e[0]);
        for (int k = 1; k < 6; k++) check(e[k] == beCtrlReset, "T2_BE_CTRL reads 0x%08X where enable must have gone (case %d)", e[k], k);
        check((armed & 3) == (noBe ? 0u : 3u), "T2_BE_STAT 0x%08X with enable set and no signal (armed and active expected)", armed);
        settle();
        uint32_t st = axi_read(R_BE_STAT);
        check((st & 0xF) == 0, "T2_BE_STAT 0x%08X with the receiver off", st);
        printf("registers: T2_BE_CTRL reset 0x%08X, all ones 0x%08X, T2_BE_FRAME all ones 0x%08X; enable is cleared by soft reset, mode change, receiver off\n",
               r0, w0, w1);
    }

    // ---- the software behind the stream ----
    static dvbt2_frame_t probe;
    dvbt2_rxword_probe(&probe);
    SwChain* sw[2] = {new SwChain(&probe), new SwChain(&probe)};   // before the back end is enabled, after it is disabled
    enum { SW0, BE, SW1 } era = SW0;
    dvbt2_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    bool unsupported = false, enabled = false, leaving = false, beStrict = false;
    size_t beStrictFrom = 0, swStrictFrom = 0;
    dect2::PlpFec fec;
    dect2::FecDims dims{};
    int dfl = 0, pktPos = -1, blocksPerFrame = 0, maxIter = itersArg < 0 ? 22 : itersArg;
    bool haveCrc = false;
    uint8_t crc = 0, crcTab[256];
    for (int v = 0; v < 256; v++) {
        unsigned c = (unsigned)v;
        for (int k = 0; k < 8; k++) c = (c & 0x80) ? ((c << 1) ^ 0xD5) : (c << 1);
        crcTab[v] = (uint8_t)c;
    }
    std::vector<std::vector<uint8_t>> tsHw(1);   // one part per start of the back end
    bool rearmed = false, rearmWait = false;
    long blocksPart = 0, frameRecsPart = 0;      // since the back end was last started (T2_BE_RECS)
    long blocks = 0, badBlocks = 0, notOk = 0, iters = 0, ovrBlocks = 0, bchFixed = 0, badHdr = 0, packets = 0, crcErr = 0;
    long framesOk = 0, framesBroken = 0, badRecords = 0, seqErr = 0, stray = 0, symRecords = 0, lateSym = 0;
    long dataSymInBe = 0, beOutside = 0, p2Fwd = 0, p2FwdL1 = 0, p2FwdL1Fail = 0;
    int lastBlk = -1, lastFrame = -1, p2Expect = -1;
    double n0Sum = 0;
    float p2Theta = 0;
    std::vector<dvbt2_cf> p2c((size_t)DVBT2_N_P2 * DVBT2_C_P2), car(DVBT2_K_TOTAL);
    std::vector<uint8_t> csi(DVBT2_K_TOTAL);
    uint64_t dmaHash = 1469598103934665603ull;

    auto onBlock = [&](const std::vector<uint32_t>& r) {
        const int k = (int)(r[1] & 0x3fff), blk = (int)(r[0] & 0x3ff), frame = (int)(r[1] >> 24);
        if (!enabled || k != dims.kLdpc || (int)((r[1] >> 14) & 3) != cfg.plp_mod || (int)((r[1] >> 16) & 7) != cfg.plp_cod) { badRecords++; return; }
        if (rearmWait && frame == 0 && blk == 0) {
            // the first block after the back end was started again: its counters and the stream start anew
            rearmWait = false; rearmed = true;
            lastFrame = -1; pktPos = -1; haveCrc = false; crc = 0; blocksPart = 0; frameRecsPart = 0;
            tsHw.emplace_back();
        }
        blocks++; blocksPart++;
        if (!((r[0] >> 17) & 1)) notOk++;
        if ((r[0] >> 16) & 1) ovrBlocks++;
        iters += (r[0] >> 10) & 0x3f;
        if (lastFrame >= 0 && !(frame == lastFrame && blk == lastBlk + 1) && !(frame == ((lastFrame + 1) & 0xff) && blk == 0)) seqErr++;
        lastFrame = frame; lastBlk = blk;
        std::vector<uint8_t> cw((size_t)k);
        for (int i = 0; i < k; i++) cw[(size_t)i] = (uint8_t)((r[2 + (size_t)(i / 32)] >> (8 * ((i / 8) % 4) + 7 - (i % 8))) & 1);
        // from here on: the tail of dvbt2_rx_frame (app/dvbt/src/dvbt2_rx.cpp), as in tb_t2_rx_be.cpp
        const int fixed = dect2::bchFor(fec).decode(cw);
        if (fixed > 0) bchFixed += fixed;
        const bool good = fixed >= 0;
        if (!good) badBlocks++;
        const uint8_t* prbs = dect2::bbRandomiser();
        for (int i = 0; i < dims.kBch; i++) cw[(size_t)i] ^= prbs[i];
        dect2::BbHeader h;
        const bool hdr = dect2::parseBbHeader(cw.data(), h) && !h.hem && h.dfl == dfl && h.syncd % 8 == 0 && h.syncd < 1504;
        if (good && !hdr) badHdr++;
        if (good && hdr) {
            const int want = h.syncd ? 188 - h.syncd / 8 : 0;
            if (want != pktPos) { pktPos = want; haveCrc = false; crc = 0; }
        }
        const uint8_t* bits = cw.data() + 80;
        for (int i = 0; i < dfl / 8; i++) {
            unsigned byte = 0;
            for (int b = 0; b < 8; b++) byte = (byte << 1) | bits[i * 8 + b];
            if (pktPos == 0) {
                if (haveCrc) { packets++; if (byte != crc) crcErr++; }
                byte = 0x47; crc = 0; haveCrc = true;
            } else if (pktPos > 0) crc = crcTab[crc ^ byte];
            if (pktPos >= 0 && ++pktPos == 188) pktPos = 0;
            tsHw.back().push_back((uint8_t)byte);
        }
    };
    auto onFrame = [&](const std::vector<uint32_t>& r) {
        frameRecsPart++;
        if ((r[0] >> 17) & 1) { framesBroken++; return; }
        const double sum = (double)r[1] + 4294967296.0 * (double)(r[2] >> 30), pil = (double)(r[2] & 0xfffff);
        const double n0 = pil > 0 ? sum / pil / 2.0 / (512.0 * 512.0) : 0;
        n0Sum += n0;
        printf("frame record %d: %ld FEC blocks so far, noise %.1f dB below the cells (%d pilots)\n", (int)(r[0] & 0xff), blocks,
               n0 > 0 ? -10.0 * std::log10(2.0 * n0) : 0.0, (int)pil);
        framesOk++;
    };
    // a P2 record that the back end passed on: L1 must still decode from the eight of a frame
    auto onFwdP2 = [&](const std::vector<uint32_t>& r) {
        dvbt2_rxword_info_t info;
        if (dvbt2_rxword_unpack(r.data(), car.data(), csi.data(), &info) || !info.is_p2) { badRecords++; return; }
        p2Fwd++;
        if (info.sym == 0) { p2Expect = 0; p2Theta = 0; }
        if (info.sym != p2Expect) { p2Expect = -1; return; }
        p2Expect++;
        double noise = 0;
        dvbt2_rxword_equalize(&probe, info.sym, car.data(), csi.data(), &p2Theta, nullptr, &noise);
        dvbt2_symbol_cells(&probe, info.sym, car.data(), &p2c[(size_t)info.sym * DVBT2_C_P2]);
        if (info.sym != DVBT2_N_P2 - 1) return;
        dvbt2_cfg_t c2;
        dvbt2_l1_info_t li;
        if (dvbt2_rx_l1(p2c.data(), 0.05f, &c2, &li) == 0 && c2.plp_mod == cfg.plp_mod && c2.plp_cod == cfg.plp_cod && c2.pp == cfg.pp) p2FwdL1++;
        else p2FwdL1Fail++;
    };

    // the stream taken apart by the record headers
    std::vector<uint32_t> rec;
    size_t parsed = 0, recStart = 0, need = 0;
    auto parse = [&]() {
        for (; parsed < dma.size(); parsed++) {
            const uint32_t w = dma[parsed];
            dmaHash = (dmaHash ^ w) * 1099511628211ull;
            if (rec.empty()) {
                const uint32_t mg = w >> 20, type = (w >> 18) & 3;
                if (mg == 0xD2E && ((w >> 17) & 7) == 0) need = DVBT2_RXWORD_RECORD;
                else if (mg == 0xD2B && type == 1) need = 0;        // known with the second word
                else if (mg == 0xD2B && type == 2) need = 3;
                else { stray++; continue; }
                recStart = parsed;
            }
            rec.push_back(w);
            if (rec.size() == 2 && need == 0) {
                const size_t k = w & 0x3fff;
                if (k < 7200 || k > 13320) { badRecords++; rec.clear(); continue; }
                need = 2 + (k + 31) / 32;
            }
            if (rec.size() != need) continue;
            // whose record it is: the back end's stream from the enable write to the read that saw it inactive again
            const bool inBe = era == BE || (era == SW1 && recStart < swStrictFrom);
            if ((rec[0] >> 20) == 0xD2E) {
                symRecords++;
                const bool isP2 = (rec[0] >> 16) & 1;
                if (!inBe) sw[era == SW0 ? 0 : 1]->handle(rec.data());
                else if (beStrict && recStart >= beStrictFrom && !leaving && era == BE) {
                    if (isP2) onFwdP2(rec); else dataSymInBe++;
                } else lateSym++;                                   // between the write and the change of the stream
            } else if (!inBe) beOutside++;
            else if (((rec[0] >> 18) & 3) == 1) onBlock(rec);
            else onFrame(rec);
            rec.clear();
        }
    };

    // ---- a DVB-T pass: HW FEC, code rate search, as tb_t2_rx_axi ----
    auto dvbt_pass = [&](const char* tag) {
        std::vector<int16_t> di(dvbtSamples), dq(dvbtSamples);
        for (size_t n = 0; n < dvbtSamples; n++) { di[n] = dvbt[2 * n]; dq[n] = dvbt[2 * n + 1]; }
        long resets0 = fftResets;
        uint32_t ctrl = 0x141u | ((uint32_t)dvbtGi << 1);   // enable, HW FEC, rate search
        axi_write(R_CTRL, ctrl);
        uint32_t rb = axi_read(R_CTRL), beRb = axi_read(R_BE_CTRL);
        settle();
        dma.clear(); parsed = 0; rec.clear();
        srcI = di.data(); srcQ = dq.data(); srcN = dvbtSamples; srcPos = 0;
        while (srcPos < srcN) step();
        srcN = 0;
        iq_run(64);
        std::vector<uint32_t> words;
        words.swap(dma);
        settle();
        uint32_t st = axi_read(R_STATUS), dw = axi_read(R_DMA), okp = axi_read(R_TS_OK), badp = axi_read(R_TS_BAD), fixes = axi_read(R_TS_FIX);
        uint32_t t2s = axi_read(R_T2_STAT), t2r = axi_read(R_T2_REC), bes = axi_read(R_BE_STAT);
        size_t s47 = 0;
        uint64_t hash = 1469598103934665603ull;
        for (size_t n = 0; n < words.size(); n++) {
            if (n % 47 == 0 && (words[n] & 0xFF) == 0x47) s47++;
            hash = (hash ^ words[n]) * 1099511628211ull;
        }
        bool ok = ((st >> 16) & 1) && (st & 3) == 3 && !((st >> 26) & 1) && okp > 50 && badp == 0 && dw == okp * 47u &&
                  words.size() == dw && s47 * 47 == words.size() && t2s == 0 && t2r == 0 && rb == ctrl && (beRb & 1) == 0 && (bes & 3) == 0;
        printf("dvbt[%s]: gi_locked=%u eq_locked=%u ts_locked=%u rate=%u ok_pkts=%u bad_pkts=%u rs_fixes=%u dwords=%u sync=%zu hash=%016llx\n",
               tag, st & 1, (st >> 1) & 1, (st >> 16) & 1, (st >> 20) & 7, okp, badp, fixes, dw, s47, (unsigned long long)hash);
        check(ok, "DVB-T pass %s: CTRL 0x%08X read 0x%08X, STATUS 0x%08X, %u packets, %u bad, %u DMA words (%zu seen, %zu sync bytes), "
                  "T2_STAT 0x%08X, T2_REC_COUNT %u, T2_BE_CTRL 0x%08X, T2_BE_STAT 0x%08X", tag, ctrl, rb, st, okp, badp, dw, words.size(), s47, t2s, t2r, beRb, bes);
        check(fftResets == resets0 + 1, "the change to DVB-T gave %ld FFT resets", fftResets - resets0);
        return okp;
    };

    // ---- the T2 signal ----
    if (icfo != 0) axi_write(R_T2_CFG, (256u << 8) | (uint32_t)(uint8_t)(int8_t)icfo);
    const uint32_t t2ctrl = 0x10001u | ((uint32_t)gi << 1);
    axi_write(R_CTRL, t2ctrl);
    settle();
    dma.clear(); parsed = 0;
    srcI = t2i.data(); srcQ = t2q.data(); srcN = t2i.size(); srcPos = 0;

    const uint32_t beCtrlRun = (noFwd ? 0u : 2u) | ((uint32_t)maxIter << 8);
    uint32_t beFrameW = 0, beCellsW = 0;
    long enableAt = -1, activeAfter = -1, activeFirst = -1, disableAt = -1, inactiveAfter = -1, nextCheck = 0, nextPoll = 30000;
    uint32_t stRun = 0, slopeRun = 0, gainRun = 0, recsRun = 0, lastRecs = 0;
    long blocksAtRead = 0, frameRecsAtRead = 0;
    int polls = 0, pollBad = 0;
    bool readRun = false;
    // the registers of a running back end, read together (the bench's counts are taken just before)
    auto readRunning = [&]() {
        settle();                      // the status snapshot is a few sample clocks old
        parse();
        blocksAtRead = blocksPart; frameRecsAtRead = frameRecsPart;
        recsRun = axi_read(R_BE_RECS); stRun = axi_read(R_BE_STAT); slopeRun = axi_read(R_BE_SLOPE); gainRun = axi_read(R_BE_GAIN);
        parse();
        readRun = true;
    };
    auto doEnable = [&]() {
        const dvbt2_frame_t* lay = sw[0]->f;
        cfg = sw[0]->cfg;
        if (cfg.plp_rotation || (cfg.ti_blocks != 0 && cfg.ti_blocks != cfg.fec_blocks)) { unsupported = true; return; }
        fec.shortFrame = true; fec.rate = cfg.plp_cod; fec.mod = cfg.plp_mod; fec.rotation = false;
        dims = dect2::fecDims(fec);
        dfl = dims.kBch - 80;
        blocksPerFrame = cfg.fec_blocks;
        static const char* mods[4] = {"QPSK", "16-QAM", "64-QAM", "256-QAM"};
        static const char* rates[6] = {"1/2", "3/5", "2/3", "3/4", "4/5", "5/6"};
        printf("L1 (frame index %d): guard 1/%d, PP%d, %d data symbols%s, PLP %s %s, %d FEC blocks per frame%s\n", sw[0]->li.frame_idx, 32 >> cfg.gi,
               cfg.pp, cfg.data_symbols, lay->n_fc ? " (the last one a frame closing symbol)" : "", mods[cfg.plp_mod], rates[cfg.plp_cod],
               cfg.fec_blocks, cfg.ti_blocks ? ", time interleaving" : "");
        // the register set of the back end, then enable: one sequence
        beFrameW = (uint32_t)t2be::ppIdx(cfg.pp) | ((lay->n_fc != 0) ? 8u : 0u) | ((uint32_t)cfg.plp_mod << 4) | ((uint32_t)cfg.plp_cod << 6) |
                   (cfg.ti_blocks != 0 ? 0x200u : 0u) | ((uint32_t)cfg.data_symbols << 16);
        beCellsW = (uint32_t)lay->plp_cells | ((uint32_t)lay->l1post_cells << 21);
        axi_write(R_BE_FRAME, beFrameW);
        axi_write(R_BE_CELLS, beCellsW);
        axi_write(R_BE_CTRL, beCtrlRun | 1);
        parse();                       // what came before the write belongs to the software chain
        era = BE; enabled = true; enableAt = iqClocks; nextCheck = iqClocks + 50;
        uint32_t a = axi_read(R_BE_FRAME), b = axi_read(R_BE_CELLS), c = axi_read(R_BE_CTRL);
        check(a == beFrameW && b == beCellsW && c == (beCtrlRun | 1), "T2_BE_FRAME 0x%08X (written 0x%08X), T2_BE_CELLS 0x%08X (0x%08X), T2_BE_CTRL 0x%08X (0x%08X)",
              a, beFrameW, b, beCellsW, c, beCtrlRun | 1);
        printf("back end configured at sample clock %ld: T2_BE_FRAME 0x%08X, T2_BE_CELLS 0x%08X, T2_BE_CTRL 0x%08X\n", enableAt, beFrameW, beCellsW, beCtrlRun | 1);
    };
    auto doDisable = [&]() {
        readRunning();
        axi_write(R_BE_CTRL, rewrite ? beCtrlRun ^ 0x100u : beCtrlRun);
        leaving = true; disableAt = iqClocks; nextCheck = iqClocks + 50;
    };
    // another iteration limit, enable left at 1: the core restarts the back end by itself
    long rewriteAt = -1;
    auto doRewrite = [&]() {
        parse();
        axi_write(R_BE_CTRL, (beCtrlRun ^ 0x100u) | 1);
        rewriteAt = iqClocks; rearmWait = true;
        beStrict = false; activeAfter = -1;      // symbol records may pass while it restarts
        nextCheck = iqClocks + 6000;             // (it is not polled meanwhile: active may or may not be seen low)
        lastRecs = 0;                            // T2_BE_RECS starts again
    };
    long decideEnable = -1, decideRewrite = -1, decideDisable = -1;

    while (srcPos < srcN) {
        step();
        parse();
        if (useBe && era == SW0 && !unsupported && sw[0]->rx && (!seq || sw[0]->frames >= 1)) {
            if (decideEnable < 0) decideEnable = iqClocks;
            if (iqClocks >= decideEnable + (seq && delay ? delay + 1600 : 0)) doEnable();
        }
        if (era == BE && activeAfter < 0 && iqClocks >= nextCheck) {
            nextCheck = iqClocks + 50;
            parse();
            const size_t at = dma.size();
            uint32_t s = axi_read(R_BE_STAT);
            if ((s & 3) == 3) {
                activeAfter = iqClocks - (rewriteAt >= 0 ? rewriteAt : enableAt); beStrict = true; beStrictFrom = at;
                if (rewriteAt < 0) activeFirst = activeAfter;
            }
            // `at` was taken before the read: a record that began before it may still be a symbol record
        }
        if (era == BE && seq && rewrite && rewriteAt < 0 && activeAfter >= 0 && framesOk >= needFrames) {
            if (decideRewrite < 0) decideRewrite = iqClocks;
            if (iqClocks >= decideRewrite + delay) doRewrite();
        }
        if (era == BE && seq && !leaving && activeAfter >= 0 && (rewrite ? rearmed && framesOk >= needFrames + 1 : framesOk >= needFrames)) {
            if (decideDisable < 0) decideDisable = iqClocks;
            if (iqClocks >= decideDisable + delay) doDisable();
        }
        if (era == BE && leaving && iqClocks >= nextCheck) {
            nextCheck = iqClocks + 50;
            uint32_t s = axi_read(R_BE_STAT);
            if ((s & 1) == 0) {
                parse();
                inactiveAfter = iqClocks - disableAt; era = SW1; swStrictFrom = dma.size();
                // records that began before this point may be the back end's last; none may begin after it
            }
        }
        if (iqClocks >= nextPoll) {
            nextPoll += 30000;
            if (era == BE && !leaving) {
                uint32_t rc = axi_read(R_BE_RECS);
                if ((uint16_t)(rc - lastRecs) > 0x8000u || (uint16_t)((rc >> 16) - (lastRecs >> 16)) > 0x8000u) pollBad++;
                lastRecs = rc;
                polls++;
            }
        }
    }
    srcN = 0;
    iq_run(8000);
    parse();
    settle();
    if (useBe && !seq && enabled) readRunning();
    uint32_t t2rec = axi_read(R_T2_REC), t2drop = axi_read(R_T2_DROP), dw = axi_read(R_DMA), stT2 = axi_read(R_T2_STAT);
    const size_t t2Words = dma.size();
    if (useBe && !seq && enabled) {
        // the back end taken down at the end of the run: the stream goes back, the counters stay
        axi_write(R_BE_CTRL, beCtrlRun);
        iq_run(6000);
        uint32_t s = axi_read(R_BE_STAT), rc = axi_read(R_BE_RECS);
        check((s & 3) == 0, "T2_BE_STAT 0x%08X after T2_BE_CTRL[0] = 0 (active or armed still set)", s);
        check(rc == recsRun, "T2_BE_RECS 0x%08X after enable = 0, 0x%08X before", rc, recsRun);
    }

    // ---- what came out ----
    // the test stream repeats every 256 packets: the search starts where the part before ended
    auto inRef = [&](const char* what, const std::vector<uint8_t>& ts, size_t from, size_t* where) -> bool {
        *where = 0;
        if (ref.empty()) { check(false, "no --ref"); return false; }
        if (ts.size() < 188) { check(false, "%s: %zu bytes of transport stream", what, ts.size()); return false; }
        size_t probeLen = std::min<size_t>(ts.size(), 564), at = ref.size(), bad = 0;
        for (size_t o = from; o + probeLen <= ref.size(); o++)
            if (memcmp(&ref[o], ts.data(), probeLen) == 0) { at = o; break; }
        if (at == ref.size()) { check(false, "%s: the %zu bytes of transport stream do not occur in the transmitter's input", what, ts.size()); return false; }
        size_t cmp = std::min(ts.size(), ref.size() - at);
        for (size_t i = 0; i < cmp; i++) bad += ts[i] != ref[at + i];
        check(bad == 0 && cmp == ts.size(), "%s: %zu of %zu bytes differ from the transmitter's input", what, bad, cmp);
        *where = at;
        return bad == 0 && cmp == ts.size();
    };
    size_t whereHw = 0, whereHw2 = 0, whereA = 0, whereC = 0, hwBytes = 0;
    for (auto& v : tsHw) hwBytes += v.size();
    printf("stream: %zu DMA words (DMA_WORDS %u), %ld symbol records (T2_REC_COUNT %u from the front end, T2_DROP %u, %u P1), %ld stray words, "
           "%ld records not understood\n", t2Words, dw, symRecords, t2rec, t2drop, stT2 >> 16, stray, badRecords);
    printf("dma: %zu words, hash %016llx\n", t2Words, (unsigned long long)dmaHash);
    check(dw == t2Words, "DMA_WORDS %u, %zu words seen on the DMA port", dw, t2Words);
    check(stray == 0 && badRecords == 0 && rec.empty(), "%ld words outside a record, %ld records not understood, %zu words of an unfinished record", stray, badRecords, rec.size());
    check(t2drop == 0, "T2_DROP %u", t2drop);
    for (int k = 0; k < 2; k++)
        check(sw[k]->badBlocks == 0 && sw[k]->crcErr == 0 && sw[k]->badHdr == 0 && sw[k]->openErr == 0, "software chain %d: %ld bad FEC blocks, %ld CRC errors", k,
              sw[k]->badBlocks, sw[k]->crcErr);
    if (!useBe) {
        check((long)symRecords * DVBT2_RXWORD_RECORD == (long)t2Words && t2rec == (uint32_t)symRecords, "%ld symbol records, T2_REC_COUNT %u, %zu words", symRecords, t2rec, t2Words);
        check(sw[0]->frames >= needFrames + 1, "%d frames decoded in software, %d needed", sw[0]->frames, needFrames + 1);
        inRef("software chain", sw[0]->ts, 0, &whereA);
        uint32_t s[5];
        for (int k = 0; k < 5; k++) s[k] = axi_read(R_BE_STAT + 4 * (uint32_t)k);
        // without the back end all five are 0; with it, never enabled, only the statistics of the correction block may count
        check((s[0] & 0xFFFF) == 0 && s[3] == 0 && s[4] == 0 && (!noBe || (s[0] | s[1] | s[2]) == 0),
              "0x6C..0x7C after a run without the back end: 0x%08X 0x%08X 0x%08X 0x%08X 0x%08X", s[0], s[1], s[2], s[3], s[4]);
    } else {
        const double slopeSamples = (double)(int32_t)slopeRun / 16777216.0 * DVBT2_FFT;
        printf("back end: active %ld sample clocks after the enable write; %ld symbol records between the write and the change; %ld P2 records passed on "
               "(L1 decoded from %ld sets, failed %ld); T2_BE_STAT 0x%08X (%u frames broken), T2_BE_SLOPE %+.3f samples, T2_BE_GAIN 0x%08X (%u P2 records "
               "dropped), T2_BE_RECS 0x%08X; %d polls\n", activeFirst, lateSym, p2Fwd, p2FwdL1, p2FwdL1Fail, stRun, stRun >> 16, slopeSamples, gainRun,
               gainRun >> 16, recsRun, polls);
        check(!unsupported, "the signal's mode is outside the back end (rotated constellation, or time interleaving over part of a frame)");
        check(enabled, "L1 was never decoded from the symbol records (%ld attempts): the back end was not enabled", sw[0]->l1Fail);
        check(activeFirst >= 0 && activeFirst <= 5000, "T2_BE_STAT active and armed %ld sample clocks after the enable write", activeFirst);
        check(activeAfter >= 0, "T2_BE_STAT not active and armed again 6000 sample clocks after the write of another iteration limit");
        check(dataSymInBe == 0, "%ld records of data symbols in the back end's stream", dataSymInBe);
        check(beOutside == 0, "%ld records of the back end outside its part of the stream", beOutside);
        check(seqErr == 0, "%ld FEC blocks out of sequence", seqErr);
        check(framesOk >= needFrames && framesBroken == 0, "%ld frames, %d needed (%ld broken)", framesOk, needFrames, framesBroken);
        if (!seq) check(blocks == framesOk * blocksPerFrame, "%ld FEC blocks in %ld frames of %d", blocks, framesOk, blocksPerFrame);
        else check(blocks >= framesOk * blocksPerFrame && blocks < (framesOk + (rewrite ? 2 : 1)) * blocksPerFrame, "%ld FEC blocks with %ld whole frames of %d", blocks, framesOk, blocksPerFrame);
        check(badBlocks == 0 && crcErr == 0 && badHdr == 0, "%ld of %ld FEC blocks not decoded (%ld without all parity checks), %ld bad BB headers, %ld packet CRC errors",
              badBlocks, blocks, notOk, badHdr, crcErr);
        check(ovrBlocks == 0, "%ld FEC blocks flagged as overwritten", ovrBlocks);
        if (!seq) inRef("hardware back end", tsHw[0], 0, &whereHw);
        // registers of the running back end
        check(readRun, "the registers of the running back end were not read");
        check((stRun & 0xF) == 3, "T2_BE_STAT 0x%08X while running (active, armed, no overflow, no overrun expected)", stRun);
        check((stRun >> 16) <= 1, "T2_BE_STAT: %u frames broken", stRun >> 16);
        check((gainRun & 0xFFFF) != 0 && (gainRun >> 16) == 0, "T2_BE_GAIN 0x%08X (gain 0, or P2 records dropped)", gainRun);
        check(std::fabs(slopeSamples) < 2.0, "T2_BE_SLOPE says %+.3f samples", slopeSamples);
        check((recsRun & 0xFFFF) >= (uint32_t)(blocksAtRead & 0xFFFF) && (recsRun & 0xFFFF) <= (uint32_t)(blocksAtRead & 0xFFFF) + 1 &&
              (recsRun >> 16) >= (uint32_t)frameRecsAtRead && (recsRun >> 16) <= (uint32_t)frameRecsAtRead + 1,
              "T2_BE_RECS 0x%08X, the bench had %ld FEC block records and %ld frame records", recsRun, blocksAtRead, frameRecsAtRead);
        check(polls >= 1 && pollBad == 0, "%d polls, %d with a counter that went back", polls, pollBad);
        if (noFwd) check(p2Fwd == 0, "%ld P2 records in the stream with p2_fwd = 0", p2Fwd);
        else {
            const long sets = rewrite ? framesOk - 1 : framesOk;   // around the restart they are not looked at
            check(p2Fwd >= 8 * sets && p2FwdL1 >= sets && p2FwdL1Fail == 0, "%ld P2 records passed on, L1 from %ld sets, failed %ld, %ld frames", p2Fwd, p2FwdL1,
                  p2FwdL1Fail, framesOk);
        }
        if (seq) {
            printf("sequence: %d frames in software (%zu TS bytes), then %ld frames in hardware (%zu TS bytes%s), stream back %ld sample clocks after the write, "
                   "then %d frames in software (%zu TS bytes)\n", sw[0]->frames, sw[0]->ts.size(), framesOk, hwBytes, rewrite ? ", in two parts" : "", inactiveAfter,
                   sw[1]->frames, sw[1]->ts.size());
            check(era == SW1 && inactiveAfter >= 0 && inactiveAfter <= 5000, "the stream was back to symbol records %ld sample clocks after T2_BE_CTRL[0] = 0", inactiveAfter);
            check(sw[0]->frames >= 1, "%d frames decoded in software before the back end", sw[0]->frames);
            check(sw[1]->frames >= 1, "%d frames decoded in software after the back end", sw[1]->frames);
            // the parts of the transport stream, each looked for after the end of the one before
            size_t end = 0;
            bool okp = sw[0]->frames >= 1 && inRef("software chain before the back end", sw[0]->ts, 0, &whereA);
            if (okp) { end = whereA + sw[0]->ts.size(); okp = inRef("hardware back end", tsHw[0], end, &whereHw); }
            if (okp) end = whereHw + tsHw[0].size();
            if (rewrite) {
                check(rearmed && tsHw.size() == 2, "the back end did not start again after the write of another iteration limit (%zu parts)", tsHw.size());
                if (okp && tsHw.size() == 2) { okp = inRef("hardware back end after its restart", tsHw[1], end, &whereHw2); if (okp) end = whereHw2 + tsHw[1].size(); }
            }
            if (okp && sw[1]->frames >= 1) okp = inRef("software chain after the back end", sw[1]->ts, end, &whereC);
            if (okp) {
                printf("transport stream bytes: software %zu..%zu, hardware %zu..%zu", whereA, whereA + sw[0]->ts.size(), whereHw, whereHw + tsHw[0].size());
                if (rewrite && tsHw.size() == 2) printf(", hardware again %zu..%zu", whereHw2, whereHw2 + tsHw[1].size());
                printf(", software %zu..%zu\n", whereC, whereC + sw[1]->ts.size());
            }
            uint32_t rc = axi_read(R_BE_RECS), s = axi_read(R_BE_STAT), c = axi_read(R_BE_CTRL);
            check(c == (rewrite ? beCtrlRun ^ 0x100u : beCtrlRun) && (s & 3) == 0 && (rc & 0xFFFF) >= (recsRun & 0xFFFF),
                  "after the back end: T2_BE_CTRL 0x%08X, T2_BE_STAT 0x%08X, T2_BE_RECS 0x%08X", c, s, rc);
        }
    }

    // ---- DVB-T after it: only CTRL is written ----
    uint32_t dvbtPkts = 0;
    if (!dvbt.empty()) dvbtPkts = dvbt_pass("B");
    {
        axi_write(R_CTRL, 0);
        settle();
        uint32_t s = axi_read(R_BE_STAT), c = axi_read(R_BE_CTRL);
        check((s & 3) == 0 && (c & 1) == 0, "after enable = 0: T2_BE_STAT 0x%08X, T2_BE_CTRL 0x%08X", s, c);
    }

    if (fail) printf("VERDICT: FAIL\n");
    else if (!useBe)
        printf("VERDICT: PASS  %s: CAP_VER 0x%08X, %s; %d frames decoded in software from the symbol records, %zu TS bytes equal the transmitter's\n",
               noBe ? "no T2 back end" : "T2 back end never enabled", cap, noBe ? "0x60..0x78 read 0" : "registers consistent", sw[0]->frames, sw[0]->ts.size());
    else {
        char tail[200] = "";
        if (seq)
            snprintf(tail, sizeof tail, "; before it %d frames and after it %d frames from symbol records in software, no record cut%s", sw[0]->frames, sw[1]->frames,
                     rewrite ? "; restarted once by a write of another iteration limit" : "");
        char tv[80] = "";
        if (!dvbt.empty()) snprintf(tv, sizeof tv, "; then DVB-T: %u packets, 0 bad", dvbtPkts);
        printf("VERDICT: PASS  %ld frames, %ld FEC blocks all decoded in hardware (%.1f LDPC iterations each, %ld bits left to BCH), %ld packets, %zu TS bytes equal "
               "the transmitter's, noise %.1f dB below the cells; registers consistent%s%s\n",
               framesOk, blocks, blocks ? (double)iters / (double)blocks : 0.0, bchFixed, packets, hwBytes,
               framesOk && n0Sum > 0 ? -10.0 * std::log10(2.0 * n0Sum / (double)framesOk) : 0.0, tail, tv);
    }
    delete sw[0];
    delete sw[1];
    dut->final();
    delete dut;
    return fail ? 1 : 0;
}
