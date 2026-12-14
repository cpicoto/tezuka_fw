// DVB-T2 FEC library (app/zynqrx, dect2/t2fec.h) against gr-dtv, stage by stage.
//
// Input: the stage dumps of grdtv_t2_tx.py --dump DIR. Every stage of the library's transmit
// direction must reproduce gr-dtv's output bit for bit (cells: to 1e-4):
//   mode adaptation  the TS recovered from the BB frames equals 00_ts.u8, BB headers parse
//                    and rebuild, CRC-8 of every packet
//   BB scrambler     01_bbheader ^ PRBS          == 02_bbscrambler
//   BCH              encode(02)                  == 03_bch
//   LDPC             encode(03)                  == 04_ldpc
//   bit interleaver  labels(04)                  == 05_bitint
//   mapper           qamMapBlock(05)             == 06_cells
//   cell / time il.  cellInterleave(06)          == 07_cellint
// Then the receive direction on the same data: 07_cellint plus white noise at --snr dB,
// cell de-interleave, soft demap, LDPC (the 8-bit layered decoder the Zynq would use, then
// the float one, as dect2 does live), BCH; every BB frame must come back equal to 02.
//
//   t2_fec_check DIR --mod 0..3 --rate 0..5 --blocks N --frames N [--ti N] [--rot]
//                [--snr dB] [--iters 30]
// --blocks is FEC blocks per T2 frame. Exit status 0 when every check passes.
//
// Build (host):  g++ -std=c++20 -O3 -march=native -I app/zynqrx/include -I app/zynqrx/src
//                    fpga/dvbt/sim/grdtv/t2_fec_check.cpp app/zynqrx/src/t2fec.cpp
//                    app/zynqrx/src/t2fec_tables.cpp app/zynqrx/src/ldpc.cpp -lpthread
#include "dect2/t2fec.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace dect2;

template <class T>
static std::vector<T> load(const std::string& path, size_t want) {
    std::vector<T> v;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path.c_str()); exit(2); }
    fseek(f, 0, SEEK_END);
    size_t n = (size_t)ftell(f) / sizeof(T);
    fseek(f, 0, SEEK_SET);
    v.resize(n);
    if (n && fread(v.data(), sizeof(T), n, f) != n) { fprintf(stderr, "short read %s\n", path.c_str()); exit(2); }
    fclose(f);
    if (want && n < want) { fprintf(stderr, "%s: %zu items, need %zu\n", path.c_str(), n, want); exit(2); }
    if (want) v.resize(want);
    return v;
}

static int g_fail = 0;
static void report(const char* stage, long bad, long total, const char* unit) {
    printf("  %-16s %s  %ld / %ld %s differ\n", stage, bad ? "FAIL" : "ok  ", bad, total, unit);
    if (bad) g_fail++;
}

static double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: see the head of t2_fec_check.cpp\n"); return 2; }
    std::string dir = argv[1];
    PlpFec f;
    f.shortFrame = true;
    f.mod = 0; f.rate = 0;
    int blocks = 0, frames = 0, ti = 0, iters = 30;
    double snrDb = 1e9;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); } return argv[++i]; };
        if (a == "--mod") f.mod = atoi(val());
        else if (a == "--rate") f.rate = atoi(val());
        else if (a == "--blocks") blocks = atoi(val());
        else if (a == "--frames") frames = atoi(val());
        else if (a == "--ti") ti = atoi(val());
        else if (a == "--rot") f.rotation = true;
        else if (a == "--snr") snrDb = atof(val());
        else if (a == "--iters") iters = atoi(val());
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    FecDims d = fecDims(f);
    if (!d.ok || blocks < 1 || frames < 1) { fprintf(stderr, "bad mode or missing --blocks / --frames\n"); return 2; }
    const int nb = blocks * frames, kbch = d.kBch, nbch = d.kLdpc, n = d.nLdpc, cpb = d.cellsPerBlock, bpc = d.bitsPerCell;
    printf("t2_fec_check: 16k rate %s, %d bits per cell%s, %d FEC blocks (%d frames of %d), time interleaver blocks %d\n",
           rateName(f.rate), bpc, f.rotation ? ", rotated" : "", nb, frames, blocks, ti);

    auto ts = load<uint8_t>(dir + "/00_ts.u8", 0);
    auto bbh = load<uint8_t>(dir + "/01_bbheader.u8", (size_t)nb * kbch);
    auto bbs = load<uint8_t>(dir + "/02_bbscrambler.u8", (size_t)nb * kbch);
    auto bch = load<uint8_t>(dir + "/03_bch.u8", (size_t)nb * nbch);
    auto ldpc = load<uint8_t>(dir + "/04_ldpc.u8", (size_t)nb * n);
    auto lab = load<uint8_t>(dir + "/05_bitint.u8", (size_t)nb * cpb);
    auto cells = load<cf32>(dir + "/06_cells.cf32", (size_t)nb * cpb);
    auto cil = load<cf32>(dir + "/07_cellint.cf32", (size_t)nb * cpb);

    // ---- mode adaptation: headers, then the TS back out of the data fields
    {
        long badHdr = 0, badSyncd = 0;
        const int dfl = kbch - 80;
        std::vector<uint8_t> stream;
        stream.reserve((size_t)nb * dfl);
        int start = -1;
        for (int b = 0; b < nb; b++) {
            const uint8_t* fr = &bbh[(size_t)b * kbch];
            BbHeader h;
            uint8_t again[80];
            bool ok = parseBbHeader(fr, h);
            buildBbHeader(h, again);
            if (!ok || h.hem || h.dfl != dfl || h.upl != 1504 || h.tsGs != 3 || memcmp(again, fr, 80)) badHdr++;
            if (b == 0) start = h.syncd;
            int expect = (1504 - (int)(((long)b * dfl - start) % 1504)) % 1504;
            if (b > 0 && h.syncd != expect) badSyncd++;
            stream.insert(stream.end(), fr + 80, fr + kbch);
        }
        report("BB header", badHdr, nb, "headers");
        report("SYNCD", badSyncd, nb - 1, "frames");
        long pk = 0, badPk = 0, badCrc = 0;
        for (size_t pos = start; pos + 1504 <= stream.size(); pos += 1504, pk++) {
            if ((size_t)(pk + 1) * 188 > ts.size()) break;
            const uint8_t* want = &ts[(size_t)pk * 188];
            bool same = want[0] == 0x47;
            for (int by = 1; by < 188 && same; by++) {
                unsigned v = 0;
                for (int k = 0; k < 8; k++) v = (v << 1) | stream[pos + by * 8 + k];
                same = v == want[by];
            }
            if (!same) badPk++;
            if (pk > 0) { // the sync byte carries the CRC-8 of the 187 bytes of the packet before
                unsigned got = 0;
                for (int k = 0; k < 8; k++) got = (got << 1) | stream[pos + k];
                if (got != crc8Bits(&stream[pos - 1504 + 8], 1496)) badCrc++;
            }
        }
        report("TS payload", badPk, pk, "packets");
        report("packet CRC-8", badCrc, pk - 1, "packets");
    }

    // ---- transmit direction
    double tEnc = 0;
    {
        const uint8_t* prbs = bbRandomiser();
        long bad = 0;
        for (int b = 0; b < nb; b++) for (int i = 0; i < kbch; i++)
            bad += (bbh[(size_t)b * kbch + i] ^ prbs[i]) != bbs[(size_t)b * kbch + i];
        report("BB scrambler", bad, (long)nb * kbch, "bits");

        const BchCode& bc = bchFor(f);
        const LdpcCode& lc = ldpcFor(f);
        const std::vector<int>& map = bitInterleaverMap(f);
        long badBch = 0, badLdpc = 0, badLab = 0, badCell = 0;
        std::vector<cf32> mine;
        std::vector<uint16_t> labels(cpb);
        double t0 = now();
        for (int b = 0; b < nb; b++) {
            std::vector<uint8_t> v(bbs.begin() + (size_t)b * kbch, bbs.begin() + (size_t)(b + 1) * kbch);
            bc.encode(v, kbch);
            if ((int)v.size() != nbch) { badBch += nbch; continue; }
            for (int i = 0; i < nbch; i++) badBch += v[i] != bch[(size_t)b * nbch + i];
            v.resize(n);
            lc.encode(v);
            for (int i = 0; i < n; i++) badLdpc += v[i] != ldpc[(size_t)b * n + i];
            for (int c = 0; c < cpb; c++) {
                unsigned l = 0;
                for (int p = 0; p < bpc; p++) l = (l << 1) | v[map[c * bpc + p]];
                labels[c] = (uint16_t)l;
                badLab += l != lab[(size_t)b * cpb + c];
            }
            qamMapBlock(f, labels, mine);
            for (int c = 0; c < cpb; c++) badCell += std::abs(mine[c] - cells[(size_t)b * cpb + c]) > 1e-4f;
        }
        tEnc = now() - t0;
        report("BCH", badBch, (long)nb * nbch, "bits");
        report("LDPC", badLdpc, (long)nb * n, "bits");
        report("bit interleaver", badLab, (long)nb * cpb, "cells");
        report("mapper", badCell, (long)nb * cpb, "cells");

        long badCil = 0;
        std::vector<cf32> in(cpb * (size_t)blocks), out;
        for (int fr = 0; fr < frames; fr++) {
            std::copy(cells.begin() + (size_t)fr * blocks * cpb, cells.begin() + (size_t)(fr + 1) * blocks * cpb, in.begin());
            cellInterleave(f, blocks, ti, in, out);
            for (size_t c = 0; c < out.size(); c++) badCil += std::abs(out[c] - cil[(size_t)fr * blocks * cpb + c]) > 1e-4f;
        }
        report("cell/time il.", badCil, (long)nb * cpb, "cells");
    }

    // ---- receive direction
    if (snrDb < 1e8) {
        const BchCode& bc = bchFor(f);
        const LdpcCode& lc = ldpcFor(f);
        const std::vector<int>& map = bitInterleaverMap(f);
        const float sigma = (float)std::sqrt(0.5 * std::pow(10.0, -snrDb / 10.0)); // unit cell power
        std::mt19937 rng(12345);
        std::normal_distribution<float> gauss(0.f, sigma);
        long badFrames = 0, by8 = 0, byFloat = 0, bchFixed = 0, itSum = 0;
        std::vector<cf32> rx(cpb * (size_t)blocks), de(cpb * (size_t)blocks);
        std::vector<float> n0(cpb, sigma * sigma), llrLab((size_t)cpb * bpc), llr(n);
        std::vector<uint8_t> hard;
        double tDec = 0;
        for (int fr = 0; fr < frames; fr++) {
            for (size_t c = 0; c < rx.size(); c++)
                rx[c] = cil[(size_t)fr * blocks * cpb + c] + cf32(gauss(rng), gauss(rng));
            double t0 = now();
            cellDeinterleave(f, blocks, ti, rx.data(), de.data());
            for (int b = 0; b < blocks; b++) {
                qamDemapBlock(f, &de[(size_t)b * cpb], n0.data(), cpb, llrLab.data());
                for (int p = 0; p < n; p++) llr[map[p]] = llrLab[p];
                int it = 0;
                bool ok = lc.decodeFast8(llr, iters, hard, &it);
                if (ok) by8++;
                else { ok = lc.decodeFast(llr, iters, hard, &it); if (ok) byFloat++; }
                itSum += it;
                std::vector<uint8_t> cw(hard.begin(), hard.begin() + nbch);
                int fixed = bc.decode(cw);
                if (fixed > 0) bchFixed += fixed;
                const uint8_t* want = &bbs[((size_t)fr * blocks + b) * kbch];
                if (fixed < 0 || memcmp(cw.data(), want, kbch)) badFrames++;
            }
            tDec += now() - t0;
        }
        printf("  receive at %.1f dB: 8-bit decoder %ld, float decoder %ld, of %d blocks; mean %.1f iterations; BCH corrected %ld bits\n",
               snrDb, by8, byFloat, nb, (double)itSum / nb, bchFixed);
        report("decode", badFrames, nb, "BB frames");
        printf("  this computer, one thread: encode chain %.1f Mbit/s, decode chain %.1f Mbit/s (coded bits)\n",
               nb * (double)n / tEnc / 1e6, nb * (double)n / tDec / 1e6);
    }
    printf("t2_fec_check: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
