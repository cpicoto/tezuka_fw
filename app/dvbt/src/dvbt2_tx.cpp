// DVB-T2 transmit chain, see dvbt2_tx.h. The coding is the T2 library of app/zynqrx
// (dect2/t2fec.h); the framing is dvbt2_frame.h.
//
// Build: C++20, with app/zynqrx/src/t2fec.cpp, t2fec_tables.cpp and ldpc.cpp,
//        -I app/zynqrx/include -I app/zynqrx/src
#include "dvbt2_tx.h"

#include <algorithm>
#include <complex>
#include <cstring>
#include <new>
#include <vector>

#include "dect2/t2fec.h"
#include "dvbt2_fast.h"
#include "dvbt2_symword.h"

using namespace dect2;

static_assert(sizeof(cf32) == sizeof(dvbt2_cf), "cell layouts differ");

// ---------------------------------------------------------------------------
// The library's BCH and LDPC encoders work a bit at a time, and its mapper and
// interleavers move every cell of the frame five times through memory. The
// encoders of dvbt2_fast.h do the same work on packed bits; dvbt2_tx_open
// checks them against the library on random data and falls back to the library
// if they ever disagree. dvbt2_tx_frame_words() also leaves out the moves: the
// place of every PLP cell among the words of the frame is worked out once, with
// the functions of dvbt2_tx_frame(), and from then on a cell goes from its
// label to that place. All other words of a frame stay as they are, but for
// the few of L1 that change with the frame index.
// ---------------------------------------------------------------------------
using t2fast::CodeBytes;

struct dvbt2_tx {
    struct Scratch {
        CodeBytes::Work enc;
        std::vector<uint8_t> cw;       // the information bits of the LDPC codeword, packed
        std::vector<uint8_t> bits;     // the codeword, one byte per bit
        std::vector<uint16_t> labels;
        std::vector<cf32> block;
    };
    Scratch scratch[2];                // the caller's thread, the helper
    t2fast::Helper helper;
    CodeBytes code;
    bool fast = false;                 // `code` agrees with the library
    // ---- dvbt2_tx_frame_words ----
    t2fast::ColumnMap columns;
    bool by_layers = false;             // QPSK: the parity bits go out in the order of the layers (1/3, 2/5)
    t2fast::Places places;             // PLP cell -> 1 + its word in the frame
    std::vector<uint32_t> point;       // the word of each constellation point
    // with time interleaving (places.wide), see symbolWords():
    std::vector<uint8_t> labels;       // of the PLP cells of the frame, in the order of the FEC blocks
    std::vector<uint16_t> cell_to;     // the cells in the order of the frame: the word in the symbol record,
    std::vector<int32_t> cell_from;    // and the label
    std::vector<int> sym_first;        // the first of them in each symbol
    std::vector<uint16_t> in_order;    // 0, 1, 2, ...
    uint8_t same_label[256];           // 0, 1, 2, ...
    std::vector<uint32_t> l1_at;       // words that depend on the frame index, and for each index their values
    std::vector<std::vector<uint32_t>> l1_words;
    uint32_t* words = nullptr;         // the frame being built
    std::vector<uint8_t> bytes;
    dvbt2_frame_t frame;
    PlpFec fec;
    FecDims dims;
    int dfl = 0;          // data field bits of a BB frame (Kbch - 80, no padding)
    int frame_idx = 0;
    int pkt_pos = 0;      // byte position in the current 188-byte packet at the next input byte
    uint8_t crc = 0;      // CRC-8 of the packet in progress (sent in place of the next sync byte)
    uint8_t crc_tab[256];
    std::vector<cf32> plp, plp_il;
    std::vector<dvbt2_cf> mapped;
};

static int frame_cfg_ok(const dvbt2_cfg_t* cfg, dvbt2_frame_t* f) { return dvbt2_frame_init(f, cfg); }

extern "C" int dvbt2_tx_max_fec_blocks(const dvbt2_cfg_t* cfg) {
    dvbt2_frame_t* f = new (std::nothrow) dvbt2_frame_t;
    if (!f) return 0;
    dvbt2_cfg_t c = *cfg;
    c.fec_blocks = 1;
    int n = 0;
    if (frame_cfg_ok(&c, f) == 0) n = (f->plp_cells + f->dummy_cells) / f->cells_per_block;
    delete f;
    return n > 1023 ? 1023 : n;
}

// BCH and LDPC of BB frame `b` (tx->bytes): s.cw and s.enc.par
static void codeBlock(const dvbt2_tx* tx, int b, dvbt2_tx::Scratch& s) {
    const size_t msg = (size_t)(tx->dims.kBch / 8);
    s.cw.resize(msg + 21);
    memcpy(s.cw.data(), &tx->bytes[(size_t)b * msg], msg);
    tx->code.bch(s.cw.data(), &s.cw[msg]);
    tx->code.ldpc(s.cw.data(), s.enc);
}

// That codeword with one byte per bit, in its own order
static void codeBits(const dvbt2_tx* tx, const dvbt2_tx::Scratch& s, uint8_t* v) {
    const int kl = tx->dims.kLdpc, q = tx->code.q;
    for (int i = 0; i < kl / 8; i++) memcpy(v + i * 8, &tx->code.spreadM[s.cw[(size_t)i]], 8);
    for (int r = 0; r < q; r++) {
        const t2fast::W360& row = s.enc.par[(size_t)r];
        uint8_t* p = v + kl + r;
        for (int t = 0; t < 360; t++) p[q * t] = (uint8_t)((row.w[t >> 5] >> (t & 31)) & 1);
    }
}

extern "C" dvbt2_tx_t* dvbt2_tx_open(const dvbt2_cfg_t* cfg, int* err) {
    dvbt2_tx* tx = new (std::nothrow) dvbt2_tx;
    if (!tx) { if (err) *err = -4; return nullptr; }
    int rc = dvbt2_frame_init(&tx->frame, cfg);
    tx->fec.shortFrame = true;
    tx->fec.rate = cfg->plp_cod;
    tx->fec.mod = cfg->plp_mod;
    tx->fec.rotation = cfg->plp_rotation != 0;
    tx->dims = fecDims(tx->fec);
    if (rc == 0 && (!tx->dims.ok || tx->dims.cellsPerBlock != tx->frame.cells_per_block)) rc = -1;
    // the time interleaver splits the frame's FEC blocks over ti_blocks interleaver blocks
    if (rc == 0 && (cfg->ti_blocks > cfg->fec_blocks || cfg->hem)) rc = -1; // high efficiency mode is not built
    if (rc) { if (err) *err = rc; delete tx; return nullptr; }
    tx->dfl = tx->dims.kBch - 80;
    // CRC-8 of the baseband framing, x^8 + x^7 + x^6 + x^4 + x^2 + 1, a byte at a time
    for (int v = 0; v < 256; v++) {
        unsigned c = (unsigned)v;
        for (int k = 0; k < 8; k++) c = (c & 0x80) ? ((c << 1) ^ 0xD5) : (c << 1);
        tx->crc_tab[v] = (uint8_t)c;
    }
    // the fast encoders, checked against the library on three random blocks
    {
        const int kbch = tx->dims.kBch, kl = tx->dims.kLdpc, n = tx->dims.nLdpc;
        const BchCode& bch = bchFor(tx->fec);
        const LdpcCode& ldpc = ldpcFor(tx->fec);
        tx->code.init(tx->frame, ldpc, kbch);
        tx->bytes.resize((size_t)kbch / 8);
        bool same = ldpc.q() * 360 == n - kl && ldpc.groups() * 360 == kl && kbch % 8 == 0 && kl == kbch + 168;
        uint32_t lfsr = 0x1234567u;
        std::vector<uint8_t> a, b;
        for (int trial = 0; trial < 3 && same; trial++) {
            a.assign((size_t)n, 0);
            for (int i = 0; i < kbch / 8; i++) {
                lfsr = lfsr * 1664525u + 1013904223u;
                uint8_t byte = trial == 2 ? 0xFF : (uint8_t)(lfsr >> 24);
                tx->bytes[(size_t)i] = byte;
            }
            codeBlock(tx, 0, tx->scratch[0]);
            codeBits(tx, tx->scratch[0], a.data());
            b.assign(a.begin(), a.begin() + kbch);
            bch.encode(b, kbch);
            b.resize((size_t)n);
            ldpc.encode(b);
            same = a == b;
        }
        tx->fast = same;
    }
    for (auto& sc : tx->scratch) {
        sc.bits.resize((size_t)tx->dims.nLdpc);
        sc.labels.resize((size_t)tx->dims.cellsPerBlock);
    }
    tx->bytes.resize((size_t)cfg->fec_blocks * (size_t)(tx->dims.kBch / 8));
    tx->plp.resize((size_t)tx->frame.plp_cells);
    tx->mapped.resize((size_t)tx->frame.frame_cells);
    if (err) *err = 0;
    return tx;
}

extern "C" void dvbt2_tx_close(dvbt2_tx_t* tx) { delete tx; }
extern "C" int dvbt2_tx_fast(const dvbt2_tx_t* tx) { return tx->fast ? 1 : 0; }
extern "C" void dvbt2_tx_set_fast(dvbt2_tx_t* tx, int on) { if (!on) tx->fast = false; }
extern "C" void dvbt2_tx_set_threads(dvbt2_tx_t* tx, int threads) {
    if (threads < 2) { tx->helper.end(); return; }
    try { tx->helper.start(); } catch (...) {}   // no thread to be had: go on with one
}
extern "C" void dvbt2_tx_parallel(dvbt2_tx_t* tx, int n, dvbt2_tx_item_fn fn, void* ctx) { tx->helper.run(n, fn, ctx); }
extern "C" int dvbt2_tx_frame_bytes(const dvbt2_tx_t* tx) { return tx->frame.cfg.fec_blocks * tx->dfl / 8; }
extern "C" const dvbt2_frame_t* dvbt2_tx_layout(const dvbt2_tx_t* tx) { return &tx->frame; }

// One FEC block from its BB frame (tx->bytes, scrambled): BCH, LDPC, bit interleaver, mapper. The blocks of a
// frame do not depend on each other.
static void encodeBlock(void* ctx, int b, int t) {
    dvbt2_tx* tx = static_cast<dvbt2_tx*>(ctx);
    dvbt2_tx::Scratch& s = tx->scratch[t];
    const int kbch = tx->dims.kBch, n = tx->dims.nLdpc, cpb = tx->dims.cellsPerBlock, bpc = tx->dims.bitsPerCell;
    const std::vector<int>& map = bitInterleaverMap(tx->fec);
    std::vector<uint8_t>& v = s.bits;
    if (tx->fast) {
        codeBlock(tx, b, s);
        v.resize((size_t)n);
        codeBits(tx, s, v.data());
    } else {
        const uint8_t* by = &tx->bytes[(size_t)b * (size_t)(kbch / 8)];
        v.resize((size_t)kbch);
        for (int i = 0; i < kbch; i++) v[(size_t)i] = (uint8_t)((by[i >> 3] >> (7 - (i & 7))) & 1);
        bchFor(tx->fec).encode(v, kbch);
        v.resize((size_t)n);
        ldpcFor(tx->fec).encode(v);
    }
    for (int c = 0; c < cpb; c++) {
        unsigned l = 0;
        for (int p = 0; p < bpc; p++) l = (l << 1) | v[(size_t)map[(size_t)(c * bpc + p)]];
        s.labels[(size_t)c] = (uint16_t)l;
    }
    qamMapBlock(tx->fec, s.labels, s.block);
    std::copy(s.block.begin(), s.block.end(), tx->plp.begin() + (size_t)b * (size_t)cpb);
}

// The BB frames of the next T2 frame, scrambled, into tx->bytes: in order, the packet CRCs run on from block to block
static void bbFrames(dvbt2_tx* tx, const uint8_t* ts) {
    const int kbch = tx->dims.kBch;
    const int blocks = tx->frame.cfg.fec_blocks, dfl_bytes = tx->dfl / 8;
    const uint8_t* pb = tx->code.prbs.data();
    for (int b = 0; b < blocks; b++) {
        // BBHEADER, normal mode: TS, single stream, CCM, no ISSY, no null-packet deletion
        BbHeader h;
        uint8_t hdr[80];
        h.dfl = tx->dfl;
        h.syncd = tx->pkt_pos ? (188 - tx->pkt_pos) * 8 : 0; // bits to the first packet start
        buildBbHeader(h, hdr);
        uint8_t* by = &tx->bytes[(size_t)b * (size_t)(kbch / 8)];
        for (int i = 0; i < 10; i++) {
            unsigned x = 0;
            for (int k = 0; k < 8; k++) x = (x << 1) | hdr[i * 8 + k];
            by[i] = (uint8_t)x;
        }
        // data field: the TS bytes, each sync byte replaced by the CRC-8 of the packet before it
        for (int i = 0; i < dfl_bytes;) {
            if (tx->pkt_pos == 0) {
                by[10 + i++] = tx->crc;
                ts++;
                tx->crc = 0;
                tx->pkt_pos = 1;
                continue;
            }
            const int take = std::min(188 - tx->pkt_pos, dfl_bytes - i);
            uint8_t crc = tx->crc;
            for (int k = 0; k < take; k++) crc = tx->crc_tab[crc ^ ts[k]];
            memcpy(by + 10 + i, ts, (size_t)take);
            tx->crc = crc;
            ts += take;
            i += take;
            tx->pkt_pos += take;
            if (tx->pkt_pos == 188) tx->pkt_pos = 0;
        }
        for (int i = 0; i < kbch / 8; i++) by[i] ^= pb[i];
    }
}

extern "C" void dvbt2_tx_frame(dvbt2_tx_t* tx, const uint8_t* ts, dvbt2_cf* cells) {
    const int blocks = tx->frame.cfg.fec_blocks;
    bbFrames(tx, ts);
    tx->helper.run(blocks, encodeBlock, tx);
    cellInterleave(tx->fec, blocks, tx->frame.cfg.ti_blocks, tx->plp, tx->plp_il);
    dvbt2_frame_map(&tx->frame, tx->frame_idx, reinterpret_cast<const dvbt2_cf*>(tx->plp_il.data()), tx->mapped.data());
    dvbt2_freq_interleave(&tx->frame, tx->mapped.data(), cells);
    tx->frame_idx = (tx->frame_idx + 1) % tx->frame.cfg.num_t2_frames;
}

// ---------------------------------------------------------------------------
// Straight to the words of the frame
// ---------------------------------------------------------------------------

// The symbol records of one frame from its PLP cells in the order of the FEC blocks, as dvbt2_tx_frame() and
// dvbt2_symbol_carriers() make them. `put` gets each symbol's carriers.
template <class Put>
static void layFrame(dvbt2_tx* tx, int frame_idx, Put put) {
    std::vector<dvbt2_cf> cells(tx->mapped.size());
    dvbt2_cf car[DVBT2_K_TOTAL];
    cellInterleave(tx->fec, tx->frame.cfg.fec_blocks, tx->frame.cfg.ti_blocks, tx->plp, tx->plp_il);
    dvbt2_frame_map(&tx->frame, frame_idx, reinterpret_cast<const dvbt2_cf*>(tx->plp_il.data()), tx->mapped.data());
    dvbt2_freq_interleave(&tx->frame, tx->mapped.data(), cells.data());
    size_t at = 0;
    for (int l = 0; l < tx->frame.symbols; l++) {
        at += (size_t)dvbt2_symbol_carriers(&tx->frame, l, &cells[at], car);
        put(l, car);
    }
}

extern "C" int dvbt2_tx_words_open(dvbt2_tx_t* tx, uint32_t* words) {
    const int frames = tx->frame.cfg.num_t2_frames, cpb = tx->dims.cellsPerBlock;
    const size_t plp = (size_t)tx->frame.plp_cells, total = (size_t)tx->frame.symbols * DVBT2_SYMWORD_SYM_WORDS;
    tx->point.clear();
    if (!tx->fast || tx->fec.rotation || frames > 8 || plp > 8000000) return 0;
    if (tx->fec.mod != 0) {
        tx->columns.init(tx->fec, tx->dims);
        if (!tx->columns.ok) return 0;
    } else {
        const std::vector<int>& map = bitInterleaverMap(tx->fec);
        // 1/3 and 2/5 send the parity in the order of the layers, the other rates as it is
        const int kl = tx->dims.kLdpc, q = tx->dims.q;
        tx->by_layers = tx->fec.rate > 5;
        for (int i = 0; i < (int)map.size(); i++)
            if (map[(size_t)i] != (tx->by_layers && i >= kl ? kl + q * ((i - kl) % 360) + (i - kl) / 360 : i)) return 0;
    }
    // where the PLP cells go: each carries its own number, from 16 up, which no other cell of a frame comes near
    std::vector<int32_t> place(plp, -1);
    size_t found = 0;
    for (size_t i = 0; i < plp; i++) tx->plp[i] = cf32((float)(i + 16), (float)(i + 16));
    layFrame(tx, 0, [&](int l, const dvbt2_cf* car) {
        for (int k = 0; k < DVBT2_K_TOTAL; k++) {
            if (car[k].re < 16.0f) continue;
            const size_t i = (size_t)(car[k].re - 16.0f);
            if (i >= plp || place[i] >= 0) continue;
            place[i] = l * DVBT2_SYMWORD_SYM_WORDS + 1 + k;
            found++;
        }
    });
    if (found != plp) return 0;
    std::vector<int> first;
    for (size_t i = 0; i <= plp; i += (size_t)cpb) first.push_back((int)i);
    if (first.back() != (int)plp) return 0;
    // everything else, for each frame index
    int clipped = 0;
    std::fill(tx->plp.begin(), tx->plp.end(), cf32(0.f, 0.f));
    std::vector<std::vector<uint32_t>> rest((size_t)frames);
    for (int n = 0; n < frames; n++) {
        std::vector<uint32_t>& w = rest[(size_t)n];
        w.resize(total);
        layFrame(tx, n, [&](int l, const dvbt2_cf* car) { clipped += dvbt2_symword_pack_symbol(l, car, &w[(size_t)l * DVBT2_SYMWORD_SYM_WORDS]); });
    }
    tx->l1_at.clear();
    for (size_t i = 0; i < total; i++)
        for (int n = 1; n < frames; n++) if (rest[(size_t)n][i] != rest[0][i]) { tx->l1_at.push_back((uint32_t)i); break; }
    tx->l1_words.assign((size_t)frames, {});
    for (int n = 0; n < frames; n++) for (uint32_t i : tx->l1_at) tx->l1_words[(size_t)n].push_back(rest[(size_t)n][i]);
    memcpy(words, rest[0].data(), total * sizeof words[0]);
    std::vector<uint32_t> point((size_t)1 << tx->dims.bitsPerCell);
    for (size_t v = 0; v < point.size(); v++) {
        const cf32 p = qamPoint(tx->fec.mod, false, (unsigned)v);
        const dvbt2_cf c = {p.real(), p.imag()};
        point[v] = dvbt2_symword_cell(c, &clipped);
    }
    if (clipped) return 0;
    tx->places.init(place, first);
    if (tx->places.wide) {
        std::vector<int32_t> from(total, -1);
        for (size_t i = 0; i < plp; i++) from[(size_t)place[i]] = (int32_t)i;
        tx->cell_to.clear();
        tx->cell_from.clear();
        tx->sym_first.assign(1, 0);
        for (size_t i = 0; i < total; i++) {
            if (from[i] >= 0) { tx->cell_to.push_back((uint16_t)(i % DVBT2_SYMWORD_SYM_WORDS)); tx->cell_from.push_back(from[i]); }
            if ((i + 1) % DVBT2_SYMWORD_SYM_WORDS == 0) tx->sym_first.push_back((int)tx->cell_to.size());
        }
        tx->labels.assign(plp, 0);
        tx->in_order.resize((size_t)cpb);
        for (int c = 0; c < cpb; c++) tx->in_order[(size_t)c] = (uint16_t)c;
        for (int v = 0; v < 256; v++) tx->same_label[(size_t)v] = (uint8_t)v;
    }
    tx->point = point;
    return 1;
}

// n labels (one bit from each of the B runs, the first on top), to the places of every `step`th cell. W is the
// word of a cell, or its label where point[] is 0, 1, 2, ...
template <int B, class At, class W>
static void putLabels(const uint8_t* const* run, int n, const W* point, const At* at, int step, W* words) {
    uint8_t label[256];
    for (int o = 0; o < n; o += 256) {
        const int m = std::min(256, n - o);
        for (int j = 0; j < m; j++) {
            unsigned l = 0;
            for (int p = 0; p < B; p++) l = (l << 1) | run[p][o + j];
            label[j] = (uint8_t)l;
        }
        for (int j = 0; j < m; j++) words[at[(o + j) * step]] = point[label[j]];
    }
}

template <class At, class W>
static void putBlock(const dvbt2_tx* tx, dvbt2_tx::Scratch& s, const W* point, const At* at, W* words) {
    const int kl = tx->dims.kLdpc, q = tx->code.q;
    uint8_t* v = s.bits.data();
    if (tx->fec.mod == 0) {
        // two bits a cell, in the order of the codeword
        for (int i = 0; i < kl / 8; i++, at += 4) {
            const unsigned b = s.cw[(size_t)i];
            words[at[0]] = point[b >> 6];
            words[at[1]] = point[(b >> 4) & 3];
            words[at[2]] = point[(b >> 2) & 3];
            words[at[3]] = point[b & 3];
        }
        if (tx->by_layers)
            for (int r = 0; r < q; r++) {
                uint8_t row[48];
                memcpy(row, s.enc.par[(size_t)r].w, 48);
                for (int i = 0; i < 45; i++) memcpy(v + kl + 360 * r + 8 * i, &tx->code.spreadL[row[i]], 8);
            }
        else codeBits(tx, s, v);
        for (int i = 0, n = 180 * q; i < n; i++) words[at[i]] = point[v[kl + 2 * i] << 1 | v[kl + 2 * i + 1]];
        return;
    }
    // the codeword in the order of the layers, one byte per bit
    for (int i = 0; i < kl / 8; i++) memcpy(v + i * 8, &tx->code.spreadM[s.cw[(size_t)i]], 8);
    for (int r = 0; r < q; r++) {
        uint8_t row[48];
        memcpy(row, s.enc.par[(size_t)r].w, 48);
        for (int i = 0; i < 45; i++) memcpy(v + kl + 360 * r + 8 * i, &tx->code.spreadL[row[i]], 8);
    }
    const t2fast::ColumnMap& cm = tx->columns;
    for (size_t i = 0; i + 1 < cm.cuts.size(); i++) {
        const int j = cm.cuts[i], n = cm.cuts[i + 1] - j;
        for (int c = 0; c < cm.cells && n > 0; c++) {
            const uint8_t* run[8];
            for (int p = 0; p < cm.bits; p++) run[p] = v + cm.at(c * cm.bits + p, j);
            const At* a = at + j * cm.cells + c;
            if (cm.bits == 4) putLabels<4>(run, n, point, a, cm.cells, words);
            else if (cm.bits == 6) putLabels<6>(run, n, point, a, cm.cells, words);
            else putLabels<8>(run, n, point, a, cm.cells, words);
        }
    }
}

static void blockWords(void* ctx, int b, int t) {
    dvbt2_tx* tx = static_cast<dvbt2_tx*>(ctx);
    dvbt2_tx::Scratch& s = tx->scratch[t];
    const size_t at = (size_t)b * (size_t)tx->dims.cellsPerBlock;
    codeBlock(tx, b, s);
    if (tx->places.wide) putBlock(tx, s, (const uint8_t*)tx->same_label, tx->in_order.data(), &tx->labels[at]);
    else putBlock(tx, s, tx->point.data(), &tx->places.near_[at], tx->words + tx->places.low[(size_t)b]);
}

// With time interleaving the cells of a FEC block lie all over the frame, and nearly every one of them misses the
// cache when it is written there: 6 MHz 64-QAM took longer than the frame lasts. So the blocks leave their labels,
// which are small enough for the cache, and the words are then written in their order, a symbol at a time.
static void symbolWords(void* ctx, int l, int) {
    dvbt2_tx* tx = static_cast<dvbt2_tx*>(ctx);
    const uint32_t* point = tx->point.data();
    const uint8_t* label = tx->labels.data();
    uint32_t* w = tx->words + (size_t)l * DVBT2_SYMWORD_SYM_WORDS;
    const uint16_t* to = tx->cell_to.data();
    const int32_t* from = tx->cell_from.data();
    int i = tx->sym_first[(size_t)l];
    const int e = tx->sym_first[(size_t)l + 1];
    // the Cortex-A9 fetches nothing ahead by itself
    for (; i + 40 < e; i += 8) {
        __builtin_prefetch(&from[i + 64]);
        __builtin_prefetch(&to[i + 64]);
        __builtin_prefetch(&w[to[i + 32]], 1);
        for (int k = 0; k < 8; k++) __builtin_prefetch(&label[from[i + 32 + k]]);
        for (int k = 0; k < 8; k++) w[to[i + k]] = point[label[from[i + k]]];
    }
    for (; i < e; i++) w[to[i]] = point[label[from[i]]];
}

extern "C" void dvbt2_tx_frame_words(dvbt2_tx_t* tx, const uint8_t* ts, uint32_t* words) {
    const std::vector<uint32_t>& l1 = tx->l1_words[(size_t)tx->frame_idx];
    bbFrames(tx, ts);
    tx->words = words;
    tx->helper.run(tx->frame.cfg.fec_blocks, blockWords, tx);
    if (tx->places.wide) tx->helper.run(tx->frame.symbols, symbolWords, tx);
    for (size_t i = 0; i < l1.size(); i++) words[tx->l1_at[i]] = l1[i];
    tx->frame_idx = (tx->frame_idx + 1) % tx->frame.cfg.num_t2_frames;
}
