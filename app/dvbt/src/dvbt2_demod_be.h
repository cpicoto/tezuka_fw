// ============================================================================
// DVB-T2 receive with the hardware back end: its DMA words to transport stream
// ============================================================================
// The other mode of dvbt2_demod.h, on the same object and with the same status.
// With rtl/dvbt2_rx_be.v between the front end and the DMA (design note:
// fpga/dvbt/docs/t2_rx_back_end.md, records in its section 4.5) the stream is
//
//   - the records of the 8 P2 symbols of every frame, unchanged (magic 0xD2E,
//     1706 words, dvbt2_rxword.h); the data symbols are not sent
//   - one record per FEC block the FPGA decoded (magic 0xD2B, type 01): two
//     header words, then the kLdpc bits after LDPC
//   - one record per frame (0xD2B, type 10): noise sum and pilot count
//
// and software is left with: L1 from the P2 records of every frame, telling
// the hardware what the signal is, and BCH, BB de-scrambling, BB header, CRC-8
// and sync bytes per FEC block (dvbt2_rx_block). This header does all of it
// except writing registers:
//
//   dvbt2_demod_t* d = dvbt2_demod_open();
//   dvbt2_demod_be_enter(d, on_config, user);     // the stream is the back end's from here
//   n = dvbt2_demod_be_push(d, words, count, ts, cap);
//
//   on_config(user, cfg) is called from inside dvbt2_demod_be_push every time
//   the hardware must be set up again: for the first L1, and when L1 describes
//   a signal that needs other values ("reconfigure needed"). When
//   cfg->supported: clear enable, write the cfg_* values, set enable (note,
//   section 3). When not (rotated constellation, time interleaving over part of
//   a frame, ...): keep enable 0; nothing can be decoded from this stream, the
//   caller goes back to the all-software stream and dvbt2_demod_push
//   (dvbt2_demod_be_leave). Without a callback: watch status->be_cfg_changes
//   and fetch the values with dvbt2_demod_be_config().
//
// What it does besides:
//   - finds the three kinds of record in a stream cut anywhere, with junk between
//   - FEC block records are checked against the mode (PLP_MOD, PLP_COD, kLdpc)
//     and dropped when they belong to another; after a new configuration they
//     are dropped until the hardware's frame counter starts again at 0 (what was
//     decoded with the old values, still in the DMA ring, must not come out)
//   - blocks whose LDPC parity checks failed go through BCH like the others
//     (counted in be_ldpc_fail; BCH decides whether the block is bad)
//   - drops the mode after DVBT2_DEMOD_L1_LOSS frames whose L1 does not decode;
//     the hardware stays as it is, and is not set up again when the same signal
//     comes back
//   - status: locked (mode known and handled in hardware), the mode, MER from the
//     frame record (n0 = noise sum / pilots / 2 / 512^2, the note's 4.1; it
//     counts quantisation: 46 to 50 dB for a clean signal), the counters of the
//     software path plus the be_* ones. slope_samples stays 0: the stream does
//     not carry it (it is a status output of the back end).
// ============================================================================

#ifndef DVBT2_DEMOD_BE_H
#define DVBT2_DEMOD_BE_H

#include "dvbt2_demod.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DVBT2_BE_MAGIC        0xD2Bu
#define DVBT2_BE_MAX_ITER     22    // covers 256-QAM at 6 MHz on a 100 MHz decoder clock (note, section 3)
#define DVBT2_BE_BLOCK_WORDS  (2 + (13320 + 31) / 32)   // longest FEC block record (rate 5/6)
#define DVBT2_BE_GATE_FRAMES  4     // frames after which block records are used again in any case

// kLdpc of the 16200-bit codes by PLP_COD 0..5 (rtl/dvbt2_be_out.v, f_k)
static inline int dvbt2_be_kldpc(int cod) {
    static const int k[6] = {7200, 9720, 10800, 11880, 12600, 13320};
    return cod >= 0 && cod <= 5 ? k[cod] : 0;
}

// The configuration of the hardware back end for the signal `cfg` (from dvbt2_rx_l1) with
// layout `lay` (dvbt2_frame_init of that cfg, or dvbt2_rx_layout). Returns out->supported.
// The limits are those of the note's section 1 and the widths of the inputs in section 3;
// 2K, SISO, one PLP, 16200-bit frames, no high efficiency mode are dvbt2_rx_l1's own limits.
static inline int dvbt2_be_cfg_from(const dvbt2_cfg_t* cfg, const dvbt2_frame_t* lay, int max_iter, dvbt2_be_cfg_t* out) {
    const char* why = "";
    memset(out, 0, sizeof *out);
    out->valid = 1;
    out->ppi = cfg->pp == 7 ? 5u : (uint32_t)(cfg->pp - 1);
    out->data_symbols = (uint32_t)cfg->data_symbols;
    out->fc = lay->n_fc != 0;
    out->l1post_cells = (uint32_t)lay->l1post_cells;
    out->mod = (uint32_t)cfg->plp_mod;
    out->cod = (uint32_t)cfg->plp_cod;
    out->plp_cells = (uint32_t)lay->plp_cells;
    out->ti = cfg->ti_blocks != 0;
    out->max_iter = (uint32_t)(max_iter > 0 && max_iter < 64 ? max_iter : DVBT2_BE_MAX_ITER);
    if (cfg->plp_rotation) why = "rotated constellation";
    else if (cfg->ti_blocks != 0 && cfg->ti_blocks != cfg->fec_blocks) why = "time interleaving over part of a frame";
    else if (cfg->hem) why = "high efficiency mode";
    else if (!(cfg->pp >= 1 && cfg->pp <= 5) && cfg->pp != 7) why = "pilot pattern";
    else if (cfg->plp_mod < 0 || cfg->plp_mod > 3 || cfg->plp_cod < 0 || cfg->plp_cod > 5) why = "constellation or code rate";
    else if (cfg->data_symbols < 1 || cfg->data_symbols > 4095) why = "data symbols per frame";
    else if (lay->l1post_cells < 0 || lay->l1post_cells > 2047) why = "L1-post size";
    else if (lay->plp_cells < 1 || lay->plp_cells >= (1 << 21)) why = "PLP cells per frame";
    else if (cfg->fec_blocks < 1 || cfg->fec_blocks > 1023) why = "FEC blocks per frame";
    out->reason = why;
    out->supported = why[0] == 0;
    return out->supported;
}

// 1 when the hardware must be written again to go from `a` to `b`
static inline int dvbt2_be_cfg_differs(const dvbt2_be_cfg_t* a, const dvbt2_be_cfg_t* b) {
    if (a->valid != b->valid || a->supported != b->supported) return 1;
    if (!b->supported) return 0; // enable stays 0 either way
    return a->ppi != b->ppi || a->data_symbols != b->data_symbols || a->fc != b->fc || a->l1post_cells != b->l1post_cells ||
           a->mod != b->mod || a->cod != b->cod || a->plp_cells != b->plp_cells || a->ti != b->ti || a->max_iter != b->max_iter;
}

// The stream is the back end's from here on. `fn` (may be 0) is called when the hardware must
// be set up, see the top of this file. Forgets the signal, keeps the counters.
static inline void dvbt2_demod_be_enter(dvbt2_demod_t* d, dvbt2_be_cfg_fn fn, void* user) {
    dvbt2_demod_unlock(d);
    d->be_mode = 1;
    d->st.be_active = 1;
    d->st.be_supported = 0;
    d->be_fn = fn;
    d->be_user = user;
    d->be_cfg.valid = 0;
    d->be_gate = 0;
    d->be_last_frame = -1;
    d->be_frame_bad = 0;
    d->rec_n = 0;
    d->rec_full = 0;
    d->frame_ok = 0;
    d->expect_sym = 0;
    if (d->be_max_iter <= 0) d->be_max_iter = DVBT2_BE_MAX_ITER;
}

// For a caller that wrote `written` to the hardware itself before (or as) it called
// dvbt2_demod_be_enter, e.g. with the mode it had from the all-software path: the callback is
// then not called for the first L1 when it asks for the same values. Block records are used
// from the hardware's frame 0 on, as after any new configuration.
static inline void dvbt2_demod_be_prime(dvbt2_demod_t* d, const dvbt2_be_cfg_t* written) {
    d->be_cfg = *written;
    d->be_gate = DVBT2_BE_GATE_FRAMES;
}

// Back to the all-software stream (dvbt2_demod_push). The caller clears enable.
static inline void dvbt2_demod_be_leave(dvbt2_demod_t* d) {
    dvbt2_demod_unlock(d);
    d->be_mode = 0;
    d->st.be_active = 0;
    d->be_cfg.valid = 0;
    d->rec_n = 0;
    d->rec_full = 0;
    d->frame_ok = 0;
    d->expect_sym = 0;
}

// LDPC iteration limit given out as cfg_max_iter (1..63); takes effect with the next configuration
static inline void dvbt2_demod_be_set_max_iter(dvbt2_demod_t* d, int max_iter) {
    d->be_max_iter = max_iter > 0 && max_iter < 64 ? max_iter : DVBT2_BE_MAX_ITER;
}

// The configuration given out last (valid = 0: no L1 yet). It changed when
// status->be_cfg_changes did.
static inline const dvbt2_be_cfg_t* dvbt2_demod_be_config(const dvbt2_demod_t* d) { return &d->be_cfg; }

// For a caller on the all-software path (dvbt2_demod_push) that wants to know whether the
// signal it is locked to could go to the hardware. Returns 1 and fills *out when it could.
static inline int dvbt2_demod_be_possible(const dvbt2_demod_t* d, dvbt2_be_cfg_t* out) {
    dvbt2_be_cfg_t tmp;
    if (!out) out = &tmp;
    memset(out, 0, sizeof *out);
    out->reason = "no signal";
    if (!d->st.locked || !d->f) return 0;
    return dvbt2_be_cfg_from(&d->st.cfg, d->f, d->be_max_iter, out);
}

// Words of the record that starts with `w`: 0 = not a record header, -1 = a FEC block record
// (its length is in the next word)
static inline int dvbt2_demod_be_header(uint32_t w) {
    if (dvbt2_rxword_is_header(w))
        // only P2 symbols come through the back end
        return ((w >> 16) & 1u) && (w & 0xfffu) < DVBT2_N_P2 ? DVBT2_RXWORD_RECORD : 0;
    if ((w >> 20) != DVBT2_BE_MAGIC) return 0;
    if (((w >> 18) & 3u) == 1u) return -1;
    if (((w >> 18) & 3u) == 2u && (w & 0x1ff00u) == 0) return 3;
    return 0;
}

// Record of a P2 symbol; after the eighth, L1
static inline void dvbt2_demod_be_p2(dvbt2_demod_t* d) {
    dvbt2_rxword_info_t info;
    dvbt2_cfg_t cfg;
    dvbt2_l1_info_t li;
    dvbt2_be_cfg_t hw;
    double noise = 0;
    float n0;
    int err = 0;
    if (dvbt2_rxword_unpack(d->rec, d->car, d->csi, &info)) return;
    d->st.records++;
    d->st.be_p2_records++;
    if (info.sym == 0) {
        d->expect_sym = 0;
        d->frame_ok = 1;
        d->theta = 0;
        if (d->be_gate > 0) d->be_gate--;
    }
    if (info.sym != d->expect_sym) d->frame_ok = 0;
    d->expect_sym = info.sym + 1;
    if (!d->frame_ok) return;
    dvbt2_rxword_equalize(d->probe, info.sym, d->car, d->csi, &d->theta, 0, &noise);
    dvbt2_symbol_cells(d->probe, info.sym, d->car, &d->p2[(size_t)info.sym * DVBT2_C_P2]);
    if (info.sym != DVBT2_N_P2 - 1) return;
    d->frame_ok = 0;
    n0 = d->rx && d->st.n0 > 0.02f ? d->st.n0 : (d->rx ? 0.02f : 0.05f);
    if (dvbt2_rx_l1(d->p2, n0, &cfg, &li)) {
        d->st.l1_fail++;
        if (d->rx && ++d->l1_miss >= DVBT2_DEMOD_L1_LOSS) {
            dvbt2_demod_unlock(d);
            d->st.be_supported = 0;
        }
        return;
    }
    d->st.l1_ok++;
    d->l1_miss = 0;
    d->st.l1 = li;
    if (d->rx && !dvbt2_demod_same_mode(&cfg, &d->st.cfg)) {
        d->st.mode_changes++;
        dvbt2_demod_unlock(d);
    }
    if (!d->rx) {
        d->rx = dvbt2_rx_open_blocks(&cfg, &err);
        if (!d->rx) return;
        d->f = dvbt2_rx_layout(d->rx);
        d->st.symbols = d->f->symbols;
        d->st.n0 = 0;
        d->be_last_frame = -1;
        d->be_frame_bad = 0;
    }
    d->st.cfg = cfg;
    dvbt2_be_cfg_from(&cfg, d->f, d->be_max_iter, &hw);
    d->st.be_supported = hw.supported;
    d->st.locked = hw.supported;
    if (dvbt2_be_cfg_differs(&d->be_cfg, &hw)) {
        // the hardware starts again with these values and its frame counter at 0: nothing it
        // decoded before that is used
        d->be_cfg = hw;
        d->st.be_cfg_changes++;
        d->be_gate = DVBT2_BE_GATE_FRAMES;
        if (d->be_fn) d->be_fn(d->be_user, &d->be_cfg);
    } else {
        d->be_cfg = hw; // nothing to write; the reason may be another one
    }
}

// 1 = records of the hardware's frame `frame` are to be used
static inline int dvbt2_demod_be_open(dvbt2_demod_t* d, int frame) {
    if (!d->rx || !d->st.locked) return 0;
    if (d->be_gate > 0) {
        if (frame != 0) return 0;
        d->be_gate = 0;
    }
    return 1;
}

// Record of a FEC block: BCH and what follows
static inline void dvbt2_demod_be_block(dvbt2_demod_t* d) {
    const uint32_t* r = d->rec;
    const int k = (int)(r[1] & 0x3fffu), blk = (int)(r[0] & 0x3ffu), frame = (int)(r[1] >> 24);
    uint8_t ts[DVBT2_BE_BLOCK_WORDS * 4];
    dvbt2_rx_stats_t rs;
    int bytes;
    if (!d->rx || !d->st.locked || (int)((r[1] >> 14) & 3u) != d->st.cfg.plp_mod || (int)((r[1] >> 16) & 7u) != d->st.cfg.plp_cod ||
        k != dvbt2_rx_block_bits(d->rx) || !dvbt2_demod_be_open(d, frame)) {
        d->st.be_dropped++;
        return;
    }
    bytes = dvbt2_rx_block_bytes(d->rx);
    if (bytes > (int)sizeof ts) { d->st.be_dropped++; return; }
    if (!((r[0] >> 17) & 1u)) d->st.be_ldpc_fail++;
    if ((r[0] >> 16) & 1u) d->st.be_overrun++;
    if (d->be_last_frame >= 0 && !(frame == d->be_last_frame && blk == d->be_last_blk + 1) &&
        !(frame == ((d->be_last_frame + 1) & 0xff) && blk == 0))
        d->st.be_seq_errors++;
    d->be_last_frame = frame;
    d->be_last_blk = blk;
    memset(&rs, 0, sizeof rs);
    if (dvbt2_rx_block(d->rx, r + 2, ts, &rs)) d->be_frame_bad = 1;
    d->st.blocks += (uint64_t)rs.blocks;
    d->st.bad_blocks += (uint64_t)rs.bad_blocks;
    d->st.ldpc_iterations += (r[0] >> 10) & 0x3fu;
    d->st.bch_corrected += (uint64_t)rs.bch_corrected;
    d->st.bad_headers += (uint64_t)rs.bad_headers;
    d->st.packets += (uint64_t)rs.packets;
    d->st.crc_errors += (uint64_t)rs.crc_errors;
    dvbt2_demod_ts(d, ts, (size_t)bytes);
}

// Record of the end of a frame: the frame counters and the noise figure
static inline void dvbt2_demod_be_frame(dvbt2_demod_t* d) {
    const uint32_t* r = d->rec;
    const double sum = (double)r[1] + 4294967296.0 * (double)(r[2] >> 30);
    const long pilots = (long)(r[2] & 0xfffffu);
    d->st.be_frame_records++;
    if (!dvbt2_demod_be_open(d, (int)(r[0] & 0xffu))) return;
    if ((r[0] >> 17) & 1u) {
        d->st.frames_broken++; // a symbol was missing: the blocks up to it were sent, the noise figure is not whole
    } else {
        d->st.frames++;
        if (d->be_frame_bad) d->st.frames_bad++;
        if (pilots > 0) {
            float n0 = (float)(sum / (double)pilots / 2.0 / (512.0 * 512.0));
            d->st.n0 = n0;
            d->st.mer_db = n0 > 0 ? (float)(-10.0 * log10(2.0 * (double)n0)) : 99.0f;
        }
    }
    d->be_frame_bad = 0;
}

// `count` words of the DMA stream behind the hardware back end, in order, cut anywhere. As
// dvbt2_demod_push: whole transport stream packets into ts[0..cap), returns the bytes.
static inline size_t dvbt2_demod_be_push(dvbt2_demod_t* d, const uint32_t* w, size_t count, uint8_t* ts, size_t cap) {
    size_t i = 0;
    while (i < count) {
        uint32_t x = w[i];
        if (d->rec_n == 0) {
            int len = dvbt2_demod_be_header(x);
            i++;
            if (!len) { d->st.stray_words++; continue; }
            d->be_len = len;
            d->rec[d->rec_n++] = x;
            continue;
        }
        if (d->be_len < 0) {
            // second word of a FEC block record: it must name a code and that code's kLdpc
            int cod = (int)((x >> 16) & 7u), k = (int)(x & 0x3fffu);
            if (cod > 5 || k != dvbt2_be_kldpc(cod) || (x & 0x00f80000u)) {
                d->st.stray_words++;    // the word before was no header; this one may be
                d->rec_n = 0;
                continue;
            }
            d->be_len = 2 + (k + 31) / 32;
        }
        d->rec[d->rec_n++] = x;
        i++;
        if (d->rec_n < d->be_len) continue;
        d->rec_n = 0;
        if ((d->rec[0] >> 20) == DVBT2_RXWORD_MAGIC) dvbt2_demod_be_p2(d);
        else if (((d->rec[0] >> 18) & 3u) == 1u) dvbt2_demod_be_block(d);
        else dvbt2_demod_be_frame(d);
    }
    return dvbt2_demod_drain(d, ts, cap);
}

#ifdef __cplusplus
}
#endif

#endif // DVBT2_DEMOD_BE_H
