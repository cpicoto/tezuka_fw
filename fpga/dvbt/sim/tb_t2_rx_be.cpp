// Bench of the DVB-T2 receive chain in hardware: dvbt2_rx_core (front end) with dvbt2_rx_be (back
// end: correction, de-interleavers, demapper, LDPC decoder) behind it, on two clocks (tb_t2_rx_be.v).
//
// The signal comes from the transmitter model (sim/grdtv/t2_tx_model.cpp) and is impaired exactly as
// tb_t2_rx_core.cpp does it (same options, same noise seed), so the two benches see the same samples:
// that one finishes the chain in software from the symbol records, this one in hardware.
//
// The bench is the software that will sit behind the stream:
//   - from the records of the P2 symbols (0xD2E) it decodes L1 (dvbt2_rxword_equalize, dvbt2_rx_l1),
//     then writes the back end's configuration and sets enable;
//   - from the records of the FEC blocks (0xD2B) it takes the kLdpc bits, does BCH, BB de-scrambling
//     and de-framing (the tail of dvbt2_rx_frame, repeated here), and compares the transport stream
//     with the transmitter's input.
//
//   tb IQ.cf32 --ref IN.ts --gi G [--snr dB] [--cfo carriers] [--icfo N] [--lead samples]
//      [--echo delay,dB[,degrees]] [--sfo ppm] [--frames N] [--iters N] [--dclk num,den] [--stall]
//   --dclk   decoder clocks per sample clock as a fraction (default 146,10 = 14.6: 100 MHz against
//            48/7 MS/s); the two clocks are not locked to each other in the bench either way
//   --stall  out_ready is low for stretches (a slow DMA)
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

#include "Vtb_t2_rx_be.h"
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

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 2) { fprintf(stderr, "usage: tb IQ.cf32 --ref IN.ts --gi G [options], see the source\n"); return 2; }
    std::string in = argv[1], refPath;
    int gi = 0, icfo = 0, lead = 0, needFrames = 3, echoDelay = 0, maxIter = 22, dnum = 146, dden = 10;
    double snr = 1e9, cfo = 0, level = 400, clip = 2047, echoDb = 0, echoDeg = 0, sfo = 0;
    bool echo = false, stall = false;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return std::string(argv[++i]); };
        if (a == "--ref") refPath = val();
        else if (a == "--gi") gi = atoi(val().c_str());
        else if (a == "--snr") snr = atof(val().c_str());
        else if (a == "--cfo") cfo = atof(val().c_str());
        else if (a == "--icfo") icfo = atoi(val().c_str());
        else if (a == "--lead") lead = atoi(val().c_str());
        else if (a == "--frames") needFrames = atoi(val().c_str());
        else if (a == "--sfo") sfo = atof(val().c_str());
        else if (a == "--iters") maxIter = atoi(val().c_str());
        else if (a == "--stall") stall = true;
        else if (a == "--dclk") { std::string s = val(); if (sscanf(s.c_str(), "%d,%d", &dnum, &dden) != 2) return 2; }
        else if (a == "--echo") {
            std::string s = val();
            if (sscanf(s.c_str(), "%d,%lf,%lf", &echoDelay, &echoDb, &echoDeg) < 2) { fprintf(stderr, "--echo delay,dB[,degrees]\n"); return 2; }
            echo = true;
        } else if (a[0] == '+') continue;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }

    // ---- the signal and its impairments (tb_t2_rx_core.cpp, line for line) ----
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
    double sc = level / std::sqrt(p);
    std::vector<int16_t> si(x.size()), sq(x.size());
    for (size_t n = 0; n < x.size(); n++) {
        double re = x[n].real() * sc, im = x[n].imag() * sc;
        if (std::fabs(re) > clip) re = re > 0 ? clip : -clip;
        if (std::fabs(im) > clip) im = im > 0 ? clip : -clip;
        si[n] = sat16(re);
        sq[n] = sat16(im);
    }

    // ---- the software behind the stream ----
    static dvbt2_frame_t probe, lay;
    dvbt2_rxword_probe(&probe);
    dvbt2_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    bool haveL1 = false, unsupported = false;
    dect2::PlpFec fec;
    dect2::FecDims dims{};
    int dfl = 0, pktPos = -1;
    bool haveCrc = false;
    uint8_t crc = 0, crcTab[256];
    for (int v = 0; v < 256; v++) {
        unsigned c = (unsigned)v;
        for (int k = 0; k < 8; k++) c = (c & 0x80) ? ((c << 1) ^ 0xD5) : (c << 1);
        crcTab[v] = (uint8_t)c;
    }
    std::vector<dvbt2_cf> p2((size_t)DVBT2_N_P2 * DVBT2_C_P2), car(DVBT2_K_TOTAL);
    std::vector<uint8_t> csi(DVBT2_K_TOTAL), ts;
    float theta = 0;
    int p2Expect = 0;
    long p2Records = 0, blocks = 0, badBlocks = 0, notOk = 0, iters = 0, ovrBlocks = 0, bchFixed = 0, badHdr = 0, packets = 0, crcErr = 0;
    long framesOk = 0, framesBroken = 0, badRecords = 0, l1Fail = 0, seqErr = 0;
    int lastBlk = -1, lastFrame = -1, blocksPerFrame = 0;
    double n0Sum = 0;
    auto* dut = new Vtb_t2_rx_be;

    auto onP2 = [&](const std::vector<uint32_t>& r) {
        dvbt2_rxword_info_t info;
        if (r.size() != DVBT2_RXWORD_RECORD || dvbt2_rxword_unpack(r.data(), car.data(), csi.data(), &info) || !info.is_p2) { badRecords++; return; }
        p2Records++;
        if (info.sym == 0) { p2Expect = 0; theta = 0; }
        if (info.sym != p2Expect) { p2Expect = -1; return; }
        p2Expect++;
        double noise = 0;
        dvbt2_rxword_equalize(&probe, info.sym, car.data(), csi.data(), &theta, nullptr, &noise);
        dvbt2_symbol_cells(&probe, info.sym, car.data(), &p2[(size_t)info.sym * DVBT2_C_P2]);
        if (info.sym != DVBT2_N_P2 - 1 || haveL1) return;
        dvbt2_l1_info_t li;
        if (dvbt2_rx_l1(p2.data(), 0.05f, &cfg, &li)) { l1Fail++; return; }
        if (dvbt2_frame_init(&lay, &cfg)) { unsupported = true; return; }
        if (cfg.plp_rotation || (cfg.ti_blocks != 0 && cfg.ti_blocks != cfg.fec_blocks)) { unsupported = true; return; }
        haveL1 = true;
        fec.shortFrame = true; fec.rate = cfg.plp_cod; fec.mod = cfg.plp_mod; fec.rotation = false;
        dims = dect2::fecDims(fec);
        dfl = dims.kBch - 80;
        blocksPerFrame = cfg.fec_blocks;
        static const char* mods[4] = {"QPSK", "16-QAM", "64-QAM", "256-QAM"};
        static const char* rates[6] = {"1/2", "3/5", "2/3", "3/4", "4/5", "5/6"};
        printf("L1 (frame index %d): guard 1/%d, PP%d, %d data symbols%s, PLP %s %s, %d FEC blocks per frame%s\n", li.frame_idx, 32 >> cfg.gi, cfg.pp,
               cfg.data_symbols, lay.n_fc ? " (the last one a frame closing symbol)" : "", mods[cfg.plp_mod], rates[cfg.plp_cod], cfg.fec_blocks,
               cfg.ti_blocks ? ", time interleaving" : "");
        // the register set of the back end
        dut->cfg_ppi = t2be::ppIdx(cfg.pp);
        dut->cfg_data_symbols = cfg.data_symbols;
        dut->cfg_fc = lay.n_fc != 0;
        dut->cfg_l1post_cells = lay.l1post_cells;
        dut->cfg_mod = cfg.plp_mod;
        dut->cfg_cod = cfg.plp_cod;
        dut->cfg_plp_cells = lay.plp_cells;
        dut->cfg_ti = cfg.ti_blocks != 0;
        dut->cfg_max_iter = maxIter;
        dut->enable = 1;
    };
    auto onBlock = [&](const std::vector<uint32_t>& r) {
        const int k = (int)(r[1] & 0x3fff), blk = (int)(r[0] & 0x3ff), frame = (int)(r[1] >> 24);
        if (!haveL1 || k != dims.kLdpc || (int)r.size() != 2 + (k / 8 + 3) / 4 || (int)((r[1] >> 14) & 3) != cfg.plp_mod || (int)((r[1] >> 16) & 7) != cfg.plp_cod) { badRecords++; return; }
        blocks++;
        if (!((r[0] >> 17) & 1)) notOk++;
        if ((r[0] >> 16) & 1) ovrBlocks++;
        iters += (r[0] >> 10) & 0x3f;
        if (lastFrame >= 0 && !(frame == lastFrame && blk == lastBlk + 1) && !(frame == ((lastFrame + 1) & 0xff) && blk == 0)) seqErr++;
        lastFrame = frame; lastBlk = blk;
        std::vector<uint8_t> cw((size_t)k);
        for (int i = 0; i < k; i++) cw[(size_t)i] = (uint8_t)((r[2 + (size_t)(i / 32)] >> (8 * ((i / 8) % 4) + 7 - (i % 8))) & 1);
        // from here on: the tail of dvbt2_rx_frame (app/dvbt/src/dvbt2_rx.cpp)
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
            ts.push_back((uint8_t)byte);
        }
    };
    auto onFrame = [&](const std::vector<uint32_t>& r) {
        if (r.size() != 3) { badRecords++; return; }
        if ((r[0] >> 17) & 1) { framesBroken++; return; }
        const double sum = (double)r[1] + 4294967296.0 * (double)(r[2] >> 30), pil = (double)(r[2] & 0xfffff);
        const double n0 = pil > 0 ? sum / pil / 2.0 / (512.0 * 512.0) : 0;
        n0Sum += n0;
        printf("frame %d: %d blocks so far, noise %.1f dB below the cells (%d pilots)\n", (int)(r[0] & 0xff), (int)blocks, n0 > 0 ? -10.0 * std::log10(2.0 * n0) : 0.0, (int)pil);
        framesOk++;
    };

    // ---- run: two clocks, periods dnum and dden time units ----
    dut->clk = 0; dut->dclk = 0; dut->rst_n = 0; dut->drst_n = 0;
    dut->gi_sel = (uint8_t)gi; dut->icfo = (uint8_t)(int8_t)icfo;
    dut->in_valid = 0; dut->in_i = 0; dut->in_q = 0;
    dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tdata = 0; dut->s_axis_fft_tlast = 0;
    dut->enable = 0; dut->cfg_p2_fwd = 1; dut->out_ready = 1;
    dut->cfg_ppi = 0; dut->cfg_data_symbols = 0; dut->cfg_fc = 0; dut->cfg_l1post_cells = 0; dut->cfg_mod = 0; dut->cfg_cod = 0;
    dut->cfg_plp_cells = 0; dut->cfg_ti = 0; dut->cfg_max_iter = maxIter;
    std::vector<cd> fftIn;
    fftIn.reserve(DVBT2_FFT);
    struct Beat { uint32_t data; bool last; long at; };
    std::deque<Beat> fftOut;
    std::vector<uint32_t> rec;
    std::mt19937 srng(99);
    long clk = 0, dclks = 0, stallLeft = 0, words = 0;
    const size_t total = x.size() + 30000;
    size_t sp = 0;
    long long tClk = dnum, tD = 3;
    while ((size_t)clk < total + 8) {
        if (tD <= tClk) {
            // decoder clock edge
            if (dclks == 40) dut->drst_n = 1;
            dut->dclk = 1; dut->eval();
            dut->dclk = 0; dut->eval();
            dclks++; tD += dden;
            continue;
        }
        // sample clock edge
        const size_t n = (size_t)clk;
        if (n == 4) dut->rst_n = 1;
        if (n >= 8 && sp < x.size()) { dut->in_valid = 1; dut->in_i = (uint16_t)si[sp]; dut->in_q = (uint16_t)sq[sp]; sp++; }
        else { dut->in_valid = n >= 8; dut->in_i = 0; dut->in_q = 0; }
        if (!fftOut.empty() && fftOut.front().at <= clk) {
            dut->s_axis_fft_tvalid = 1; dut->s_axis_fft_tdata = fftOut.front().data; dut->s_axis_fft_tlast = fftOut.front().last;
            fftOut.pop_front();
        } else { dut->s_axis_fft_tvalid = 0; dut->s_axis_fft_tdata = 0; dut->s_axis_fft_tlast = 0; }
        if (stall) {
            if (stallLeft > 0) stallLeft--;
            else if ((srng() % 4000) == 0) stallLeft = 30 + (long)(srng() % 200);
            dut->out_ready = stallLeft == 0;
        }
        dut->eval();
        // the word the output register shows is taken at this edge when out_ready is 1
        const bool take = dut->out_valid && dut->out_ready;
        const uint32_t ow = dut->out_data;
        const bool olast = dut->out_last;
        dut->clk = 1; dut->eval();
        if (dut->m_axis_fft_tvalid) {
            uint32_t w = dut->m_axis_fft_tdata;
            fftIn.emplace_back((double)(int16_t)(w & 0xffff), (double)(int16_t)(w >> 16));
            if (dut->m_axis_fft_tlast) {
                if (fftIn.size() == DVBT2_FFT) {
                    fft2048(fftIn);
                    for (int k = 0; k < DVBT2_FFT; k++) {
                        uint32_t re = (uint16_t)sat16(fftIn[(size_t)k].real() / 32.0), im = (uint16_t)sat16(fftIn[(size_t)k].imag() / 32.0);
                        fftOut.push_back({(im << 16) | re, k == DVBT2_FFT - 1, clk + 1});
                    }
                }
                fftIn.clear();
            }
        }
        if (take) {
            words++;
            rec.push_back(ow);
            if (olast) {
                const uint32_t magic = rec[0] >> 20, type = (rec[0] >> 18) & 3;
                if (magic == 0xD2E) onP2(rec);
                else if (magic == 0xD2B && type == 1 && rec.size() >= 3) onBlock(rec);
                else if (magic == 0xD2B && type == 2) onFrame(rec);
                else badRecords++;
                rec.clear();
            }
        }
        dut->clk = 0; dut->eval();
        clk++; tClk += dnum;
    }

    // ---- verdict ----
    int fail = 0;
    printf("core: gi_locked %d, frame_sync %d, %u records, %u FFT frames dropped; back end: %ld P2 records passed on (%u dropped), %u frames broken, "
           "map overflow %d, cell memory overrun %d; %ld words out, %ld sample clocks, %ld decoder clocks\n",
           (int)dut->gi_locked, (int)dut->frame_sync, (unsigned)dut->rec_count, (unsigned)dut->drop_count, p2Records, (unsigned)dut->st_p2_dropped,
           (unsigned)dut->st_aborts, (int)dut->st_map_overflow, (int)dut->st_overrun, words, clk, dclks);
    if (unsupported) { printf("FAIL  the signal's mode is outside the back end (rotated constellation, or time interleaving over part of a frame)\n"); fail++; }
    if (!haveL1) { printf("FAIL  L1 was never decoded (%ld attempts, %ld P2 records)\n", l1Fail, p2Records); fail++; }
    if (badRecords) { printf("FAIL  %ld records not understood\n", badRecords); fail++; }
    if (seqErr) { printf("FAIL  %ld FEC blocks out of sequence\n", seqErr); fail++; }
    if (framesOk < needFrames) { printf("FAIL  %ld frames, %d needed (%ld broken)\n", framesOk, needFrames, framesBroken); fail++; }
    if (haveL1 && blocks != framesOk * blocksPerFrame) { printf("FAIL  %ld FEC blocks in %ld frames of %d\n", blocks, framesOk, blocksPerFrame); fail++; }
    if (badBlocks || crcErr || badHdr) { printf("FAIL  %ld of %ld FEC blocks not decoded (%ld without all parity checks), %ld bad BB headers, %ld packet CRC errors\n", badBlocks, blocks, notOk, badHdr, crcErr); fail++; }
    if (ovrBlocks || dut->st_overrun || dut->st_map_overflow) { printf("FAIL  %ld FEC blocks flagged as overwritten\n", ovrBlocks); fail++; }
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
    } else if (!refPath.empty()) fail++;
    const double noiseDb = framesOk && n0Sum > 0 ? -10.0 * std::log10(2.0 * n0Sum / (double)framesOk) : 0.0;
    printf("STATS blocks %ld bad %ld notok %ld iters %.2f\n", blocks, badBlocks, notOk, blocks ? (double)iters / (double)blocks : 0.0);
    if (fail) printf("VERDICT: FAIL\n");
    else
        printf("VERDICT: PASS  %ld frames, %ld FEC blocks all decoded in hardware (%.1f LDPC iterations each, %ld bits left to BCH), %ld packets, %zu TS bytes equal the "
               "transmitter's (from its byte %zu), noise %.1f dB below the cells\n",
               framesOk, blocks, blocks ? (double)iters / (double)blocks : 0.0, bchFixed, packets, cmp, where, noiseDb);
    dut->final();
    delete dut;
    return fail ? 1 : 0;
}
