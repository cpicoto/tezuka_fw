// DVB-T2 receive back end, see dvbt2_rx.h. The coding is the T2 library of app/zynqrx
// (dect2/t2fec.h, dect2/ldpc.h); the framing is dvbt2_frame.h.
//
// Build: C++20, with app/zynqrx/src/t2fec.cpp, t2fec_tables.cpp and ldpc.cpp,
//        -I app/zynqrx/include -I app/zynqrx/src
#include "dvbt2_rx.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#include "dect2/t2fec.h"
#include "dvbt2_fast.h"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

using namespace dect2;

static_assert(sizeof(cf32) == sizeof(dvbt2_cf), "cell layouts differ");

namespace {

const float kKnown = 30.0f; // LLR of a bit known to be 0 (shortening)
const float kClamp = 20.0f;
// The L1 codes: at low signal the bits are right long before the last check is, so the CRC is tried
// after a few iterations, and only then come all of them
const int kL1Iter[2] = {8, 50};

float clampLlr(float v) { return v > kClamp ? kClamp : (v < -kClamp ? -kClamp : v); }

// Codes and tables shared by every L1 decode
struct L1Codes {
    dvbt2_frame_t probe; // any valid configuration: the P2 symbols look the same in all of them
    std::unique_ptr<LdpcCode> pre;
    const LdpcCode* post;
    std::unique_ptr<BchCode> bch;
    L1Codes() {
        dvbt2_cfg_t c;
        memset(&c, 0, sizeof c);
        c.pp = 4; c.num_t2_frames = 2; c.data_symbols = 16; c.fec_blocks = 1;
        dvbt2_frame_init(&probe, &c);
        std::vector<std::vector<int>> rows;
        for (int r = 0; r < 9; r++) {
            const uint16_t* row = &dvbt2_ldpc_1_4s[r * 13];
            rows.emplace_back(row + 1, row + 1 + row[0]);
        }
        pre.reset(new LdpcCode(3240, 16200, rows));
        PlpFec half;
        half.shortFrame = true;
        half.rate = 0;
        post = &ldpcFor(half); // the L1-post code is the 16200-bit rate 1/2 code of the PLPs
        bch.reset(new BchCode(true, 12));
    }
};
const L1Codes& l1Codes() {
    static L1Codes c;
    return c;
}

unsigned getBits(const uint8_t* b, int& pos, int n) {
    unsigned v = 0;
    for (int i = 0; i < n; i++) v = (v << 1) | b[pos++];
    return v;
}

bool crc32Ok(const std::vector<uint8_t>& cw, int n) {
    uint8_t tmp[400];
    memcpy(tmp, cw.data(), (size_t)n);
    dvbt2_crc32(tmp, n);
    return memcmp(tmp + n, cw.data() + n, 32) == 0;
}

// Max-log LLRs (positive = bit 0) of the `bits` bits of one L1 cell, first bit first
void l1CellLlr(int l1_mod, int bits, dvbt2_cf y, float n0, float* llr) {
    float d0[6], d1[6];
    for (int e = 0; e < bits; e++) d0[e] = d1[e] = 1e30f;
    for (unsigned v = 0; v < (1u << bits); v++) {
        dvbt2_cf p = dvbt2_l1_point(l1_mod, v);
        float d = (y.re - p.re) * (y.re - p.re) + (y.im - p.im) * (y.im - p.im);
        for (int e = 0; e < bits; e++) {
            float& m = ((v >> (bits - 1 - e)) & 1) ? d1[e] : d0[e];
            if (d < m) m = d;
        }
    }
    for (int e = 0; e < bits; e++) llr[e] = clampLlr((d1[e] - d0[e]) / (2.0f * n0));
}

} // namespace

static int dvbt2_rx_l1_run(const dvbt2_cf* p2, float n0, dvbt2_cfg_t* cfg, dvbt2_l1_info_t* info) {
    const L1Codes& k = l1Codes();
    std::vector<dvbt2_cf> de((size_t)DVBT2_N_P2 * DVBT2_C_P2), pre(DVBT2_L1PRE_CELLS), post(DVBT2_L1POST_MAX);
    std::vector<float> llr(16200);
    std::vector<uint8_t> hard, mark(12960);
    dvbt2_l1_info_t dummy;
    if (!info) info = &dummy;
    memset(cfg, 0, sizeof *cfg);
    memset(info, 0, sizeof *info);
    if (n0 < 0.02f) n0 = 0.02f; // keeps the LLRs of a clean signal in range

    for (int l = 0; l < DVBT2_N_P2; l++)
        dvbt2_freq_deinterleave_sym(&k.probe, l, p2 + l * DVBT2_C_P2, de.data() + l * DVBT2_C_P2);
    dvbt2_l1_demap(de.data(), 0, pre.data(), nullptr);

    // ---- L1-pre: 200 bits, 2872 zeros, 168 BCH bits, then the parity bits that were not punctured
    {
        int c = 0;
        for (int i = 0; i < 200; i++) llr[(size_t)i] = clampLlr(2.0f * pre[(size_t)c++].re / n0);
        for (int i = 200; i < 3072; i++) llr[(size_t)i] = kKnown;
        for (int i = 3072; i < 3240; i++) llr[(size_t)i] = clampLlr(2.0f * pre[(size_t)c++].re / n0);
        std::fill(mark.begin(), mark.end(), 0);
        dvbt2_puncture(mark.data(), dvbt2_punc_pre, 31 * 360 + 328, 36);
        for (int i = 0; i < 12960; i++) llr[(size_t)(3240 + i)] = mark[(size_t)i] == 2 ? 0.0f : clampLlr(2.0f * pre[(size_t)c++].re / n0);
    }
    std::vector<uint8_t> cw;
    bool good = false;
    for (int t = 0; t < 2 && !good; t++) {
        k.pre->decodeFast(llr, kL1Iter[t], hard, &info->pre_iterations);
        cw.assign(hard.begin(), hard.begin() + 3240);
        info->pre_bch = k.bch->decode(cw);
        good = crc32Ok(cw, 168);
    }
    if (!good) return 1;

    int pos = 0, type, bwt, rep, papr, l1cod, l1fec, postSize, postInfo, txid, regen, postExt, numRf, postScr, lite;
    type = (int)getBits(cw.data(), pos, 8);
    bwt = (int)getBits(cw.data(), pos, 1);
    info->s1 = (int)getBits(cw.data(), pos, 3);
    info->s2 = (int)getBits(cw.data(), pos, 4);
    rep = (int)getBits(cw.data(), pos, 1);
    cfg->gi = (int)getBits(cw.data(), pos, 3);
    papr = (int)getBits(cw.data(), pos, 4);
    cfg->l1_mod = (int)getBits(cw.data(), pos, 4);
    l1cod = (int)getBits(cw.data(), pos, 2);
    l1fec = (int)getBits(cw.data(), pos, 2);
    postSize = (int)getBits(cw.data(), pos, 18);
    postInfo = (int)getBits(cw.data(), pos, 18);
    cfg->pp = (int)getBits(cw.data(), pos, 4) + 1;
    txid = (int)getBits(cw.data(), pos, 8);
    cfg->cell_id = (int)getBits(cw.data(), pos, 16);
    cfg->network_id = (int)getBits(cw.data(), pos, 16);
    cfg->t2_system_id = (int)getBits(cw.data(), pos, 16);
    cfg->num_t2_frames = (int)getBits(cw.data(), pos, 8);
    cfg->data_symbols = (int)getBits(cw.data(), pos, 12);
    regen = (int)getBits(cw.data(), pos, 3);
    postExt = (int)getBits(cw.data(), pos, 1);
    numRf = (int)getBits(cw.data(), pos, 3);
    getBits(cw.data(), pos, 3); // CURRENT_RF_IDX
    cfg->t2_version = (int)getBits(cw.data(), pos, 4);
    postScr = (int)getBits(cw.data(), pos, 1);
    lite = (int)getBits(cw.data(), pos, 1);
    // the two bits before only mean something from version 1.3.1 on (EN 302 755 clause 7.2.2)
    cfg->l1_scrambled = cfg->t2_version >= 2 && postScr;
    (void)txid; (void)regen; (void)lite;

    cfg->lite = info->s1 == DVBT2_S1_LITE;

    // what this back end handles: 2K SISO, T2-Base or T2-Lite, one RF, L1-post of one PLP with the 16k rate 1/2 code
    int eta = cfg->l1_mod == 0 ? 1 : 2 * cfg->l1_mod;
    bool known = type == 0 && bwt == 0 && (info->s1 == 0 || info->s1 == DVBT2_S1_LITE) && (info->s2 >> 1) == 0 && rep == 0 && cfg->gi <= 3 && papr == 0 &&
                 cfg->l1_mod <= 3 && l1cod == 0 && l1fec == 0 && postExt == 0 && numRf == 1 && postInfo == DVBT2_L1POST_INFO &&
                 cfg->t2_version <= 2;
    int nPuncTemp = (6 * (7032 - 350)) / 5, nPostTemp = 350 + 168 + 9000 - nPuncTemp;
    int nPost = known ? (nPostTemp + eta * DVBT2_N_P2 - 1) / (eta * DVBT2_N_P2) * eta * DVBT2_N_P2 : 0;
    int nPunc = nPuncTemp - (nPost - nPostTemp);
    if (!known || postSize != nPost / eta) return 3;

    // ---- L1-post
    dvbt2_l1_demap(de.data(), postSize, pre.data(), post.data());
    std::vector<float> lb((size_t)nPost);
    if (cfg->l1_mod >= 2) {
        static const uint8_t mux16[8] = {7, 1, 3, 5, 2, 4, 6, 0};
        static const uint8_t mux64[12] = {11, 8, 5, 2, 10, 7, 4, 1, 9, 6, 3, 0};
        const uint8_t* mux = cfg->l1_mod == 2 ? mux16 : mux64;
        int cols = 2 * eta, rows = nPost / cols;
        float two[12];
        for (int r = 0; r < rows; r++) {
            l1CellLlr(cfg->l1_mod, eta, post[(size_t)(2 * r)], n0, two);
            l1CellLlr(cfg->l1_mod, eta, post[(size_t)(2 * r + 1)], n0, two + eta);
            for (int e = 0; e < cols; e++) lb[(size_t)(rows * mux[e] + r)] = two[e];
        }
    } else {
        for (int i = 0; i < postSize; i++) l1CellLlr(cfg->l1_mod, eta, post[(size_t)i], n0, &lb[(size_t)(i * eta)]);
    }
    {
        const uint8_t* order = cfg->l1_mod == 2 ? dvbt2_punc_post_16 : cfg->l1_mod == 3 ? dvbt2_punc_post_64 : dvbt2_punc_post_qpsk;
        int c = 0;
        for (int i = 0; i < 350; i++) llr[(size_t)i] = lb[(size_t)c++];
        for (int i = 350; i < 7032; i++) llr[(size_t)i] = kKnown;
        for (int i = 7032; i < 7200; i++) llr[(size_t)i] = lb[(size_t)c++];
        std::fill(mark.begin(), mark.end(), 0);
        dvbt2_puncture(mark.data(), order, nPunc, 25);
        for (int i = 0; i < 9000; i++) llr[(size_t)(7200 + i)] = mark[(size_t)i] == 2 ? 0.0f : lb[(size_t)c++];
    }
    good = false;
    for (int t = 0; t < 2 && !good; t++) {
        k.post->decodeFast(llr, kL1Iter[t], hard, &info->post_iterations);
        cw.assign(hard.begin(), hard.begin() + 7200);
        info->post_bch = k.bch->decode(cw);
        if (cfg->l1_scrambled) {
            int sr = 0x4A80;
            for (int i = 0; i < 350; i++) cw[(size_t)i] ^= (uint8_t)dvbt2_prbs15(&sr);
        }
        good = crc32Ok(cw, DVBT2_L1POST_INFO);
    }
    if (!good) return 2;

    pos = 0;
    int subSlices = (int)getBits(cw.data(), pos, 15);
    info->num_plp = (int)getBits(cw.data(), pos, 8);
    int numAux = (int)getBits(cw.data(), pos, 4);
    getBits(cw.data(), pos, 8); // AUX_CONFIG_RFU
    getBits(cw.data(), pos, 3); // RF_IDX
    cfg->frequency = getBits(cw.data(), pos, 32);
    cfg->plp_id = (int)getBits(cw.data(), pos, 8);
    int plpType = (int)getBits(cw.data(), pos, 3);
    int payload = (int)getBits(cw.data(), pos, 5);
    getBits(cw.data(), pos, 1); // FF_FLAG
    getBits(cw.data(), pos, 3); // FIRST_RF_IDX
    getBits(cw.data(), pos, 8); // FIRST_FRAME_IDX
    cfg->plp_group_id = (int)getBits(cw.data(), pos, 8);
    cfg->plp_cod = (int)getBits(cw.data(), pos, 3);
    cfg->plp_mod = (int)getBits(cw.data(), pos, 3);
    cfg->plp_rotation = (int)getBits(cw.data(), pos, 1);
    info->plp_fec_type = (int)getBits(cw.data(), pos, 2);
    info->plp_num_blocks_max = (int)getBits(cw.data(), pos, 10);
    int frameInterval = (int)getBits(cw.data(), pos, 8);
    cfg->ti_blocks = (int)getBits(cw.data(), pos, 8);
    int tiType = (int)getBits(cw.data(), pos, 1);
    getBits(cw.data(), pos, 1);  // IN_BAND_A_FLAG
    getBits(cw.data(), pos, 1);  // IN_BAND_B_FLAG
    getBits(cw.data(), pos, 11); // reserved
    info->plp_mode = (int)getBits(cw.data(), pos, 2);
    getBits(cw.data(), pos, 1);  // STATIC_FLAG
    getBits(cw.data(), pos, 1);  // STATIC_PADDING_FLAG
    getBits(cw.data(), pos, 2);  // FEF_LENGTH_MSB
    getBits(cw.data(), pos, 30); // reserved
    info->frame_idx = (int)getBits(cw.data(), pos, 8);
    getBits(cw.data(), pos, 22); // SUB_SLICE_INTERVAL
    getBits(cw.data(), pos, 22); // TYPE_2_START
    getBits(cw.data(), pos, 8);  // L1_CHANGE_COUNTER
    getBits(cw.data(), pos, 3);  // START_RF_IDX
    getBits(cw.data(), pos, 8);  // reserved
    getBits(cw.data(), pos, 8);  // PLP_ID
    int plpStart = (int)getBits(cw.data(), pos, 22);
    info->plp_num_blocks = (int)getBits(cw.data(), pos, 10);
    cfg->fec_blocks = info->plp_num_blocks;
    cfg->hem = info->plp_mode == 2;
    (void)subSlices;
    if (info->num_plp != 1 || numAux != 0 || plpType != 1 || payload != 3 || info->plp_fec_type != 0 || (cfg->plp_cod > 5 && !cfg->lite) ||
        cfg->plp_mod > 3 || frameInterval != 1 || tiType != 0 || plpStart != 0 || cfg->hem || cfg->fec_blocks < 1)
        return 3;
    return 0;
}

// The signalling comes from whoever transmits on the frequency, and this is called from C: an allocation
// that fails must come back as "not decoded" (1), not end the program.
extern "C" int dvbt2_rx_l1(const dvbt2_cf* p2, float n0, dvbt2_cfg_t* cfg, dvbt2_l1_info_t* info) {
    try {
        return dvbt2_rx_l1_run(p2, n0, cfg, info);
    } catch (...) {
        memset(cfg, 0, sizeof *cfg);
        if (info) memset(info, 0, sizeof *info);
        return 1;
    }
}

// ---------------------------------------------------------------------------
// The PLP cells of a frame are kept as pairs of 16-bit integers (DVBT2_RX_ONE = 1.0) in the order
// of the FEC blocks: each cell goes there as it is received, past all three interleavers at once.
// The demapper then writes the soft bits in the order the LDPC decoder wants them, so they are not
// moved again either, and what comes out of the decoder stays packed, eight bits to a byte.
//
// Soft bits: the library's max-log LLR of an axis bit is a sum of straight pieces. With y in units
// of half the distance between two levels, and M levels on the axis, the LLR of its first bit is
//     4 F(M, y),  F(M, y) = sign(y) (|y| + sum over i = 1 .. M/2 - 1 of max(0, |y| - 2 i))
// and that of the next one is the same thing for M / 2 levels at y' = M / 2 - |y|. These are exact,
// not an approximation; only the rounding to integers differs from the library. One noise figure
// goes for the whole frame, so it plays no part: the decoder does not depend on the scale.
//
// Rotated constellations, and blocks the 8-bit decoder cannot do, go through the library.
// ---------------------------------------------------------------------------

struct AxisBit { int axis, depth, sign; };  // which F of which axis a label bit is, and its sign

struct dvbt2_rx {
    dvbt2_frame_t frame;
    PlpFec fec;
    FecDims dims;
    int dfl = 0;
    int pkt_pos = -1;     // byte position in the current packet, -1 = not known yet
    bool have_crc = false; // a whole packet went through the CRC
    uint8_t crc = 0;
    uint8_t crc_tab[256];
    t2fast::CodeBytes code;
    bool by_layers = false;             // the parity bits arrive in the order of the LDPC layers
    bool fast = false;                  // the integer demapper handles this constellation
    t2fast::ColumnMap columns;
    AxisBit axis[8];                    // by label bit
    int unit = 0, mul = 0, lim = 0;     // y = cell * mul >> 14: `unit` is 1 in the formulas above, +-lim the range
    float llr_scale = 0;                // soft bit to the library's LLR, for n0 = 1
    t2fast::Places places;              // cell of the frame as transmitted -> 1 + its place among the PLP cells
    std::vector<uint32_t> plp;          // dvbt2_rx_frame: the cells
    int threads = 1;
    t2fast::Helper helper;              // for threads > 1
    struct Scratch {
        std::vector<int16_t> soft;      // soft bits: information bits, then parity by layers (QPSK: as in the codeword)
        std::vector<int8_t> inf, par;
        std::vector<float> llr, llr_lab, n0;
        std::vector<cf32> cells;
        std::vector<uint8_t> hard;
    };
    Scratch scratch[2];
    std::vector<uint8_t> cw;            // blocks x kLdpc / 8 bytes after LDPC and BCH
    std::vector<int> it, fixed;         // per block: LDPC iterations, BCH result
    bool blocks_only = false;           // opened with dvbt2_rx_open_blocks: no cell buffers
    // the frame in the decoder
    const uint32_t* in = nullptr;
    float in_n0 = 0;
    std::atomic<int> waiting{0};        // dvbt2_rx_set_waiting
    std::atomic<int> hopeless{0};       // blocks of this frame that were no better than noise
};

extern "C" void dvbt2_rx_set_waiting(dvbt2_rx_t* rx, int frames) { rx->waiting.store(frames < 0 ? 0 : frames, std::memory_order_relaxed); }
extern "C" void dvbt2_rx_set_threads(dvbt2_rx_t* rx, int threads) { rx->threads = threads < 1 ? 1 : threads > 2 ? 2 : threads; }

// Which function of which axis each label bit is, from the constellation itself
static bool axisBits(const PlpFec& fec, AxisBit* out) {
    const int nb = fec.mod + 1, bits = 2 * nb, points = 1 << bits;
    static const float norm[4] = {2, 10, 42, 170};
    for (int b = 0; b < bits; b++) {
        bool found = false;
        for (int axis = 0; axis < 2 && !found; axis++)
            for (int depth = 0; depth < nb && !found; depth++) {
                int agree = 0;
                for (int v = 0; v < points; v++) {
                    const cf32 p = qamPoint(fec.mod, false, (unsigned)v);
                    float y = (axis ? p.imag() : p.real()) * std::sqrt(norm[fec.mod]);
                    for (int d = 0; d < depth; d++) y = (float)(1 << (nb - 1 - d)) - std::fabs(y);
                    agree += (y > 0) == (((v >> (bits - 1 - b)) & 1) == 0);
                }
                if (agree != 0 && agree != points) continue;
                out[b] = AxisBit{axis, depth, agree ? 1 : -1};
                found = true;
            }
        if (!found) return false;
    }
    return true;
}

// The longest frame EN 302 755 allows in 2K (250 ms) has under 2 million cells. The L1 fields alone allow
// more than twice that, and the tables below take about 40 bytes a cell while they are built: a signal
// must not be able to ask for that much.
#define DVBT2_RX_MAX_CELLS 2000000

static dvbt2_rx* dvbt2_rx_build(const dvbt2_cfg_t* cfg, int* err, bool blocks_only, dvbt2_rx*& rx) {
    rx = new (std::nothrow) dvbt2_rx;
    if (!rx) { if (err) *err = -4; return nullptr; }
    int rc = dvbt2_frame_init(&rx->frame, cfg);
    if (rc == 0 && rx->frame.frame_cells > DVBT2_RX_MAX_CELLS) rc = -2;
    rx->fec.shortFrame = true;
    rx->fec.rate = cfg->plp_cod;
    rx->fec.mod = cfg->plp_mod;
    rx->fec.rotation = cfg->plp_rotation != 0;
    rx->dims = fecDims(rx->fec);
    if (rc == 0 && (!rx->dims.ok || cfg->hem || cfg->ti_blocks > cfg->fec_blocks)) rc = -1;
    if (rc) { if (err) *err = rc; delete rx; rx = nullptr; return nullptr; }
    rx->dfl = rx->dims.kBch - 80;
    for (int v = 0; v < 256; v++) {
        unsigned c = (unsigned)v;
        for (int k = 0; k < 8; k++) c = (c & 0x80) ? ((c << 1) ^ 0xD5) : (c << 1);
        rx->crc_tab[v] = (uint8_t)c;
    }
    rx->code.init(rx->frame, ldpcFor(rx->fec), rx->dims.kBch);
    rx->blocks_only = blocks_only;
    if (err) *err = 0;
    if (blocks_only) return rx; // what follows is for the cells of whole frames

    // the demapper
    const int mod = rx->fec.mod;
    static const float norm[4] = {2, 10, 42, 170};
    static const int unit[4] = {0, 2048, 512, 128};
    rx->fast = !rx->fec.rotation && axisBits(rx->fec, rx->axis);
    if (mod == 0) { // one bit an axis: the soft bit is the coordinate
        const std::vector<int>& map = bitInterleaverMap(rx->fec);
        // 1/3 and 2/5 send the parity in the order of the layers, the other rates as it is
        const int kl = rx->dims.kLdpc, q = rx->dims.q;
        rx->by_layers = rx->fec.rate > 5;
        for (int i = 0; i < (int)map.size(); i++)
            if (map[(size_t)i] != (rx->by_layers && i >= kl ? kl + q * ((i - kl) % 360) + (i - kl) / 360 : i)) rx->fast = false;
        rx->llr_scale = 2.0f * std::sqrt(2.0f) / (2.0f * DVBT2_RX_ONE);
    } else {
        rx->by_layers = true;
        rx->columns.init(rx->fec, rx->dims);
        rx->fast = rx->fast && rx->columns.ok;
        rx->unit = unit[mod];
        rx->mul = (int)std::lround((double)rx->unit * std::sqrt((double)norm[mod]) / DVBT2_RX_ONE * 16384.0);
        // the library's tables end one unit of amplitude beyond the outermost level
        rx->lim = (int)((double)rx->unit * ((double)((2 << mod) - 1) + std::sqrt((double)norm[mod])));
        rx->llr_scale = 4.0f / ((float)rx->unit * norm[mod]) / 2.0f;
    }

    // where the cells of a frame go: the interleavers run once, on the numbers of the cells
    const size_t cells = (size_t)rx->frame.frame_cells, plp = (size_t)rx->frame.plp_cells;
    {
        std::vector<dvbt2_cf> num(cells), de(cells);
        std::vector<cf32> a(plp), b(plp);
        for (size_t i = 0; i < cells; i++) num[i].re = num[i].im = (float)i; // exact up to 2^24, frames have up to 2 million
        dvbt2_freq_deinterleave(&rx->frame, num.data(), de.data());
        dvbt2_frame_demap(&rx->frame, de.data(), reinterpret_cast<dvbt2_cf*>(a.data()));
        cellDeinterleave(rx->fec, cfg->fec_blocks, cfg->ti_blocks, a.data(), b.data());
        std::vector<int32_t> place(cells, -1);
        for (size_t i = 0; i < plp; i++) place[(size_t)b[i].real()] = (int32_t)i;
        std::vector<int> first(1, 0);
        for (int l = 0; l < rx->frame.symbols; l++) first.push_back(first.back() + dvbt2_symbol_size(&rx->frame, l));
        place.resize((size_t)first.back(), -1);
        rx->places.init(place, first);
    }
    for (auto& s : rx->scratch) {
        s.soft.resize((size_t)rx->dims.nLdpc);
        s.inf.resize((size_t)rx->dims.nLdpc);
        s.par.resize((size_t)rx->code.q * LdpcCode::kQ8Row);
    }
    rx->cw.resize((size_t)cfg->fec_blocks * (size_t)(rx->dims.kLdpc / 8));
    rx->it.resize((size_t)cfg->fec_blocks);
    rx->fixed.resize((size_t)cfg->fec_blocks);
    return rx;
}

// No memory (or any other exception) while the tables are built: -4, as when the handle itself cannot be had.
static dvbt2_rx* dvbt2_rx_new(const dvbt2_cfg_t* cfg, int* err, bool blocks_only) {
    dvbt2_rx* rx = nullptr;
    try {
        return dvbt2_rx_build(cfg, err, blocks_only, rx);
    } catch (...) {
        delete rx;
        if (err) *err = -4;
        return nullptr;
    }
}

extern "C" dvbt2_rx_t* dvbt2_rx_open(const dvbt2_cfg_t* cfg, int* err) { return dvbt2_rx_new(cfg, err, false); }
extern "C" dvbt2_rx_t* dvbt2_rx_open_blocks(const dvbt2_cfg_t* cfg, int* err) { return dvbt2_rx_new(cfg, err, true); }

extern "C" void dvbt2_rx_close(dvbt2_rx_t* rx) { delete rx; }
extern "C" int dvbt2_rx_frame_bytes(const dvbt2_rx_t* rx) { return rx->frame.cfg.fec_blocks * rx->dfl / 8; }
extern "C" const dvbt2_frame_t* dvbt2_rx_layout(const dvbt2_rx_t* rx) { return &rx->frame; }

extern "C" int dvbt2_rx_block_bits(const dvbt2_rx_t* rx) { return rx->dims.kLdpc; }
extern "C" int dvbt2_rx_block_bytes(const dvbt2_rx_t* rx) { return rx->dfl / 8; }

// BCH of one FEC block, packed (kLdpc / 8 bytes), in place. Returns the bits corrected, or -1.
static int bchPacked(const dvbt2_rx* rx, uint8_t* cw) {
    const int msg = rx->dims.kBch / 8, all = rx->dims.kLdpc / 8;
    uint8_t parity[21];
    rx->code.bch(cw, parity);
    if (memcmp(parity, cw + msg, sizeof parity) == 0) return 0;
    std::vector<uint8_t> bits((size_t)all * 8);
    for (int i = 0; i < all; i++) memcpy(&bits[(size_t)i * 8], &rx->code.spreadM[cw[i]], 8);
    const int fixed = bchFor(rx->fec).decode(bits);
    if (fixed > 0)
        for (int i = 0; i < all; i++) {
            unsigned v = 0;
            for (int k = 0; k < 8; k++) v = (v << 1) | bits[(size_t)(i * 8 + k)];
            cw[i] = (uint8_t)v;
        }
    return fixed;
}

// The end of the chain for one FEC block, after LDPC and BCH: BB de-scrambler, BBHEADER, the
// data field back to transport stream bytes (CRC-8 checked, sync bytes restored). `cw` holds
// the kBch bits of the BB frame, packed, and is de-scrambled in place; `fixed` is what
// bchPacked() returned. Writes dfl / 8 bytes to *ts and moves it on; adds to `st`.
// dvbt2_rx_decode and dvbt2_rx_block both end here.
static void dvbt2_rx_bbframe(dvbt2_rx* rx, uint8_t* cw, int fixed, uint8_t*& ts, dvbt2_rx_stats_t& st) {
    const int bytes = rx->dims.kBch / 8, dfl_bytes = rx->dfl / 8;
    const uint8_t* prbs = rx->code.prbs.data();
    if (fixed > 0) st.bch_corrected += fixed;
    const bool good = fixed >= 0;
    if (!good) st.bad_blocks++;
    for (int i = 0; i < bytes; i++) cw[i] ^= prbs[i];
    BbHeader h;
    uint8_t head[80];
    for (int i = 0; i < 10; i++) memcpy(head + 8 * i, &rx->code.spreadM[cw[i]], 8);
    const bool hdr = parseBbHeader(head, h) && !h.hem && h.dfl == rx->dfl && h.syncd % 8 == 0 && h.syncd < 1504;
    if (good && !hdr) st.bad_headers++;
    // SYNCD is the distance to the first packet start; between headers the position just runs on
    if (good && hdr) {
        int want = h.syncd ? 188 - h.syncd / 8 : 0;
        if (want != rx->pkt_pos) { rx->pkt_pos = want; rx->have_crc = false; rx->crc = 0; }
    }
    const uint8_t* in = cw + 10;
    if (rx->pkt_pos < 0) { memcpy(ts, in, (size_t)dfl_bytes); ts += dfl_bytes; return; }
    for (int i = 0; i < dfl_bytes;) {
        if (rx->pkt_pos == 0) {
            // the sync byte position carries the CRC-8 of the packet before
            if (rx->have_crc) {
                st.packets++;
                if (in[i] != rx->crc) st.crc_errors++;
            }
            *ts++ = 0x47;
            i++;
            rx->crc = 0;
            rx->have_crc = true;
            rx->pkt_pos = 1;
            continue;
        }
        const int take = std::min(188 - rx->pkt_pos, dfl_bytes - i);
        uint8_t crc = rx->crc;
        for (int k = 0; k < take; k++) crc = rx->crc_tab[crc ^ in[i + k]];
        memcpy(ts, in + i, (size_t)take);
        rx->crc = crc;
        ts += take;
        i += take;
        rx->pkt_pos += take;
        if (rx->pkt_pos == 188) rx->pkt_pos = 0;
    }
}

extern "C" int dvbt2_rx_block(dvbt2_rx_t* rx, const uint32_t* words, uint8_t* ts, dvbt2_rx_stats_t* stats) {
    const int bytes = rx->dims.kLdpc / 8;
    dvbt2_rx_stats_t st;
    memset(&st, 0, sizeof st);
    st.blocks = 1;
    // bytes in the order of the bits, first bit in bit 7 of a byte, first byte in bits 7:0 of a word
    uint8_t cw[16200 / 8];
    for (int i = 0; i < bytes; i++) cw[i] = (uint8_t)(words[i / 4] >> (8 * (i % 4)));
    int fixed = bchPacked(rx, cw);
    dvbt2_rx_bbframe(rx, cw, fixed, ts, st);
    if (stats) {
        stats->blocks += st.blocks;
        stats->bad_blocks += st.bad_blocks;
        stats->bch_corrected += st.bch_corrected;
        stats->bad_headers += st.bad_headers;
        stats->packets += st.packets;
        stats->crc_errors += st.crc_errors;
    }
    return st.bad_blocks;
}

extern "C" int dvbt2_rx_plp_cells(const dvbt2_rx_t* rx) { return 1 + rx->frame.plp_cells; }

template <class At>
static void putCells(const At* at, int n, const uint16_t* pick, const uint32_t* cells, uint32_t* to) {
    if (pick) for (int i = 0; i < n; i++) to[at[i]] = cells[pick[i]];
    else for (int i = 0; i < n; i++) to[at[i]] = cells[i];
}

extern "C" void dvbt2_rx_put(const dvbt2_rx_t* rx, int sym, int first, int n, const uint16_t* pick, const uint32_t* cells, uint32_t* plp) {
    // place 0 takes the cells that are not the PLP's (L1, dummy cells)
    if (rx->places.wide) {
        for (int i = 0; i < n; i++) plp[rx->places.far_[(size_t)(first + i)] + 1] = cells[pick ? pick[i] : i];
        return;
    }
    const uint16_t* at = &rx->places.near_[(size_t)first];
    const int32_t low = rx->places.low[(size_t)sym];
    // offset 0 is "nowhere" in any symbol, but place `low` belongs to another one: keep it
    const uint32_t keep = plp[low + 1];
    putCells(at, n, pick, cells, plp + low + 1);
    plp[low + 1] = keep;
}

// ---- soft bits ----

// One axis, n cells: its nb bits, from y in the units of rx->unit. `to`: where each goes, `step` apart
static inline void softAxis(const int16_t* __restrict y0, int n, int nb, int unit, const int* sign, int16_t* const* to) {
    int16_t y[256];
    memcpy(y, y0, sizeof y[0] * (size_t)n);
    for (int d = 0; d < nb; d++) {
        const int half = 1 << (nb - 1 - d);       // levels on one side
        const int16_t neg = sign[d] < 0 ? -1 : 0, top = (int16_t)(half * unit);
        int16_t* __restrict o = to[d];
        if (half == 1) {
            for (int i = 0; i < n; i++) o[i] = (int16_t)((y[i] ^ neg) - neg);
            break;
        }
        int16_t a[256], f[256];
        for (int i = 0; i < n; i++) f[i] = a[i] = (int16_t)(y[i] < 0 ? -y[i] : y[i]);
        for (int k = 1; k < half; k++) {
            const int16_t knee = (int16_t)(2 * k * unit);
            for (int i = 0; i < n; i++) f[i] = (int16_t)(f[i] + (a[i] > knee ? a[i] - knee : 0));
        }
        for (int i = 0; i < n; i++) {
            const int16_t m = (int16_t)((y[i] >> 15) ^ neg);
            o[i] = (int16_t)((f[i] ^ m) - m);
            y[i] = (int16_t)(top - a[i]);
        }
    }
}

static void softBits(const dvbt2_rx* rx, const uint32_t* cells, int16_t* soft) {
    const int mod = rx->fec.mod, nb = mod + 1;
    if (mod == 0) {
        const int16_t* __restrict c = reinterpret_cast<const int16_t*>(cells);
        const int16_t n0 = rx->axis[0].sign < 0 ? -1 : 0, n1 = rx->axis[1].sign < 0 ? -1 : 0;
        const int a0 = rx->axis[0].axis, a1 = rx->axis[1].axis;
        int16_t* __restrict o = soft;
        for (int i = 0; i < rx->dims.cellsPerBlock; i++) {
            const int16_t x0 = c[2 * i + a0], x1 = c[2 * i + a1];
            o[2 * i] = (int16_t)((x0 ^ n0) - n0);
            o[2 * i + 1] = (int16_t)((x1 ^ n1) - n1);
        }
        return;
    }
    const t2fast::ColumnMap& cm = rx->columns;
    const int mul = rx->mul, lim = rx->lim, step = 2 * cm.cells;
    int bit[2][4], sign[2][4];      // by axis and depth: the label bit
    for (int b = 0; b < cm.bits; b++) { bit[rx->axis[b].axis][rx->axis[b].depth] = b; sign[rx->axis[b].axis][rx->axis[b].depth] = rx->axis[b].sign; }
    for (size_t cut = 0; cut + 1 < cm.cuts.size(); cut++)
        for (int j = cm.cuts[cut]; j < cm.cuts[cut + 1]; j += 256) {
            const int n = std::min(256, cm.cuts[cut + 1] - j);
            for (int c = 0; c < cm.cells; c++)
                for (int axis = 0; axis < 2; axis++) {
                    const int16_t* __restrict in = reinterpret_cast<const int16_t*>(cells + j * cm.cells) + 2 * c + axis;
                    int16_t y[256];
                    if (step == 4) for (int i = 0; i < n; i++) { int v = (in[4 * i] * mul + 8192) >> 14; v = v > lim ? lim : v; y[i] = (int16_t)(v < -lim ? -lim : v); }
                    else for (int i = 0; i < n; i++) { int v = (in[2 * i] * mul + 8192) >> 14; v = v > lim ? lim : v; y[i] = (int16_t)(v < -lim ? -lim : v); }
                    int16_t* to[4];
                    for (int d = 0; d < nb; d++) to[d] = soft + cm.at(c * cm.bits + bit[axis][d], j);
                    softAxis(y, n, nb, rx->unit, sign[axis], to);
                }
        }
}

static inline void quant8(const int16_t* __restrict x, int8_t* __restrict o, int n, int mul) {
    for (int i = 0; i < n; i++) {
        int v = (x[i] * mul + 16384) >> 15;
        v = v > 31 ? 31 : v;
        o[i] = (int8_t)(v < -31 ? -31 : v);
    }
}

// The signs of 8 n values as n bytes, the first in bit 7
static void packSigns(const int8_t* x, uint8_t* o, int n) {
    int i = 0;
#if defined(__ARM_NEON)
    static const uint8_t w[16] = {128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1};
    const uint8x16_t bit = vld1q_u8(w);
    for (; i + 2 <= n; i += 2) {
        const uint8x16_t v = vandq_u8(vreinterpretq_u8_s8(vshrq_n_s8(vld1q_s8(x + 8 * i), 7)), bit);
        uint8x8_t s = vpadd_u8(vget_low_u8(v), vget_high_u8(v));
        s = vpadd_u8(s, s);
        s = vpadd_u8(s, s);
        o[i] = vget_lane_u8(s, 0);
        o[i + 1] = vget_lane_u8(s, 1);
    }
#endif
    for (; i < n; i++) {
        unsigned v = 0;
        for (int k = 0; k < 8; k++) v = (v << 1) | (x[8 * i + k] < 0 ? 1u : 0u);
        o[i] = (uint8_t)v;
    }
}

// One FEC block: demapper, LDPC, BCH. The blocks of a frame do not depend on each other.
static void decodeBlock(void* ctx, int b, int t) {
    dvbt2_rx* rx = static_cast<dvbt2_rx*>(ctx);
    dvbt2_rx::Scratch& s = rx->scratch[t];
    const int kl = rx->dims.kLdpc, n = rx->dims.nLdpc, q = rx->code.q, cpb = rx->dims.cellsPerBlock;
    const LdpcCode& ldpc = ldpcFor(rx->fec);
    const uint32_t* cells = rx->in + (size_t)b * (size_t)cpb;
    uint8_t* cw = &rx->cw[(size_t)b * (size_t)(kl / 8)];
    int it = 0;
    bool packed = false;
    // less effort with frames waiting, and in a frame where several blocks were no better than noise
    const int hopeless = rx->hopeless.load(std::memory_order_relaxed);
    const int late = std::max(rx->waiting.load(std::memory_order_relaxed), hopeless < 2 ? 0 : hopeless < 6 ? 1 : 2);
    const int rounds = late == 0 ? 30 : late == 1 ? 15 : 6;
    if (rx->fast) {
        int16_t* soft = s.soft.data();
        int8_t *inf = s.inf.data(), *par = s.par.data();
        softBits(rx, cells, soft);
        int sum = 0;
        for (int i = 0; i < n; i++) sum += soft[i] < 0 ? -soft[i] : soft[i];
        const float mean = (float)sum / (float)n;
        if (mean >= 32.0f) {
            const int mul = (int)(16.0f * 32768.0f / mean + 0.5f);
            if (!rx->by_layers) {
                quant8(soft, inf, n, mul);
                for (int r = 0; r < q; r++) {
                    int8_t* p = par + r * LdpcCode::kQ8Row + 1;
                    for (int m = 0; m < 360; m++) p[m] = inf[kl + r + q * m];
                }
            } else {
                quant8(soft, inf, kl, mul);
                for (int r = 0; r < q; r++) quant8(soft + kl + 360 * r, par + r * LdpcCode::kQ8Row + 1, 360, mul);
            }
            int unsat = 0;
            packed = ldpc.decodeQ8(inf, par, rounds, &it, &unsat);
            // no time for more, or far from a codeword (noise alone leaves half of the checks wrong, a block that
            // the float decoder can still repair a few in a hundred): the BCH code finds it bad
            const bool noise = !packed && unsat > (n - kl) / 4;
            if (noise) rx->hopeless.fetch_add(1, std::memory_order_relaxed);
            if (noise || late) packed = true;
            if (packed) packSigns(inf, cw, kl / 8);
            else {
                // the float decoder, as after the library's 8-bit one
                const float g = rx->llr_scale / rx->in_n0;
                s.llr.resize((size_t)n);
                for (int i = 0; i < n; i++) s.llr[(size_t)i] = g * (float)soft[i];
                if (rx->by_layers)
                    for (int r = 0; r < q; r++) for (int m = 0; m < 360; m++) s.llr[(size_t)(kl + r + q * m)] = g * (float)soft[kl + 360 * r + m];
                ldpc.decodeFast(s.llr, 30, s.hard, &it);
            }
        }
    }
    if (!rx->fast || (!packed && s.hard.empty())) {
        // through the library from the cells on
        const std::vector<int>& map = bitInterleaverMap(rx->fec);
        s.cells.resize((size_t)cpb);
        s.llr.resize((size_t)n);
        s.llr_lab.resize((size_t)n);
        s.n0.assign((size_t)cpb, rx->in_n0);
        for (int i = 0; i < cpb; i++)
            s.cells[(size_t)i] = cf32((float)(int16_t)(cells[i] & 0xFFFFu) * (1.0f / DVBT2_RX_ONE), (float)(int16_t)(cells[i] >> 16) * (1.0f / DVBT2_RX_ONE));
        qamDemapBlock(rx->fec, s.cells.data(), s.n0.data(), cpb, s.llr_lab.data());
        for (int p = 0; p < n; p++) s.llr[(size_t)map[(size_t)p]] = s.llr_lab[(size_t)p];
        // the 8-bit layered decoder first, as on the Zynq; the float one when that does not converge
        bool ok = ldpc.decodeFast8(s.llr, rounds, s.hard, &it);
        if (!ok && !late) ldpc.decodeFast(s.llr, 30, s.hard, &it);
    }
    if (!packed) {
        for (int i = 0; i < kl / 8; i++) {
            unsigned v = 0;
            for (int k = 0; k < 8; k++) v = (v << 1) | s.hard[(size_t)(i * 8 + k)];
            cw[i] = (uint8_t)v;
        }
        s.hard.clear();
    }
    rx->it[(size_t)b] = it;
    rx->fixed[(size_t)b] = bchPacked(rx, cw);
}

extern "C" int dvbt2_rx_decode(dvbt2_rx_t* rx, const uint32_t* plp, float n0, uint8_t* ts, dvbt2_rx_stats_t* stats) {
    const int blocks = rx->frame.cfg.fec_blocks;
    dvbt2_rx_stats_t st;
    memset(&st, 0, sizeof st);
    st.blocks = blocks;
    if (rx->blocks_only) { // no cell buffers: this handle only takes dvbt2_rx_block
        st.bad_blocks = blocks;
        if (stats) *stats = st;
        return blocks;
    }
    rx->in = plp + 1;
    rx->in_n0 = n0 < 1e-4f ? 1e-4f : n0;
    rx->hopeless.store(0, std::memory_order_relaxed);
    if (rx->threads > 1 && blocks > 1) { if (!rx->helper.running()) { try { rx->helper.start(); } catch (...) {} } } // no thread to be had: go on with one
    else rx->helper.end();
    rx->helper.run(blocks, decodeBlock, rx);
    // headers and packets run on in order
    for (int b = 0; b < blocks; b++) {
        st.ldpc_iterations += rx->it[(size_t)b];
        dvbt2_rx_bbframe(rx, &rx->cw[(size_t)b * (size_t)(rx->dims.kLdpc / 8)], rx->fixed[(size_t)b], ts, st);
    }
    if (stats) *stats = st;
    return st.bad_blocks;
}

extern "C" int dvbt2_rx_frame(dvbt2_rx_t* rx, const dvbt2_cf* cells, float n0, uint8_t* ts, dvbt2_rx_stats_t* stats) {
    if (rx->blocks_only) return dvbt2_rx_decode(rx, nullptr, n0, ts, stats);
    std::vector<uint32_t> w;
    try {
        w.resize(DVBT2_K_TOTAL);
        rx->plp.resize((size_t)dvbt2_rx_plp_cells(rx));
    } catch (...) { // no memory: the frame counts as lost
        const int blocks = rx->frame.cfg.fec_blocks;
        if (stats) { memset(stats, 0, sizeof *stats); stats->blocks = blocks; stats->bad_blocks = blocks; }
        return blocks;
    }
    for (int l = 0, first = 0; l < rx->frame.symbols; l++) {
        const int n = dvbt2_symbol_size(&rx->frame, l);
        for (int i = 0; i < n; i++) w[(size_t)i] = dvbt2_rx_cell(cells[first + i]);
        dvbt2_rx_put(rx, l, first, n, nullptr, w.data(), rx->plp.data());
        first += n;
    }
    return dvbt2_rx_decode(rx, rx->plp.data(), n0, ts, stats);
}
