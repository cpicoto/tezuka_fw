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
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include "dect2/t2fec.h"

using namespace dect2;

static_assert(sizeof(cf32) == sizeof(dvbt2_cf), "cell layouts differ");

namespace {

const float kKnown = 30.0f; // LLR of a bit known to be 0 (shortening)
const float kClamp = 20.0f;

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

extern "C" int dvbt2_rx_l1(const dvbt2_cf* p2, float n0, dvbt2_cfg_t* cfg, dvbt2_l1_info_t* info) {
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
    k.pre->decodeFast(llr, 50, hard, &info->pre_iterations);
    std::vector<uint8_t> cw(hard.begin(), hard.begin() + 3240);
    info->pre_bch = k.bch->decode(cw);
    if (!crc32Ok(cw, 168)) return 1;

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

    // what this back end handles: 2K SISO T2-Base, one RF, L1-post of one PLP with the 16k rate 1/2 code
    int eta = cfg->l1_mod == 0 ? 1 : 2 * cfg->l1_mod;
    bool known = type == 0 && bwt == 0 && info->s1 == 0 && (info->s2 >> 1) == 0 && rep == 0 && cfg->gi <= 3 && papr == 0 &&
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
    k.post->decodeFast(llr, 50, hard, &info->post_iterations);
    cw.assign(hard.begin(), hard.begin() + 7200);
    info->post_bch = k.bch->decode(cw);
    if (cfg->l1_scrambled) {
        int sr = 0x4A80;
        for (int i = 0; i < 350; i++) cw[(size_t)i] ^= (uint8_t)dvbt2_prbs15(&sr);
    }
    if (!crc32Ok(cw, DVBT2_L1POST_INFO)) return 2;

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
    if (info->num_plp != 1 || numAux != 0 || plpType != 1 || payload != 3 || info->plp_fec_type != 0 || cfg->plp_cod > 5 ||
        cfg->plp_mod > 3 || frameInterval != 1 || tiType != 0 || plpStart != 0 || cfg->hem || cfg->fec_blocks < 1)
        return 3;
    return 0;
}

struct dvbt2_rx {
    dvbt2_frame_t frame;
    PlpFec fec;
    FecDims dims;
    int dfl = 0;
    int pkt_pos = -1;     // byte position in the current packet, -1 = not known yet
    bool have_crc = false; // a whole packet went through the CRC
    uint8_t crc = 0;
    uint8_t crc_tab[256];
    std::vector<dvbt2_cf> de;
    std::vector<cf32> plp, plp_de;
    std::vector<float> n0;
    int threads = 1;
    struct Scratch { std::vector<float> llr_lab, llr; std::vector<uint8_t> hard; };
    std::vector<Scratch> scratch;       // one per thread
    std::vector<uint8_t> cw;            // blocks x kLdpc bits after LDPC and BCH
    std::vector<int> it, fixed;         // per block: LDPC iterations, BCH result
    bool blocks_only = false;           // opened with dvbt2_rx_open_blocks: no cell buffers
};

static void dvbt2_rx_scratch(dvbt2_rx* rx) {
    rx->scratch.resize((size_t)rx->threads);
    for (auto& s : rx->scratch) {
        s.llr_lab.resize((size_t)rx->dims.nLdpc);
        s.llr.resize((size_t)rx->dims.nLdpc);
    }
}

extern "C" void dvbt2_rx_set_threads(dvbt2_rx_t* rx, int threads) {
    rx->threads = threads < 1 ? 1 : threads > 8 ? 8 : threads;
    if (!rx->blocks_only) dvbt2_rx_scratch(rx);
}

static dvbt2_rx* dvbt2_rx_new(const dvbt2_cfg_t* cfg, int* err, bool blocks_only) {
    dvbt2_rx* rx = new (std::nothrow) dvbt2_rx;
    if (!rx) { if (err) *err = -4; return nullptr; }
    int rc = dvbt2_frame_init(&rx->frame, cfg);
    rx->fec.shortFrame = true;
    rx->fec.rate = cfg->plp_cod;
    rx->fec.mod = cfg->plp_mod;
    rx->fec.rotation = cfg->plp_rotation != 0;
    rx->dims = fecDims(rx->fec);
    if (rc == 0 && (!rx->dims.ok || cfg->hem || cfg->ti_blocks > cfg->fec_blocks)) rc = -1;
    if (rc) { if (err) *err = rc; delete rx; return nullptr; }
    rx->dfl = rx->dims.kBch - 80;
    for (int v = 0; v < 256; v++) {
        unsigned c = (unsigned)v;
        for (int k = 0; k < 8; k++) c = (c & 0x80) ? ((c << 1) ^ 0xD5) : (c << 1);
        rx->crc_tab[v] = (uint8_t)c;
    }
    rx->blocks_only = blocks_only;
    if (err) *err = 0;
    if (blocks_only) return rx; // what follows is for the cells of whole frames
    rx->de.resize((size_t)rx->frame.frame_cells);
    rx->plp.resize((size_t)rx->frame.plp_cells);
    rx->plp_de.resize((size_t)rx->frame.plp_cells);
    rx->n0.resize((size_t)rx->dims.cellsPerBlock);
    dvbt2_rx_scratch(rx);
    rx->cw.resize((size_t)cfg->fec_blocks * (size_t)rx->dims.kLdpc);
    rx->it.resize((size_t)cfg->fec_blocks);
    rx->fixed.resize((size_t)cfg->fec_blocks);
    return rx;
}

extern "C" dvbt2_rx_t* dvbt2_rx_open(const dvbt2_cfg_t* cfg, int* err) { return dvbt2_rx_new(cfg, err, false); }
extern "C" dvbt2_rx_t* dvbt2_rx_open_blocks(const dvbt2_cfg_t* cfg, int* err) { return dvbt2_rx_new(cfg, err, true); }

extern "C" void dvbt2_rx_close(dvbt2_rx_t* rx) { delete rx; }
extern "C" int dvbt2_rx_frame_bytes(const dvbt2_rx_t* rx) { return rx->frame.cfg.fec_blocks * rx->dfl / 8; }
extern "C" const dvbt2_frame_t* dvbt2_rx_layout(const dvbt2_rx_t* rx) { return &rx->frame; }

extern "C" int dvbt2_rx_block_bits(const dvbt2_rx_t* rx) { return rx->dims.kLdpc; }
extern "C" int dvbt2_rx_block_bytes(const dvbt2_rx_t* rx) { return rx->dfl / 8; }

// The end of the chain for one FEC block, after LDPC and BCH: BB de-scrambler, BBHEADER, the
// data field back to transport stream bytes (CRC-8 checked, sync bytes restored). `cw` holds
// the kBch bits of the BB frame, one per byte, and is de-scrambled in place; `fixed` is what
// BchCode::decode returned. Writes dfl / 8 bytes to *ts and moves it on; adds to `st`.
// dvbt2_rx_frame and dvbt2_rx_block both end here.
static void dvbt2_rx_bbframe(dvbt2_rx* rx, uint8_t* cw, int fixed, uint8_t*& ts, dvbt2_rx_stats_t& st) {
    const int kbch = rx->dims.kBch, dfl_bytes = rx->dfl / 8;
    const uint8_t* prbs = bbRandomiser();
    if (fixed > 0) st.bch_corrected += fixed;
    bool good = fixed >= 0;
    if (!good) st.bad_blocks++;
    for (int i = 0; i < kbch; i++) cw[(size_t)i] ^= prbs[i];
    BbHeader h;
    bool hdr = parseBbHeader(cw, h) && !h.hem && h.dfl == rx->dfl && h.syncd % 8 == 0 && h.syncd < 1504;
    if (good && !hdr) st.bad_headers++;
    // SYNCD is the distance to the first packet start; between headers the position just runs on
    if (good && hdr) {
        int want = h.syncd ? 188 - h.syncd / 8 : 0;
        if (want != rx->pkt_pos) { rx->pkt_pos = want; rx->have_crc = false; rx->crc = 0; }
    }
    const uint8_t* bits = cw + 80;
    for (int i = 0; i < dfl_bytes; i++) {
        unsigned byte = 0;
        for (int k = 0; k < 8; k++) byte = (byte << 1) | bits[i * 8 + k];
        if (rx->pkt_pos == 0) {
            // the sync byte position carries the CRC-8 of the packet before
            if (rx->have_crc) {
                st.packets++;
                if (byte != rx->crc) st.crc_errors++;
            }
            byte = 0x47;
            rx->crc = 0;
            rx->have_crc = true;
        } else if (rx->pkt_pos > 0) {
            rx->crc = rx->crc_tab[rx->crc ^ byte];
        }
        if (rx->pkt_pos >= 0 && ++rx->pkt_pos == 188) rx->pkt_pos = 0;
        *ts++ = (uint8_t)byte;
    }
}

extern "C" int dvbt2_rx_block(dvbt2_rx_t* rx, const uint32_t* words, uint8_t* ts, dvbt2_rx_stats_t* stats) {
    const int nbch = rx->dims.kLdpc;
    dvbt2_rx_stats_t st;
    memset(&st, 0, sizeof st);
    st.blocks = 1;
    // bytes in the order of the bits, first bit in bit 7 of a byte, first byte in bits 7:0 of a word
    std::vector<uint8_t> cw((size_t)nbch);
    for (int i = 0; i < nbch; i++) cw[(size_t)i] = (uint8_t)((words[i / 32] >> (8 * ((i / 8) % 4) + 7 - (i % 8))) & 1u);
    int fixed = bchFor(rx->fec).decode(cw);
    dvbt2_rx_bbframe(rx, cw.data(), fixed, ts, st);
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

extern "C" int dvbt2_rx_frame(dvbt2_rx_t* rx, const dvbt2_cf* cells, float n0, uint8_t* ts, dvbt2_rx_stats_t* stats) {
    const int nbch = rx->dims.kLdpc, n = rx->dims.nLdpc, cpb = rx->dims.cellsPerBlock;
    const int blocks = rx->frame.cfg.fec_blocks;
    const BchCode& bch = bchFor(rx->fec);
    const LdpcCode& ldpc = ldpcFor(rx->fec);
    const std::vector<int>& map = bitInterleaverMap(rx->fec);
    dvbt2_rx_stats_t st;
    memset(&st, 0, sizeof st);
    st.blocks = blocks;
    if (rx->blocks_only) { // no cell buffers: this handle only takes dvbt2_rx_block
        st.bad_blocks = blocks;
        if (stats) *stats = st;
        return blocks;
    }
    if (n0 < 1e-4f) n0 = 1e-4f;
    std::fill(rx->n0.begin(), rx->n0.end(), n0);

    dvbt2_freq_deinterleave(&rx->frame, cells, rx->de.data());
    dvbt2_frame_demap(&rx->frame, rx->de.data(), reinterpret_cast<dvbt2_cf*>(rx->plp.data()));
    cellDeinterleave(rx->fec, blocks, rx->frame.cfg.ti_blocks, rx->plp.data(), rx->plp_de.data());
    // the FEC blocks of a frame do not depend on each other: demapper, LDPC and BCH per block,
    // shared out over the threads; what follows (headers, packets) runs on in order
    std::atomic<int> next(0);
    auto work = [&](int t) {
        dvbt2_rx::Scratch& s = rx->scratch[(size_t)t];
        std::vector<uint8_t> cw((size_t)nbch);
        for (;;) {
            int b = next.fetch_add(1);
            if (b >= blocks) break;
            qamDemapBlock(rx->fec, &rx->plp_de[(size_t)b * (size_t)cpb], rx->n0.data(), cpb, s.llr_lab.data());
            for (int p = 0; p < n; p++) s.llr[(size_t)map[(size_t)p]] = s.llr_lab[(size_t)p];
            int it = 0;
            // the 8-bit layered decoder first, as on the Zynq; the float one when that does not converge
            bool ok = ldpc.decodeFast8(s.llr, 30, s.hard, &it);
            if (!ok) ok = ldpc.decodeFast(s.llr, 30, s.hard, &it);
            rx->it[(size_t)b] = it;
            cw.assign(s.hard.begin(), s.hard.begin() + nbch);
            rx->fixed[(size_t)b] = bch.decode(cw);
            memcpy(&rx->cw[(size_t)b * (size_t)nbch], cw.data(), (size_t)nbch);
        }
    };
    {
        std::vector<std::thread> pool;
        int nt = rx->threads < blocks ? rx->threads : blocks;
        for (int t = 1; t < nt; t++) pool.emplace_back(work, t);
        work(0);
        for (auto& th : pool) th.join();
    }
    for (int b = 0; b < blocks; b++) {
        st.ldpc_iterations += rx->it[(size_t)b];
        dvbt2_rx_bbframe(rx, &rx->cw[(size_t)b * (size_t)nbch], rx->fixed[(size_t)b], ts, st);
    }
    if (stats) *stats = st;
    return st.bad_blocks;
}
