// Check of app/dvbt/src/dvbt2_mod.h, the T2 modulator of the transmit daemon: packets go in
// one by one, the DMA words come out in pieces of an awkward size, as the daemon takes them.
// The words are then read as the FPGA core reads them (record headers, symbol order, P1
// spectrum through the IFFT and doubled, symbols through the IFFT with their guard interval)
// and written as samples, for t2_rx_model to decode.
//
//   t2_mod_check IN.ts OUT.cf32 [--mod 0..3] [--rate 0..5] [--gi 0..3] [--pp 0..7] [--bw MHz]
//                [--frame-ms N] [--frames N]
//
// Exit code 0 when the record stream is well formed, nothing clipped and the byte and word
// counts are the ones the rate function promises.
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "dvbt2_mod.h"

typedef std::complex<double> cd;

static void ifft(std::vector<cd>& x) {
    size_t n = x.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(x[i], x[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        double ang = 2.0 * M_PI / (double)len;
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

static cd iq(uint32_t w) { return cd((double)(int16_t)(w & 0xFFFF), (double)(int16_t)(w >> 16)); }

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: t2_mod_check IN.ts OUT.cf32 [options]\n"); return 2; }
    int mod = 0, rate = 0, gi = 0, pp = 0, frames = 4, fail = 0;
    double bw = 6.0, frame_ms = 0.0;
    for (int i = 3; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return atof(argv[++i]); };
        if (a == "--mod") mod = (int)val();
        else if (a == "--rate") rate = (int)val();
        else if (a == "--gi") gi = (int)val();
        else if (a == "--pp") pp = (int)val();
        else if (a == "--bw") bw = val();
        else if (a == "--frame-ms") frame_ms = val();
        else if (a == "--frames") frames = (int)val();
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    dvbt2_cfg_t c;
    int rc = dvbt2_mod_default_cfg(&c, mod, rate, gi, pp, bw, frame_ms);
    if (rc) { printf("FAIL  dvbt2_mod_default_cfg returned %d\n", rc); return 1; }
    static Dvbt2Mod m;
    rc = dvbt2_mod_open(&m, &c);
    if (rc) { printf("FAIL  dvbt2_mod_open returned %d\n", rc); return 1; }
    const int guard = DVBT2_FFT >> (5 - c.gi), nsym = m.f->symbols;
    double bps = dvbt2_mod_ts_bps(&c, bw), frame_s = (double)dvbt2_mod_cfg_frame_samples(&c) / dvbt2_mod_fs_hz(bw);
    printf("mode: %d data symbols, PP%d, %d FEC blocks, frame %.2f ms, %d TS bytes and %u words per frame, TS %.1f kbit/s, "
           "DMA %.2f MB/s\n", c.data_symbols, c.pp, c.fec_blocks, 1e3 * frame_s, m.frame_bytes, m.frame_words, bps / 1e3,
           4.0 * m.frame_words / frame_s / 1e6);

    FILE* fi = fopen(argv[1], "rb");
    FILE* fo = fopen(argv[2], "wb");
    if (!fi || !fo) { fprintf(stderr, "cannot open the files\n"); return 2; }
    std::vector<uint32_t> stream, piece(4103);
    uint8_t pkt[188];
    long pkts = 0;
    while ((int)m.frames < frames) {
        if (fread(pkt, 1, 188, fi) != 188) { printf("FAIL  %s is too short\n", argv[1]); return 1; }
        pkts++;
        if (dvbt2_mod_feed_ts(&m, pkt)) {
            if (dvbt2_mod_avail(&m) != m.frame_words) { printf("FAIL  words announced after a frame\n"); fail++; }
            for (uint32_t n; (n = dvbt2_mod_read(&m, piece.data(), (uint32_t)piece.size())) != 0;) stream.insert(stream.end(), piece.begin(), piece.begin() + n);
        }
    }
    fclose(fi);
    // bytes: every frame takes frame_bytes, the rest (less than a packet) waits
    if (pkts * 188L - m.ts_fill != (long)frames * m.frame_bytes || m.ts_fill >= 188 || m.ts_fill < 0) { printf("FAIL  byte count\n"); fail++; }
    if (stream.size() != (size_t)frames * m.frame_words) { printf("FAIL  word count %zu\n", stream.size()); fail++; }
    if (m.clipped || m.overruns) { printf("FAIL  %llu clipped values, %llu overruns\n", (unsigned long long)m.clipped, (unsigned long long)m.overruns); fail++; }

    // the record stream as the core reads it
    const double s = DVBT2_IFFT_SCALE / DVBT2_SYMWORD_CARRIER_ONE;
    std::vector<cd> x(DVBT2_FFT);
    std::vector<dvbt2_cf> out;
    size_t pos = 0;
    int since_p1 = -1, bad = 0;
    double peak = 0;
    while (pos < stream.size() && !bad) {
        uint32_t h = stream[pos];
        if ((h >> 16) == DVBT2_SYMWORD_MAGIC_P1) {
            if ((since_p1 >= 0 && since_p1 != nsym) || (int)(h & 0xFFFF) != nsym || pos + DVBT2_SYMWORD_P1_WORDS > stream.size()) { bad = 1; break; }
            for (int n = 0; n < DVBT2_FFT; n++) x[(size_t)n] = iq(stream[pos + 1 + (size_t)n]);
            ifft(x);
            for (int n = 0; n < DVBT2_FFT; n++) out.push_back({(float)(2.0 * s * x[(size_t)n].real()), (float)(2.0 * s * x[(size_t)n].imag())});
            pos += DVBT2_SYMWORD_P1_WORDS;
            since_p1 = 0;
        } else if ((h >> 16) == DVBT2_SYMWORD_MAGIC_SYM) {
            if (since_p1 < 0 || (int)(h & 0xFFFF) != since_p1 || pos + DVBT2_SYMWORD_SYM_WORDS > stream.size()) { bad = 1; break; }
            std::fill(x.begin(), x.end(), cd(0, 0));
            for (int k = 0; k < DVBT2_K_TOTAL; k++) {
                cd v = iq(stream[pos + 1 + (size_t)k]);
                peak = std::max(peak, std::max(std::fabs(v.real()), std::fabs(v.imag())));
                x[(size_t)((k - 852 + DVBT2_FFT) % DVBT2_FFT)] = v;
            }
            ifft(x);
            for (int n = -guard; n < DVBT2_FFT; n++) {
                cd v = x[(size_t)((n + DVBT2_FFT) % DVBT2_FFT)] * s;
                out.push_back({(float)v.real(), (float)v.imag()});
            }
            pos += DVBT2_SYMWORD_SYM_WORDS;
            since_p1++;
        } else bad = 1;
    }
    if (bad || since_p1 != nsym) { printf("FAIL  record stream malformed at word %zu\n", pos); fail++; }
    if (out.size() != (size_t)frames * (size_t)dvbt2_mod_cfg_frame_samples(&c)) { printf("FAIL  sample count %zu\n", out.size()); fail++; }
    double p = 0;
    for (auto& v : out) p += (double)v.re * v.re + (double)v.im * v.im;
    p /= (double)out.size();
    printf("%s  %d frames from %ld packets: %zu words, %zu samples, mean power %.4f, largest carrier value %.0f of 32767\n",
           fail ? "FAIL" : "ok  ", frames, pkts, stream.size(), out.size(), p, peak);
    if (fwrite(out.data(), sizeof(dvbt2_cf), out.size(), fo) != out.size() || fclose(fo)) { fprintf(stderr, "write error\n"); return 2; }
    dvbt2_mod_close(&m);
    printf("%s\n", fail ? "t2_mod_check: FAILED" : "t2_mod_check: passed");
    return fail ? 1 : 0;
}
