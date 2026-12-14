// DVB-T2 transmit chain, see dvbt2_tx.h. The coding is the T2 library of app/zynqrx
// (dect2/t2fec.h); the framing is dvbt2_frame.h.
//
// Build: C++20, with app/zynqrx/src/t2fec.cpp, t2fec_tables.cpp and ldpc.cpp,
//        -I app/zynqrx/include -I app/zynqrx/src
#include "dvbt2_tx.h"

#include <complex>
#include <new>
#include <vector>

#include "dect2/t2fec.h"

using namespace dect2;

static_assert(sizeof(cf32) == sizeof(dvbt2_cf), "cell layouts differ");

struct dvbt2_tx {
    dvbt2_frame_t frame;
    PlpFec fec;
    FecDims dims;
    int dfl = 0;          // data field bits of a BB frame (Kbch - 80, no padding)
    int frame_idx = 0;
    int pkt_pos = 0;      // byte position in the current 188-byte packet at the next input byte
    uint8_t crc = 0;      // CRC-8 of the packet in progress (sent in place of the next sync byte)
    uint8_t crc_tab[256];
    std::vector<uint8_t> bits;
    std::vector<uint16_t> labels;
    std::vector<cf32> block, plp, plp_il;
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
    tx->labels.resize((size_t)tx->dims.cellsPerBlock);
    tx->plp.resize((size_t)tx->frame.plp_cells);
    tx->mapped.resize((size_t)tx->frame.frame_cells);
    if (err) *err = 0;
    return tx;
}

extern "C" void dvbt2_tx_close(dvbt2_tx_t* tx) { delete tx; }
extern "C" int dvbt2_tx_frame_bytes(const dvbt2_tx_t* tx) { return tx->frame.cfg.fec_blocks * tx->dfl / 8; }
extern "C" const dvbt2_frame_t* dvbt2_tx_layout(const dvbt2_tx_t* tx) { return &tx->frame; }

extern "C" void dvbt2_tx_frame(dvbt2_tx_t* tx, const uint8_t* ts, dvbt2_cf* cells) {
    const int kbch = tx->dims.kBch, n = tx->dims.nLdpc, cpb = tx->dims.cellsPerBlock, bpc = tx->dims.bitsPerCell;
    const int blocks = tx->frame.cfg.fec_blocks, dfl_bytes = tx->dfl / 8;
    const uint8_t* prbs = bbRandomiser();
    const BchCode& bch = bchFor(tx->fec);
    const LdpcCode& ldpc = ldpcFor(tx->fec);
    const std::vector<int>& map = bitInterleaverMap(tx->fec);
    std::vector<uint8_t>& v = tx->bits;

    for (int b = 0; b < blocks; b++) {
        // BBHEADER, normal mode: TS, single stream, CCM, no ISSY, no null-packet deletion
        BbHeader h;
        h.dfl = tx->dfl;
        h.syncd = tx->pkt_pos ? (188 - tx->pkt_pos) * 8 : 0; // bits to the first packet start
        v.assign((size_t)kbch, 0);
        buildBbHeader(h, v.data());
        // data field: the TS bytes, each sync byte replaced by the CRC-8 of the packet before it
        uint8_t* o = v.data() + 80;
        for (int i = 0; i < dfl_bytes; i++) {
            uint8_t byte = *ts++;
            if (tx->pkt_pos == 0) {
                byte = tx->crc;
                tx->crc = 0;
            } else {
                tx->crc = tx->crc_tab[tx->crc ^ byte];
            }
            if (++tx->pkt_pos == 188) tx->pkt_pos = 0;
            for (int k = 7; k >= 0; k--) *o++ = (byte >> k) & 1;
        }
        for (int i = 0; i < kbch; i++) v[(size_t)i] ^= prbs[i];
        bch.encode(v, kbch);
        v.resize((size_t)n);
        ldpc.encode(v);
        for (int c = 0; c < cpb; c++) {
            unsigned l = 0;
            for (int p = 0; p < bpc; p++) l = (l << 1) | v[(size_t)map[(size_t)(c * bpc + p)]];
            tx->labels[(size_t)c] = (uint16_t)l;
        }
        qamMapBlock(tx->fec, tx->labels, tx->block);
        std::copy(tx->block.begin(), tx->block.end(), tx->plp.begin() + (size_t)b * (size_t)cpb);
    }
    cellInterleave(tx->fec, blocks, tx->frame.cfg.ti_blocks, tx->plp, tx->plp_il);
    dvbt2_frame_map(&tx->frame, tx->frame_idx, reinterpret_cast<const dvbt2_cf*>(tx->plp_il.data()), tx->mapped.data());
    dvbt2_freq_interleave(&tx->frame, tx->mapped.data(), cells);
    tx->frame_idx = (tx->frame_idx + 1) % tx->frame.cfg.num_t2_frames;
}
