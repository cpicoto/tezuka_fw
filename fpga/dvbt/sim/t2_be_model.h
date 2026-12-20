// Bit-accurate integer model of the DVB-T2 hardware receive back end (docs/t2_rx_back_end.md):
// rtl/dvbt2_be_corr.v, dvbt2_be_map.v, dvbt2_be_cells.v, dvbt2_be_demap.v. The tables the RTL
// reads (rtl/dvbt2_be_tab.vh, dvbt2_be_pilot.mem, dvbt2_be_sincos.mem) are written from this
// file by gen_t2_be_tables.cpp. The benches tb_t2_be_*.cpp and tb_t2_rx_be.cpp compare the RTL
// with this model bit for bit, and this model with the software chain (dvbt2_rxword.h,
// dvbt2_frame.h, app/zynqrx t2fec) within stated tolerances.
//
// Needs dvbt2_frame.h (pilot tables, PN sequence) on the include path. Nothing here calls the
// software's frame builder or interleaver code: the benches and the generator do, to compare.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "dvbt2_frame.h"

namespace t2be {

constexpr int kK = DVBT2_K_TOTAL;        // 1705 carriers
constexpr int kRing = 12288;             // cells of the cell memory
constexpr int kNLdpc = 16200;
constexpr int kLlrMean = 24;             // mean |LLR| a block is scaled to
constexpr int kLlrMax = 31;

struct Cfg {
    int pp = 4;             // pilot pattern 1..5, 7
    int data_symbols = 0;   // per frame, the P2 symbols excluded
    int fc = 0;             // 1 = the last symbol is a frame closing symbol
    int l1post_cells = 0;   // L1_POST_SIZE
    int mod = 0, cod = 0;   // PLP_MOD, PLP_COD
    int plp_cells = 0;      // FEC blocks x cells per block
    int ti = 0;             // 1 = one FEC block per TI block (row / column step), 0 = TI off
    int max_iter = 22;
};

inline int ppIdx(int pp) { return pp == 7 ? 5 : pp - 1; }
static const int kCData[6] = {1522, 1532, 1596, 1602, 1632, 1646};
static const int kNFc[6] = {1136, 1420, 1420, 1562, 1562, 1632};
static const int kDx[6] = {3, 6, 6, 12, 12, 24}, kDy[6] = {4, 2, 4, 2, 4, 4};
static const int kSpClass[6] = {1, 1, 2, 2, 3, 3};      // amplitude class of the scattered pilots
// amplitude classes: 0 P2 pilot sqrt(31)/5, 1 4/3, 2 7/4, 3 7/3
static const int kAC[4] = {285, 341, 448, 597};         // round(256 A)
static const int kAAC[4] = {317, 455, 784, 1394};       // round(256 A^2)
static const int kRef[4] = {2281, 2731, 3584, 4779};    // round(2048 A)
static const int kCpb[4] = {8100, 4050, 2700, 2025};    // cells per FEC block
static const int kKldpc[6] = {7200, 9720, 10800, 11880, 12600, 13320};

inline int symbols(const Cfg& c) { return DVBT2_N_P2 + c.data_symbols; }
// 0 P2, 1 data, 2 frame closing
inline int symKind(const Cfg& c, int sym) { return sym < DVBT2_N_P2 ? 0 : (c.fc && sym == symbols(c) - 1) ? 2 : 1; }
inline int symCells(const Cfg& c, int kind) { return kind == 0 ? DVBT2_C_P2 : kind == 2 ? kNFc[ppIdx(c.pp)] : kCData[ppIdx(c.pp)]; }

// ---------------------------------------------------------------------------------------------
// Tables
// ---------------------------------------------------------------------------------------------
struct Tables {
    uint8_t cp[6][kK];          // continual pilot positions per pattern index
    uint8_t p2res[kK];          // P2 carriers reserved for tone reservation
    uint8_t pn[2048];           // frame PN bit per symbol
    uint8_t prbs[kK];           // carrier PRBS
    uint16_t cosq[1024];        // round(2047 cos(2 pi (a + 0.5) / 4096))
    int atan18[16];             // atan(2^-i) in units of 2^-18 turn
    int64_t kg;                 // 128 * 2^16 * CORDIC gain
    Tables() {
        static const uint16_t* const cps[6] = {dvbt2_cp_pp1, dvbt2_cp_pp2, dvbt2_cp_pp3, dvbt2_cp_pp4, dvbt2_cp_pp5, dvbt2_cp_pp7};
        static const int ncp[6] = {45, 42, 42, 43, 42, 45};
        for (int p = 0; p < 6; p++) {
            for (int k = 0; k < kK; k++) cp[p][k] = 0;
            for (int i = 0; i < ncp[p]; i++) cp[p][cps[p][i] % 1632] = 1;
        }
        for (int k = 0; k < kK; k++) p2res[k] = 0;
        for (int i = 0; i < 18; i++) p2res[dvbt2_p2_reserved_2k[i]] = 1;
        for (int i = 0; i < 2048; i++) pn[i] = (dvbt2_pn_table[i >> 3] >> (7 - (i & 7))) & 1;
        int sr = 0x7ff;
        for (int i = 0; i < kK; i++) {
            int b = (sr ^ (sr >> 2)) & 1;
            prbs[i] = (uint8_t)(sr & 1);
            sr >>= 1;
            if (b) sr |= 0x400;
        }
        const double pi = 3.14159265358979323846;
        for (int a = 0; a < 1024; a++) cosq[a] = (uint16_t)std::lround(2047.0 * std::cos(2.0 * pi * (a + 0.5) / 4096.0));
        double g = 1.0;
        for (int i = 0; i < 16; i++) {
            atan18[i] = (int)std::lround(std::atan(std::ldexp(1.0, -i)) / (2.0 * pi) * 262144.0);
            g *= std::sqrt(1.0 + std::ldexp(1.0, -2 * i));
        }
        kg = std::llround(128.0 * 65536.0 * g);
    }
};
inline const Tables& tables() { static Tables t; return t; }

// Carrier type: 0 data, 1 pilot (class in *cls), 2 empty
inline int carType(const Cfg& c, int sym, int k, int* cls) {
    const Tables& t = tables();
    const int p = ppIdx(c.pp), kind = symKind(c, sym), dx = kDx[p], dy = kDy[p];
    if (kind == 0) {
        if (k % 3 == 0) { *cls = 0; return 1; }
        return t.p2res[k] ? 2 : 0;
    }
    *cls = kSpClass[p];
    if (kind == 2) return (k % dx == 0 || k == kK - 1 || (c.pp == 7 && k == kK - 2)) ? 1 : 0;
    if (k == 0 || k == kK - 1 || k % (dx * dy) == dx * (sym % dy)) return 1;
    if (t.cp[p][k]) { *cls = 1; return 1; }
    return 0;
}

inline int sat(int64_t v, int lim) { return (int)(v > lim ? lim : v < -lim ? -lim : v); }

// e^{j phase}, phase in units of 2^-24 turn; 13-bit result
inline void rotate(int re, int im, uint32_t phase, int* ore, int* oim) {
    const Tables& t = tables();
    const int idx = (int)((phase >> 12) & 0xfff), q = idx >> 10, a = idx & 1023;
    const int c = t.cosq[a], s = t.cosq[1023 - a];
    int cr, sr;
    switch (q) {
    case 0: cr = c; sr = s; break;
    case 1: cr = -s; sr = c; break;
    case 2: cr = -c; sr = -s; break;
    default: cr = s; sr = -c; break;
    }
    *ore = (re * cr - im * sr + 1024) >> 11;
    *oim = (re * sr + im * cr + 1024) >> 11;
}

// CORDIC, vectoring: angle in units of 2^-18 turn (0 .. 2^18 - 1), magnitude times the CORDIC gain
inline void cordic(int32_t x, int32_t y, int* ang, int32_t* mag) {
    const Tables& t = tables();
    int a = 0;
    if (x < 0) { x = -x; y = -y; a = 1 << 17; }
    for (int i = 0; i < 16; i++) {
        int32_t xn, yn;
        if (y >= 0) { xn = x + (y >> i); yn = y - (x >> i); a += t.atan18[i]; }
        else { xn = x - (y >> i); yn = y + (x >> i); a -= t.atan18[i]; }
        x = xn; y = yn;
    }
    *ang = a & 0x3ffff;
    *mag = x;
}

inline int s12(uint32_t v) { v &= 0xfff; return (v & 0x800) ? (int)v - 4096 : (int)v; }

// ---------------------------------------------------------------------------------------------
// dvbt2_be_corr: per-symbol correction
// ---------------------------------------------------------------------------------------------
struct Corr {
    int32_t theta = 0;      // slope, 2^-24 turn per carrier
    int eref = 0;           // largest CSI exponent of the previous record
    // results of the last symbol
    std::vector<int16_t> cre, cim;      // the data cells, carrier order, unit amplitude = 128
    std::vector<int16_t> fre, fim;      // all 1705 carriers after pass 2, unit amplitude = 2048
    int64_t noise = 0;                  // sum over the pilots (data and frame closing symbols)
    int npil = 0;
    uint32_t g16 = 0;
    int d = 0, argc = 0;

    // the CSI exponent tracker sees every record, also outside a frame
    void track(const uint32_t* w) {
        int emax = 0;
        for (int k = 0; k < kK; k++) { int e = (int)(w[k] >> 26); if (e > emax) emax = e; }
        eref = emax;
    }

    // w: the 1705 carrier words of the record of symbol `sym`
    void symbol(const Cfg& c, int sym, const uint32_t* w) {
        const Tables& t = tables();
        const int kind = symKind(c, sym), pnb = t.pn[sym & 2047];
        if (sym == 0) theta = 0;
        int64_t S[2][2] = {{0, 0}, {0, 0}}, WW[2] = {0, 0};
        uint32_t ph = (uint32_t)(852 * theta) & 0xffffff;
        int emax = 0;
        for (int k = 0; k < kK; k++) {
            int vr, vi, cls = 0;
            rotate(s12(w[k]), s12(w[k] >> 12), ph, &vr, &vi);
            ph = (ph - (uint32_t)theta) & 0xffffff;
            const int e = (int)(w[k] >> 26);
            if (e > emax) emax = e;
            if (carType(c, sym, k, &cls) != 1) continue;
            int sh = e - eref + 6;
            if (sh < 0) continue;
            if (sh > 7) sh = 7;
            const int h = k >= 852, neg = t.prbs[k] ^ pnb;
            const int64_t pr = (int64_t)vr * kAC[cls], pi = (int64_t)vi * kAC[cls];
            S[h][0] += (neg ? -pr : pr) * (1 << sh);
            S[h][1] += (neg ? -pi : pi) * (1 << sh);
            WW[h] += (int64_t)kAAC[cls] << sh;
        }
        eref = emax;
        // between the passes
        int64_t ww = WW[0] + WW[1];
        int n = 0;
        while ((ww >> n) >= 8192) n++;
        int a0, a1;
        int32_t m0, m1;
        cordic((int32_t)(S[0][0] >> n), (int32_t)(S[0][1] >> n), &a0, &m0);
        cordic((int32_t)(S[1][0] >> n), (int32_t)(S[1][1] >> n), &a1, &m1);
        if (WW[0] == 0) a0 = a1;
        if (WW[1] == 0) a1 = a0;
        int phi = (a1 - a0) & 0x3ffff;
        if (phi & 0x20000) phi -= 0x40000;
        d = (int)(((int64_t)phi * 4920 + 32768) >> 16);
        theta = sat((int64_t)theta + d, 524287);
        argc = (a0 + (phi >> 1)) & 0x3ffff;
        const int64_t msum = (int64_t)m0 + m1, num = (ww >> n) * t.kg;
        int64_t q = msum > 0 ? num / msum : 65535;
        g16 = (uint32_t)(q > 65535 ? 65535 : q);
        // pass 2
        cre.clear(); cim.clear();
        fre.assign(kK, 0); fim.assign(kK, 0);
        noise = 0; npil = 0;
        ph = ((uint32_t)(852 * theta) - ((uint32_t)argc << 6)) & 0xffffff;
        for (int k = 0; k < kK; k++) {
            int vr, vi, cls = 0;
            rotate(s12(w[k]), s12(w[k] >> 12), ph, &vr, &vi);
            ph = (ph - (uint32_t)theta) & 0xffffff;
            const int fr = sat(((int64_t)vr * g16 + 2048) >> 12, 8191), fi = sat(((int64_t)vi * g16 + 2048) >> 12, 8191);
            fre[(size_t)k] = (int16_t)fr; fim[(size_t)k] = (int16_t)fi;
            const int ty = carType(c, sym, k, &cls);
            if (ty == 0) {
                cre.push_back((int16_t)sat((fr + 8) >> 4, 255));
                cim.push_back((int16_t)sat((fi + 8) >> 4, 255));
            } else if (ty == 1 && kind != 0) {
                const int ref = (t.prbs[k] ^ pnb) ? -kRef[cls] : kRef[cls];
                const int er = sat((fr - ref + 2) >> 2, 2047), ei = sat((fi + 2) >> 2, 2047);
                noise += (int64_t)er * er + (int64_t)ei * ei;
                npil++;
            }
        }
    }
};

// ---------------------------------------------------------------------------------------------
// dvbt2_be_map: frequency de-interleaver table, frame de-mapper, block marks
// ---------------------------------------------------------------------------------------------
// H of a symbol of n cells and parity par: cell i of the symbol belongs at position h[i]
inline std::vector<uint16_t> freqTable(int par, int n) {
    static const uint8_t perm[2][10] = {{4, 3, 9, 6, 2, 8, 1, 5, 7, 0}, {6, 9, 4, 8, 5, 1, 0, 7, 2, 3}};
    std::vector<uint16_t> h;
    int lfsr = 0;
    for (int i = 0; i < 2048; i++) {
        if (i < 2) lfsr = 0;
        else if (i == 2) lfsr = 1;
        else lfsr = (lfsr >> 1) | (((lfsr ^ (lfsr >> 3)) & 1) << 9);
        int v = (i & 1) << 10;
        for (int b = 0; b < 10; b++) v |= ((lfsr >> b) & 1) << perm[par][b];
        if (v < n) h.push_back((uint16_t)v);
    }
    return h;
}

struct FifoWord {           // what dvbt2_be_map sends to the decoder clock domain
    int type;               // 0 cell, 1 block, 2 noise, 3 frame end
    int addr, re, im;       // cell
    int frame, blk, base;   // block
    int64_t noise;          // noise
    int abort, pilots;      // frame end
    uint64_t pack() const {
        switch (type) {
        case 0: return ((uint64_t)addr << 18) | ((uint64_t)(re & 0x1ff) << 9) | (uint64_t)(im & 0x1ff);
        case 1: return (1ull << 34) | ((uint64_t)(frame & 0xff) << 24) | ((uint64_t)blk << 14) | (uint64_t)base;
        case 2: return (2ull << 34) | (uint64_t)(noise > 0x3ffffffffll ? 0x3ffffffffll : noise);
        default: return (3ull << 34) | ((uint64_t)abort << 33) | ((uint64_t)(pilots & 0xfffff) << 8) | (uint64_t)(frame & 0xff);
        }
    }
};

struct Map {
    int ibase = 0, abase = 0, bbase = 0, blk = 0, blkEnd = 0, frame = 0;
    void frameStart(const Cfg& c) { ibase = 0; abase = bbase; blk = 0; blkEnd = kCpb[c.mod]; }
    // the data cells of symbol `sym` after pass 2, in carrier order
    void symbol(const Cfg& c, int sym, const std::vector<int16_t>& re, const std::vector<int16_t>& im, std::vector<FifoWord>& out) {
        const int kind = symKind(c, sym), n = symCells(c, kind), l1 = 230 + c.l1post_cells / 8;
        if (sym == 0) frameStart(c);
        const std::vector<uint16_t> h = freqTable(sym & 1, n);
        for (int i = 0; i < n && i < (int)re.size(); i++) {
            const int off = kind == 0 ? (int)h[(size_t)i] - l1 : (int)h[(size_t)i];
            if (off < 0 || ibase + off >= c.plp_cells) continue;
            FifoWord w{};
            w.type = 0; w.addr = (abase + off) % kRing; w.re = re[(size_t)i]; w.im = im[(size_t)i];
            out.push_back(w);
        }
        const int step = kind == 0 ? DVBT2_C_P2 - l1 : n;
        ibase += step;
        abase = (abase + step) % kRing;
        while (blkEnd <= ibase && blkEnd <= c.plp_cells) {
            FifoWord w{};
            w.type = 1; w.frame = frame; w.blk = blk; w.base = bbase;
            out.push_back(w);
            bbase = (bbase + kCpb[c.mod]) % kRing;
            blk++; blkEnd += kCpb[c.mod];
        }
    }
    void frameEnd(int64_t noise, int pilots, std::vector<FifoWord>& out) {
        FifoWord a{}, b{};
        a.type = 2; a.noise = noise;
        b.type = 3; b.abort = 0; b.pilots = pilots; b.frame = frame;
        out.push_back(a); out.push_back(b);
        frame = (frame + 1) & 0xff;
    }
    void abort(std::vector<FifoWord>& out) {
        FifoWord b{};
        b.type = 3; b.abort = 1; b.pilots = 0; b.frame = frame;
        out.push_back(b);
        frame = (frame + 1) & 0xff;
        // the next frame starts where the next FEC block would have: nothing to reset
    }
};

// ---------------------------------------------------------------------------------------------
// dvbt2_be_cells: read order of a FEC block
// ---------------------------------------------------------------------------------------------
struct CellPerm { int cells, degree, taps; };       // taps: bit mask of the LFSR feedback
static const CellPerm kCellPerm[4] = {{8100, 13, 0x53}, {4050, 12, 0x5}, {2700, 12, 0x5}, {2025, 11, 0x9}};

// position in the block (as stored: PLP order) of de-interleaved cell w, for w = 0 .. cells - 1
inline std::vector<int> cellOrder(int mod, int ti) {
    const CellPerm& p = kCellPerm[mod];
    std::vector<int> o;
    const int rows = p.cells / 5;
    int l = 0;
    for (int i = 0; i < (1 << p.degree); i++) {
        if (i < 2) l = 0;
        else if (i == 2) l = 1;
        else {
            int r = 0;
            for (int b = 0; b < 13; b++) if ((p.taps >> b) & 1) r ^= (l >> b) & 1;
            l = ((l & ((1 << (p.degree - 1)) - 1)) >> 1) | (r << (p.degree - 2));
        }
        l |= (i & 1) << (p.degree - 1);
        if (l >= p.cells) continue;
        o.push_back(ti ? 5 * (l % rows) + l / rows : l);
    }
    return o;
}

// ---------------------------------------------------------------------------------------------
// dvbt2_be_demap: metrics, scale, write address in the LDPC decoder's input buffer
// ---------------------------------------------------------------------------------------------
struct DemapTab {
    int nth[4];             // thresholds per constellation
    int th[4][7];           // |y| >= th: one region further
    int S[4][4][8], C[4][4][8];     // [mod][axis bit][region]
    int cols[4], rows[4];
    int mux[4][12], twist[4][12];
    DemapTab() {
        static const int lev[4][16] = {{1, -1}, {3, 1, -3, -1}, {7, 5, 1, 3, -7, -5, -1, -3},
                                       {15, 13, 9, 11, 1, 3, 7, 5, -15, -13, -9, -11, -1, -3, -7, -5}};
        static const double norm[4] = {2.0, 10.0, 42.0, 170.0};
        for (int m = 0; m < 4; m++) {
            const int nb = m + 1, nl = 1 << nb;
            const double rt = std::sqrt(norm[m]);
            nth[m] = nl / 2 - 1;
            for (int j = 0; j < 7; j++) th[m][j] = j < nth[m] ? (int)std::ceil(2.0 * (j + 1) * 128.0 / rt) : 511;
            for (int b = 0; b < 4; b++)
                for (int r = 0; r < 8; r++) {
                    S[m][b][r] = C[m][b][r] = 0;
                    if (b >= nb || r > nth[m]) continue;
                    const int u = 2 * r + 1;
                    int l0 = 0, l1 = 0, d0 = 1 << 30, d1 = 1 << 30;
                    for (int i = 0; i < nl; i++) {
                        const int dd = (u - lev[m][i]) * (u - lev[m][i]);
                        if ((i >> (nb - 1 - b)) & 1) { if (dd < d1) { d1 = dd; l1 = lev[m][i]; } }
                        else if (dd < d0) { d0 = dd; l0 = lev[m][i]; }
                    }
                    S[m][b][r] = l0 - l1;
                    C[m][b][r] = (int)std::lround((l1 * l1 - l0 * l0) * 64.0 / rt);
                }
        }
        static const int tw16[8] = {0, 0, 0, 1, 7, 20, 20, 21}, tw64[12] = {0, 0, 0, 2, 2, 2, 3, 3, 3, 6, 7, 7};
        static const int mx16[8] = {7, 1, 3, 5, 2, 4, 6, 0}, mx64[12] = {11, 8, 5, 2, 10, 7, 4, 1, 9, 6, 3, 0}, mx256[8] = {7, 2, 4, 1, 6, 3, 5, 0};
        for (int m = 0; m < 4; m++) for (int i = 0; i < 12; i++) mux[m][i] = twist[m][i] = 0;
        cols[0] = 2; cols[1] = 8; cols[2] = 12; cols[3] = 8;
        for (int m = 0; m < 4; m++) rows[m] = kNLdpc / cols[m];
        for (int i = 0; i < 8; i++) { mux[1][i] = mx16[i]; twist[1][i] = tw16[i]; mux[3][i] = mx256[i]; twist[3][i] = tw16[i]; }
        for (int i = 0; i < 12; i++) { mux[2][i] = mx64[i]; twist[2][i] = tw64[i]; }
    }
};
inline const DemapTab& demapTab() { static DemapTab t; return t; }

// metric of label bit e (0 = first bit of the cell) of cell (re, im)
inline int metric(int mod, int e, int re, int im) {
    const DemapTab& t = demapTab();
    const int y = (e & 1) ? im : re, b = e >> 1, ay = y < 0 ? -y : y;
    int r = 0;
    for (int j = 0; j < t.nth[mod]; j++) if (ay >= t.th[mod][j]) r++;
    const int m = t.S[mod][b][r] * ay + t.C[mod][b][r];
    return (b == 0 && y < 0) ? -m : m;
}

// word and lane in the LDPC decoder's input buffer of label bit e of de-interleaved cell w
inline void llrAddr(int mod, int cod, int w, int e, int* word, int* lane) {
    const DemapTab& t = demapTab();
    const int bits = 2 * (mod + 1), kg = kKldpc[cod] / 360, q = 45 - kg;
    int g, m;
    if (mod == 0) {
        const int n = 2 * w + e;
        if (n < kKldpc[cod]) { g = n / 360; m = n % 360; }
        else { const int j = n - kKldpc[cod]; g = kg + j % q; m = j / q; }
    } else {
        const int cpr = t.cols[mod] / bits, j = w / cpr, c = t.mux[mod][(w % cpr) * bits + e], rows = t.rows[mod];
        const int n = c * rows + ((j - t.twist[mod][c]) % rows + rows) % rows;
        g = n / 360; m = n % 360;
    }
    *word = g * 9 + m % 9;
    *lane = m / 9;
}

inline uint32_t llrGain(int64_t sum) {
    const int64_t num = (int64_t)kLlrMean * kNLdpc * 65536;
    if (sum <= 0) return 65535;
    const int64_t q = num / sum;
    return (uint32_t)(q > 65535 ? 65535 : q);
}
inline int llrOf(int m, uint32_t g16) { return sat(((int64_t)m * g16 + 32768) >> 16, kLlrMax); }

// Gain of the first block after a reset: from the mean |metric| of the noiseless constellation
inline uint32_t llrGain0(int mod) {
    static const int lev[4][16] = {{1, -1}, {3, 1, -3, -1}, {7, 5, 1, 3, -7, -5, -1, -3},
                                   {15, 13, 9, 11, 1, 3, 7, 5, -15, -13, -9, -11, -1, -3, -7, -5}};
    static const double norm[4] = {2.0, 10.0, 42.0, 170.0};
    const int nb = mod + 1, nl = 1 << nb;
    int64_t sum = 0;
    for (int i = 0; i < nl; i++) {
        const int y = (int)std::lround(lev[mod][i] * 128.0 / std::sqrt(norm[mod]));
        for (int b = 0; b < nb; b++) { const int m = metric(mod, 2 * b, y, 0); sum += m < 0 ? -m : m; }
    }
    return llrGain(sum * kNLdpc / (nl * nb));
}

// One FEC block, the demapper alone: `re`, `im` are the block's cells in de-interleaved order (unit =
// 128), `g` the gain: llrGain0() for the first block after a reset, then llrGain() of the sum the
// block before returned. Writes the 16200 LLRs in codeword order (what the decoder's memory holds
// after the writes) and returns the sum of |metric| of this block.
inline int64_t demapCells(int mod, int cod, const int16_t* re, const int16_t* im, uint32_t g, int8_t* llrCw) {
    const int bits = 2 * (mod + 1), cpb = kCpb[mod], kg = kKldpc[cod] / 360, q = 45 - kg;
    int64_t sum = 0;
    for (int w = 0; w < cpb; w++)
        for (int e = 0; e < bits; e++) {
            int word, lane;
            llrAddr(mod, cod, w, e, &word, &lane);
            // (word, lane) back to the codeword index
            const int grp = word / 9, m = word % 9 + 9 * lane;
            const int bit = grp < kg ? grp * 360 + m : kKldpc[cod] + (grp - kg) + q * m;
            const int mt = metric(mod, e, re[w], im[w]);
            sum += mt < 0 ? -mt : mt;
            llrCw[bit] = (int8_t)llrOf(mt, g);
        }
    return sum;
}

// The same from the block's cells as stored in the cell memory (PLP order): cell de-interleaver first
inline int64_t demapBlock(int mod, int cod, int ti, const int16_t* re, const int16_t* im, uint32_t g, int8_t* llrCw) {
    const std::vector<int> order = cellOrder(mod, ti);
    std::vector<int16_t> r(order.size()), i(order.size());
    for (size_t w = 0; w < order.size(); w++) { r[w] = re[order[w]]; i[w] = im[order[w]]; }
    return demapCells(mod, cod, r.data(), i.data(), g, llrCw);
}

} // namespace t2be
