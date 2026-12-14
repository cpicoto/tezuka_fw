// ============================================================================
// DVB-T2 receive: DMA words of the FPGA front end to transport stream packets
// ============================================================================
// What the receive daemon needs around dvbt2_rxword.h and dvbt2_rx.h, the
// counterpart of dvbt2_mod.h. It takes the word stream of rtl/dvbt2_rx_core.v
// in pieces of any size and does the rest:
//
//   - finds the symbol records in the stream
//   - software's part of the equalizer per record (dvbt2_rxword_equalize)
//   - L1 from the 8 P2 symbols of every frame, with no prior knowledge: the
//     first frame whose L1 decodes gives the mode and is decoded
//   - follows a change of mode (L1 of a later frame describes another signal)
//   - drops the mode after DVBT2_DEMOD_L1_LOSS frames whose L1 does not decode
//   - aligns the transport stream to 188-byte packets
//   - keeps the figures a status page wants
//
//   dvbt2_demod_t* d = dvbt2_demod_open();
//   n = dvbt2_demod_push(d, words, count, ts, cap);   // n bytes, whole packets
//   const dvbt2_demod_status_t* s = dvbt2_demod_status(d);
//
// Not here: the guard interval and whole-carrier frequency offset the FPGA
// must be set to (the daemon tries them and watches `locked`).
//
// With the hardware back end in the FPGA (fpga/dvbt/docs/t2_rx_back_end.md) the
// stream is another one and so is the work: dvbt2_demod_be.h, on the same object.
// ============================================================================

#ifndef DVBT2_DEMOD_H
#define DVBT2_DEMOD_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "dvbt2_frame.h"
#include "dvbt2_rx.h"
#include "dvbt2_rxword.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DVBT2_DEMOD_L1_LOSS 8 // frames in a row without L1 after which the mode is dropped

typedef struct {
    int locked;             // 1 = the mode is known and frames are being decoded
    dvbt2_cfg_t cfg;        // the mode, valid when locked
    dvbt2_l1_info_t l1;     // of the last frame whose L1 decoded
    int symbols;            // symbols per frame (P2 + data), valid when locked
    float n0;               // noise variance per real dimension of the cells, last frame
    float mer_db;           // -10 log10(2 n0): cells over noise on the pilots, last frame
    float slope_samples;    // FFT window drift at the end of the last frame, in samples
    uint32_t mode_changes;  // times L1 described another signal than the one being decoded
    uint32_t l1_ok, l1_fail;
    uint32_t frames;        // frames given to the decoder
    uint32_t frames_bad;    // of those, frames with at least one FEC block not decoded
    uint32_t frames_broken; // frames dropped: a record missing or out of order
    uint64_t records, stray_words;
    uint64_t blocks, bad_blocks, ldpc_iterations, bch_corrected, bad_headers;
    uint64_t packets, crc_errors;
    uint64_t ts_bytes;      // given out by dvbt2_demod_push
    uint64_t ts_dropped;    // bytes dropped while looking for packet sync or for lack of room
    // ---- hardware back end (dvbt2_demod_be.h); all 0 on the all-software path ----
    int be_active;          // 1 = the stream is taken as the back end's (dvbt2_demod_be_push)
    int be_supported;       // 1 = the mode L1 gave last is one the hardware back end handles
    uint32_t be_cfg_changes;// times the configuration for the hardware changed (first one included)
    uint64_t be_ldpc_fail;  // FEC blocks the hardware gave with parity checks failing (BCH tried all the same)
    uint64_t be_overrun;    // FEC blocks flagged "cells may have been overwritten"
    uint64_t be_seq_errors; // FEC blocks not following the one before (blocks lost)
    uint64_t be_dropped;    // FEC block records not used: no mode, another mode's, or before a new configuration took
    uint64_t be_p2_records, be_frame_records;
} dvbt2_demod_status_t;

// What the hardware back end must be set to for the signal (the inputs of rtl/dvbt2_rx_be.v,
// section 3 of t2_rx_back_end.md). Filled by dvbt2_be_cfg_from() in dvbt2_demod_be.h.
typedef struct {
    int valid;              // 0 = no mode known yet, nothing below means anything
    int supported;          // 1 = the hardware handles this mode: write the values and set enable.
                            // 0 = it does not (keep enable 0, decode in software); see `reason`
    const char* reason;     // why not, a constant string ("" when supported)
    uint32_t ppi;           // cfg_ppi           3 bits   0..4 = PP1..PP5, 5 = PP7
    uint32_t data_symbols;  // cfg_data_symbols  12 bits
    uint32_t fc;            // cfg_fc            1 = the last symbol is a frame closing symbol
    uint32_t l1post_cells;  // cfg_l1post_cells  11 bits  L1_POST_SIZE
    uint32_t mod;           // cfg_mod           2 bits   PLP_MOD
    uint32_t cod;           // cfg_cod           3 bits   PLP_COD
    uint32_t plp_cells;     // cfg_plp_cells     21 bits
    uint32_t ti;            // cfg_ti            1 = one FEC block per TI block, 0 = time interleaving off
    uint32_t max_iter;      // cfg_max_iter      6 bits   the caller's choice (dvbt2_demod_be_set_max_iter)
} dvbt2_be_cfg_t;

// Called from inside dvbt2_demod_be_push when the configuration for the hardware changed
typedef void (*dvbt2_be_cfg_fn)(void* user, const dvbt2_be_cfg_t* cfg);

typedef struct {
    dvbt2_demod_status_t st;
    dvbt2_rx_t* rx;
    const dvbt2_frame_t* f;     // layout of the signal, 0 until the mode is known
    dvbt2_frame_t* probe;       // layout good enough for the P2 symbols
    uint32_t rec[DVBT2_RXWORD_RECORD];
    int rec_n;
    dvbt2_cf car[DVBT2_K_TOTAL];
    uint8_t csi[DVBT2_K_TOTAL];
    dvbt2_cf p2[DVBT2_N_P2 * DVBT2_C_P2];
    dvbt2_cf* cells;
    size_t got;
    int expect_sym, frame_ok, l1_miss;
    float theta;
    double noise_sum;
    long noise_pilots;
    uint8_t* fifo;              // transport stream not yet given out
    size_t fifo_n, fifo_cap;
    int ts_sync;                // 1 = fifo starts on a packet boundary
    int threads;                // for the decoder (dvbt2_rx_set_threads), 0 = its default
    // ---- hardware back end (dvbt2_demod_be.h) ----
    int be_mode;                // 1 = dvbt2_demod_be_push is in use
    int be_len;                 // words of the record being collected, -1 = not known yet
    int be_gate;                // > 0: block records are not used yet (a new configuration)
    int be_last_frame, be_last_blk, be_frame_bad;
    int be_max_iter;
    dvbt2_be_cfg_t be_cfg;      // the configuration given out last (valid = 0: none)
    dvbt2_be_cfg_fn be_fn;
    void* be_user;
} dvbt2_demod_t;

static inline void dvbt2_demod_unlock(dvbt2_demod_t* d) {
    if (d->rx) dvbt2_rx_close(d->rx);
    d->rx = 0;
    d->f = 0;
    free(d->cells);
    d->cells = 0;
    d->st.locked = 0;
    d->l1_miss = 0;
    d->ts_sync = 0;
    d->st.ts_dropped += d->fifo_n;
    d->fifo_n = 0;
}

static inline void dvbt2_demod_close(dvbt2_demod_t* d) {
    if (!d) return;
    dvbt2_demod_unlock(d);
    free(d->probe);
    free(d->fifo);
    free(d);
}

static inline dvbt2_demod_t* dvbt2_demod_open(void) {
    dvbt2_demod_t* d = (dvbt2_demod_t*)calloc(1, sizeof *d);
    if (!d) return 0;
    d->probe = (dvbt2_frame_t*)calloc(1, sizeof *d->probe);
    if (!d->probe || dvbt2_rxword_probe(d->probe)) {
        dvbt2_demod_close(d);
        return 0;
    }
    return d;
}

// Threads the decoder may use for the FEC blocks of a frame (the caller's included)
static inline void dvbt2_demod_set_threads(dvbt2_demod_t* d, int threads) {
    d->threads = threads;
    if (d->rx && threads > 0) dvbt2_rx_set_threads(d->rx, threads);
}

// Forget the signal and the counters (after a retune)
static inline void dvbt2_demod_reset(dvbt2_demod_t* d) {
    dvbt2_demod_unlock(d);
    memset(&d->st, 0, sizeof d->st);
    d->rec_n = 0;
    d->frame_ok = 0;
    d->expect_sym = 0;
    // hardware back end: the configuration is given out again with the next L1
    d->st.be_active = d->be_mode;
    d->be_cfg.valid = 0;
    d->be_gate = 0;
    d->be_last_frame = -1;
    d->be_frame_bad = 0;
}

static inline const dvbt2_demod_status_t* dvbt2_demod_status(const dvbt2_demod_t* d) { return &d->st; }

// Fields of the configuration that make two signals different for the decoder
static inline int dvbt2_demod_same_mode(const dvbt2_cfg_t* a, const dvbt2_cfg_t* b) {
    return a->plp_mod == b->plp_mod && a->plp_cod == b->plp_cod && a->plp_rotation == b->plp_rotation &&
           a->fec_blocks == b->fec_blocks && a->ti_blocks == b->ti_blocks && a->gi == b->gi && a->pp == b->pp &&
           a->l1_mod == b->l1_mod && a->data_symbols == b->data_symbols && a->num_t2_frames == b->num_t2_frames &&
           a->t2_version == b->t2_version && a->l1_scrambled == b->l1_scrambled && a->hem == b->hem &&
           a->plp_id == b->plp_id;
}

static inline void dvbt2_demod_ts(dvbt2_demod_t* d, const uint8_t* p, size_t n) {
    if (d->fifo_n + n > d->fifo_cap) {
        size_t cap = d->fifo_cap ? d->fifo_cap : 65536;
        uint8_t* q;
        while (cap < d->fifo_n + n) cap *= 2;
        q = (uint8_t*)realloc(d->fifo, cap);
        if (!q) { d->st.ts_dropped += n; return; }
        d->fifo = q;
        d->fifo_cap = cap;
    }
    memcpy(d->fifo + d->fifo_n, p, n);
    d->fifo_n += n;
}

// One record. Returns 1 when a frame went through the decoder.
static inline int dvbt2_demod_record(dvbt2_demod_t* d) {
    dvbt2_rxword_info_t info;
    const dvbt2_frame_t* lay;
    double noise = 0;
    int sym, np;
    if (dvbt2_rxword_unpack(d->rec, d->car, d->csi, &info)) return 0;
    d->st.records++;
    sym = info.sym;
    if (sym == 0) {
        if (d->frame_ok && d->f && d->expect_sym > 0 && d->expect_sym < d->f->symbols) d->st.frames_broken++;
        d->expect_sym = 0;
        d->frame_ok = 1;
        d->got = 0;
        d->noise_sum = 0;
        d->noise_pilots = 0;
        d->theta = 0;
    }
    if (sym != d->expect_sym) {
        if (d->frame_ok && d->f && d->expect_sym < d->f->symbols) d->st.frames_broken++;
        d->frame_ok = 0;
    }
    d->expect_sym = sym + 1;
    if (!d->frame_ok) return 0;
    lay = d->f ? d->f : d->probe;
    if (sym >= DVBT2_N_P2 && (!d->f || sym >= d->f->symbols)) return 0;
    np = dvbt2_rxword_equalize(lay, sym, d->car, d->csi, &d->theta, 0, &noise);
    if (sym < DVBT2_N_P2) {
        dvbt2_symbol_cells(lay, sym, d->car, &d->p2[(size_t)sym * DVBT2_C_P2]);
        if (sym != DVBT2_N_P2 - 1) return 0;
        {
            // L1 of this frame, before its data symbols: it gives the mode when there is none,
            // and shows a change of mode before a frame is taken apart with the wrong layout
            dvbt2_cfg_t cfg;
            dvbt2_l1_info_t li;
            int err = 0;
            float n0 = d->f && d->st.n0 > 0.02f ? d->st.n0 : (d->f ? 0.02f : 0.05f);
            if (dvbt2_rx_l1(d->p2, n0, &cfg, &li)) {
                d->st.l1_fail++;
                if (!d->f) { d->frame_ok = 0; return 0; }
                if (++d->l1_miss >= DVBT2_DEMOD_L1_LOSS) { dvbt2_demod_unlock(d); d->frame_ok = 0; return 0; }
            } else {
                d->st.l1_ok++;
                d->l1_miss = 0;
                d->st.l1 = li;
                if (d->f && !dvbt2_demod_same_mode(&cfg, &d->st.cfg)) {
                    d->st.mode_changes++;
                    dvbt2_demod_unlock(d);
                }
                if (!d->f) {
                    d->rx = dvbt2_rx_open(&cfg, &err);
                    if (!d->rx) { d->frame_ok = 0; return 0; }
                    if (d->threads > 0) dvbt2_rx_set_threads(d->rx, d->threads);
                    d->f = dvbt2_rx_layout(d->rx);
                    d->cells = (dvbt2_cf*)malloc(sizeof(dvbt2_cf) * (size_t)d->f->frame_cells);
                    if (!d->cells) { dvbt2_demod_unlock(d); d->frame_ok = 0; return 0; }
                    d->st.symbols = d->f->symbols;
                    d->st.locked = 1;
                }
                d->st.cfg = cfg;
            }
        }
        memcpy(d->cells, d->p2, sizeof d->p2);
        d->got = DVBT2_N_P2 * DVBT2_C_P2;
        return 0;
    }
    d->got += (size_t)dvbt2_symbol_cells(d->f, sym, d->car, &d->cells[d->got]);
    d->noise_sum += noise;
    d->noise_pilots += np;
    if (sym != d->f->symbols - 1) return 0;
    {
        // the frame is complete
        float n0 = dvbt2_rxword_n0(d->noise_sum, d->noise_pilots, 0.01f);
        dvbt2_rx_stats_t rs;
        size_t fb = (size_t)dvbt2_rx_frame_bytes(d->rx);
        uint8_t* ts;
        d->frame_ok = 0;
        d->st.n0 = n0;
        d->st.mer_db = n0 > 0 ? (float)(-10.0 * log10(2.0 * (double)n0)) : 99.0f;
        d->st.slope_samples = (float)((double)d->theta * DVBT2_FFT / (2.0 * 3.14159265358979323846));
        ts = (uint8_t*)malloc(fb);
        if (!ts) return 0;
        memset(&rs, 0, sizeof rs);
        dvbt2_rx_frame(d->rx, d->cells, n0, ts, &rs);
        d->st.frames++;
        if (rs.bad_blocks) d->st.frames_bad++;
        d->st.blocks += (uint64_t)rs.blocks;
        d->st.bad_blocks += (uint64_t)rs.bad_blocks;
        d->st.ldpc_iterations += (uint64_t)rs.ldpc_iterations;
        d->st.bch_corrected += (uint64_t)rs.bch_corrected;
        d->st.bad_headers += (uint64_t)rs.bad_headers;
        d->st.packets += (uint64_t)rs.packets;
        d->st.crc_errors += (uint64_t)rs.crc_errors;
        dvbt2_demod_ts(d, ts, fb);
        free(ts);
    }
    return 1;
}

// Whole 188-byte packets out of the fifo into ts[0..cap). Returns the bytes written.
static inline size_t dvbt2_demod_drain(dvbt2_demod_t* d, uint8_t* ts, size_t cap) {
    size_t out = 0, pos = 0;
    for (;;) {
        if (!d->ts_sync) {
            // three sync bytes 188 apart
            size_t o = pos;
            while (o + 2 * 188 < d->fifo_n && !(d->fifo[o] == 0x47 && d->fifo[o + 188] == 0x47 && d->fifo[o + 376] == 0x47)) o++;
            d->st.ts_dropped += o - pos;
            pos = o;
            if (pos + 2 * 188 >= d->fifo_n) break;
            d->ts_sync = 1;
        }
        if (pos + 188 > d->fifo_n || out + 188 > cap) break;
        if (d->fifo[pos] != 0x47) { d->ts_sync = 0; continue; }
        memcpy(ts + out, d->fifo + pos, 188);
        out += 188;
        pos += 188;
    }
    if (pos) {
        memmove(d->fifo, d->fifo + pos, d->fifo_n - pos);
        d->fifo_n -= pos;
    }
    // no reader, or one that is too slow: keep at most 4 MB
    if (d->fifo_n > ((size_t)4 << 20)) {
        d->st.ts_dropped += d->fifo_n;
        d->fifo_n = 0;
        d->ts_sync = 0;
    }
    d->st.ts_bytes += out;
    return out;
}

// `count` words of the receive DMA stream, in order, cut anywhere. Writes whole transport
// stream packets to ts[0..cap) and returns the number of bytes; what does not fit is kept for
// the next call (call with count 0 to fetch it).
static inline size_t dvbt2_demod_push(dvbt2_demod_t* d, const uint32_t* w, size_t count, uint8_t* ts, size_t cap) {
    size_t i;
    for (i = 0; i < count; i++) {
        if (d->rec_n == 0 && !dvbt2_rxword_is_header(w[i])) {
            d->st.stray_words++;
            continue;
        }
        d->rec[d->rec_n++] = w[i];
        if (d->rec_n == DVBT2_RXWORD_RECORD) {
            d->rec_n = 0;
            dvbt2_demod_record(d);
        }
    }
    return dvbt2_demod_drain(d, ts, cap);
}

#ifdef __cplusplus
}
#endif

#endif // DVBT2_DEMOD_H
