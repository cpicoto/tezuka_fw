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
//   - decodes the FEC blocks in a thread of its own when asked to (dvbt2_demod_set_async), so that
//     the symbols of the next frames are received meanwhile. Without it a frame's whole decoding
//     time is added to the time its symbols take, and a board loses frames it has the power for
//     (issue 60). All other functions stay with one caller's thread.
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
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/resource.h>
#endif

#include "dvbt2_frame.h"
#include "dvbt2_rx.h"
#include "dvbt2_rxword.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DVBT2_DEMOD_L1_LOSS 8 // frames in a row without L1 after which the mode is dropped
#define DVBT2_DEMOD_L1_KEEP 4 // L1 cells kept, one set per FRAME_IDX (2 in this project's own signals)
#define DVBT2_DEMOD_QUEUE 6   // most frames that can wait for the decoder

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
    uint32_t frames_skipped;// frames not decoded because the decoder was still busy with those before
    uint32_t l1_decodes;    // times L1 went through its decoder; the others were the same as one before
    uint32_t resyncs;       // records with words missing, after which the next header was looked for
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

// The L1 cells of a frame whose L1 decoded, and what they said
typedef struct {
    int used;
    dvbt2_cfg_t cfg;
    dvbt2_l1_info_t l1;
    dvbt2_cf cells[DVBT2_L1PRE_CELLS + DVBT2_L1POST_MAX];
} dvbt2_demod_l1_t;

// A frame on its way through the decoder
typedef struct {
    uint32_t* cells;            // dvbt2_rx_plp_cells() of them, see dvbt2_rx_put
    uint8_t* ts;
    float n0;
    dvbt2_rx_stats_t rs;
} dvbt2_demod_job_t;

typedef struct {
    dvbt2_demod_status_t st;
    dvbt2_rx_t* rx;
    const dvbt2_frame_t* f;     // layout of the signal, 0 until the mode is known
    dvbt2_frame_t* probe;       // layout good enough for the P2 symbols
    dvbt2_carrier_lists_t* lists;       // of `probe` (P2 only) and of `f`
    uint32_t rec[1 + DVBT2_EQ_CARRIERS];        // a record, and room for the equalizer to read on
    int rec_n;
    int rec_full;               // 1 = rec holds the whole record that went before
    uint32_t eq[DVBT2_EQ_CARRIERS];             // its carriers, equalized
    uint32_t p2w[DVBT2_N_P2 * DVBT2_C_P2];      // data cells of the P2 symbols, as dvbt2_rx_put takes them
    dvbt2_cf car[DVBT2_K_TOTAL];
    uint8_t csi[DVBT2_K_TOTAL];
    dvbt2_cf p2[DVBT2_N_P2 * DVBT2_C_P2];
    size_t got;
    int expect_sym, frame_ok, l1_miss;
    int hold;                   // see dvbt2_demod_hold
    void (*tap)(void* user, const uint32_t* rec);       // see dvbt2_demod_set_tap
    void* tap_user;
    dvbt2_demod_l1_t* l1_seen;  // DVBT2_DEMOD_L1_KEEP of them
    int l1_next;                // the one to overwrite next
    // frames: job[sent % jobs] is being filled, those from `done` to `sent` wait for the decoder or
    // are in it, those from `taken` to `done` are decoded. `sent` and `taken` belong to the caller's
    // thread, `done` and `quit` to the lock.
    dvbt2_demod_job_t job[DVBT2_DEMOD_QUEUE + 1];
    int jobs;                   // places, 0 = no mode
    uint32_t sent, done, taken;
    int async, async_wait;      // frames that may wait; 1 = wait for a place instead of dropping a frame
    int nice_;                  // added to the nice value of the decoder's thread
    int running, quit;
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t to_decoder, from_decoder;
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

static inline void dvbt2_demod_decode(dvbt2_rx_t* rx, dvbt2_demod_job_t* j) {
    memset(&j->rs, 0, sizeof j->rs);
    dvbt2_rx_decode(rx, j->cells, j->n0, j->ts, &j->rs);
}

// The decoder's thread. d->rx does not change while a frame is waiting (dvbt2_demod_unlock waits).
static void* dvbt2_demod_thread(void* arg) {
    dvbt2_demod_t* d = (dvbt2_demod_t*)arg;
#ifdef __linux__
    if (d->nice_) (void)setpriority(PRIO_PROCESS, 0, getpriority(PRIO_PROCESS, 0) + d->nice_); // of this thread
#endif
    pthread_mutex_lock(&d->mu);
    while (!d->quit) {
        dvbt2_demod_job_t* j;
        dvbt2_rx_t* rx;
        if (d->done == d->sent) { pthread_cond_wait(&d->to_decoder, &d->mu); continue; }
        j = &d->job[d->done % (uint32_t)d->jobs];
        rx = d->rx;
        pthread_mutex_unlock(&d->mu);
        dvbt2_demod_decode(rx, j);
        pthread_mutex_lock(&d->mu);
        d->done++;
        dvbt2_rx_set_waiting(rx, (int)(d->sent - d->done) - 1);
        pthread_cond_signal(&d->from_decoder);
    }
    pthread_mutex_unlock(&d->mu);
    return 0;
}

// Takes over the frames that are decoded. wait: 0 = those there are, 1 = until a place is free,
// 2 = all frames given to the decoder. Returns the number of free places.
static inline int dvbt2_demod_take(dvbt2_demod_t* d, int wait) {
    uint32_t done;
    if (!d->jobs) return 0;
    pthread_mutex_lock(&d->mu);
    while (d->running && ((wait == 2 && d->done != d->sent) ||
                          (wait == 1 && d->done == d->taken && d->sent - d->taken >= (uint32_t)d->jobs)))
        pthread_cond_wait(&d->from_decoder, &d->mu);
    done = d->done;
    pthread_mutex_unlock(&d->mu);
    for (; d->taken != done; d->taken++) {
        const dvbt2_demod_job_t* j = &d->job[d->taken % (uint32_t)d->jobs];
        d->st.frames++;
        if (j->rs.bad_blocks) d->st.frames_bad++;
        // nothing decoded: the next L1 is looked at again, should this have been another signal
        if (j->rs.bad_blocks >= j->rs.blocks)
            for (int i = 0; i < DVBT2_DEMOD_L1_KEEP; i++) d->l1_seen[i].used = 0;
        d->st.blocks += (uint64_t)j->rs.blocks;
        d->st.bad_blocks += (uint64_t)j->rs.bad_blocks;
        d->st.ldpc_iterations += (uint64_t)j->rs.ldpc_iterations;
        d->st.bch_corrected += (uint64_t)j->rs.bch_corrected;
        d->st.bad_headers += (uint64_t)j->rs.bad_headers;
        d->st.packets += (uint64_t)j->rs.packets;
        d->st.crc_errors += (uint64_t)j->rs.crc_errors;
        dvbt2_demod_ts(d, j->ts, (size_t)dvbt2_rx_frame_bytes(d->rx));
    }
    return d->jobs - (int)(d->sent - d->taken);
}

static inline void dvbt2_demod_jobs_free(dvbt2_demod_t* d) {
    for (int i = 0; i <= DVBT2_DEMOD_QUEUE; i++) {
        free(d->job[i].cells);
        free(d->job[i].ts);
        d->job[i].cells = 0;
        d->job[i].ts = 0;
    }
    d->jobs = 0;
}

// Places for the frames of the mode just opened. Returns 0, or -1 without memory.
static inline int dvbt2_demod_jobs_alloc(dvbt2_demod_t* d) {
    int want = 1 + d->async;
    if (want > 3 && d->f->frame_cells > 600000) want = 3; // long frames of wide channels: 2.5 MB a place and more
    int got = 0;
    for (; got < want; got++) {
        dvbt2_demod_job_t* j = &d->job[got];
        j->cells = (uint32_t*)malloc(sizeof(uint32_t) * (size_t)dvbt2_rx_plp_cells(d->rx));
        j->ts = (uint8_t*)malloc((size_t)dvbt2_rx_frame_bytes(d->rx));
        if (!j->cells || !j->ts) break;
    }
    // the decoder thread reads these under the lock (it may wake at any time)
    pthread_mutex_lock(&d->mu);
    d->sent = d->done = d->taken = 0;
    d->jobs = got;
    pthread_mutex_unlock(&d->mu);
    if (d->jobs == 0) { dvbt2_demod_jobs_free(d); return -1; }
    if (d->async && !d->running) {
        d->quit = 0;
        d->running = pthread_create(&d->thread, 0, dvbt2_demod_thread, d) == 0; // else decode in this one
    }
    return 0;
}

static inline void dvbt2_demod_unlock(dvbt2_demod_t* d) {
    dvbt2_demod_take(d, 2);
    dvbt2_demod_jobs_free(d);
    if (d->rx) dvbt2_rx_close(d->rx);
    d->rx = 0;
    d->f = 0;
    d->st.locked = 0;
    d->l1_miss = 0;
    if (d->l1_seen)
        for (int i = 0; i < DVBT2_DEMOD_L1_KEEP; i++) d->l1_seen[i].used = 0;
    // whole packets in the fifo are still given out; the rest belongs to a packet that does not come
    {
        size_t keep = d->ts_sync ? d->fifo_n - d->fifo_n % 188 : 0;
        d->st.ts_dropped += d->fifo_n - keep;
        d->fifo_n = keep;
        if (!keep) d->ts_sync = 0;
    }
}

static inline void dvbt2_demod_close(dvbt2_demod_t* d) {
    if (!d) return;
    if (d->running) { // the frame in the decoder is finished, those that wait are not decoded
        pthread_mutex_lock(&d->mu);
        d->quit = 1;
        pthread_cond_signal(&d->to_decoder);
        pthread_mutex_unlock(&d->mu);
        pthread_join(d->thread, 0);
        d->running = 0;
    }
    dvbt2_demod_jobs_free(d);
    dvbt2_demod_unlock(d);
    pthread_cond_destroy(&d->to_decoder);
    pthread_cond_destroy(&d->from_decoder);
    pthread_mutex_destroy(&d->mu);
    free(d->l1_seen);
    free(d->probe);
    free(d->lists);
    free(d->fifo);
    free(d);
}

static inline dvbt2_demod_t* dvbt2_demod_open(void) {
    dvbt2_demod_t* d = (dvbt2_demod_t*)calloc(1, sizeof *d);
    if (!d) return 0;
    pthread_mutex_init(&d->mu, 0);
    pthread_cond_init(&d->to_decoder, 0);
    pthread_cond_init(&d->from_decoder, 0);
    d->probe = (dvbt2_frame_t*)calloc(1, sizeof *d->probe);
    d->l1_seen = (dvbt2_demod_l1_t*)calloc(DVBT2_DEMOD_L1_KEEP, sizeof *d->l1_seen);
    d->lists = (dvbt2_carrier_lists_t*)calloc(1, sizeof *d->lists);
    if (!d->probe || !d->l1_seen || !d->lists || dvbt2_rxword_probe(d->probe)) {
        dvbt2_demod_close(d);
        return 0;
    }
    dvbt2_carrier_lists_set(d->probe, d->lists);    // the P2 symbols are the same in every mode
    return d;
}

// Threads the decoder may use for the FEC blocks of a frame (the one it runs in included).
// Before the first words, as dvbt2_demod_set_async.
static inline void dvbt2_demod_set_threads(dvbt2_demod_t* d, int threads) {
    d->threads = threads;
    if (d->rx && threads > 0) { dvbt2_demod_take(d, 2); dvbt2_rx_set_threads(d->rx, threads); }
}

// Decode in a thread of its own, with up to `frames` complete frames waiting for it (0 = decode
// inside dvbt2_demod_push, the default). When that many wait and another frame starts: with `wait`
// dvbt2_demod_push waits (recordings), without it that frame is skipped whole (live: the words would
// be lost otherwise, and with them parts of two or more frames). A frame comes out of a later
// dvbt2_demod_push than the one that completed it; dvbt2_demod_finish() waits for all of them.
static inline void dvbt2_demod_set_async(dvbt2_demod_t* d, int frames, int wait) {
    d->async = frames < 0 ? 0 : frames > DVBT2_DEMOD_QUEUE ? DVBT2_DEMOD_QUEUE : frames;
    d->async_wait = wait;
}

// 1 = without a mode, frames that begin now are passed over: they were received with settings that
// have been changed since. An L1 that does not decode takes 90 ms and more on the Zynq, a frame 64 ms.
static inline void dvbt2_demod_hold(dvbt2_demod_t* d, int on) { d->hold = on; }

// fn sees every record that comes without a mode and without dvbt2_demod_hold: the search looks at them (dvbt2_offset.h)
static inline void dvbt2_demod_set_tap(dvbt2_demod_t* d, void (*fn)(void* user, const uint32_t* rec), void* user) {
    d->tap = fn;
    d->tap_user = user;
}

// How much the decoder's thread gives way to others (nice value), before dvbt2_demod_set_async works
static inline void dvbt2_demod_set_nice(dvbt2_demod_t* d, int add) { d->nice_ = add; }

// Waits until every complete frame is decoded; dvbt2_demod_push with no words then gives the rest
static inline void dvbt2_demod_finish(dvbt2_demod_t* d) { dvbt2_demod_take(d, 2); }

// Forget the signal and the counters (after a retune)
static inline void dvbt2_demod_reset(dvbt2_demod_t* d) {
    dvbt2_demod_unlock(d);
    memset(&d->st, 0, sizeof d->st);
    d->fifo_n = 0;
    d->ts_sync = 0;
    d->rec_n = 0;
    d->rec_full = 0;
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
           a->plp_id == b->plp_id && a->lite == b->lite;
}

// How alike two sets of cells are: 1 = the same, around 0 = unrelated; noise lowers it to S / (S + N)
static inline float dvbt2_demod_alike(const dvbt2_cf* a, const dvbt2_cf* b, int n) {
    float ab = 0, aa = 0, bb = 0;
    for (int i = 0; i < n; i++) {
        ab += a[i].re * b[i].re + a[i].im * b[i].im;
        aa += a[i].re * a[i].re + a[i].im * a[i].im;
        bb += b[i].re * b[i].re + b[i].im * b[i].im;
    }
    return aa > 0 && bb > 0 ? ab / sqrtf(aa * bb) : 0;
}

// L1 of the frame whose P2 cells are in d->p2. The signalling of a running signal repeats, but for
// FRAME_IDX: frames whose L1 cells are those of one decoded before need no decoding, which takes as
// long as several FEC blocks. Any other content has other parity bits, hence about half of the cells
// different, and goes through the decoder (as everything does below 0 dB). Returns as dvbt2_rx_l1.
static inline int dvbt2_demod_l1(dvbt2_demod_t* d, float n0, dvbt2_cfg_t* cfg, dvbt2_l1_info_t* li) {
    dvbt2_cf de[DVBT2_N_P2 * DVBT2_C_P2], c[DVBT2_L1PRE_CELLS + DVBT2_L1POST_MAX];
    const int post = d->f ? d->f->l1post_cells : 0;
    dvbt2_demod_l1_t* e;
    int rc;
    if (post) {
        for (int l = 0; l < DVBT2_N_P2; l++)
            dvbt2_freq_deinterleave_sym(d->probe, l, d->p2 + l * DVBT2_C_P2, de + l * DVBT2_C_P2);
        dvbt2_l1_demap(de, post, c, c + DVBT2_L1PRE_CELLS);
        for (int i = 0; i < DVBT2_DEMOD_L1_KEEP; i++) {
            e = &d->l1_seen[i];
            if (e->used && dvbt2_demod_alike(c, e->cells, DVBT2_L1PRE_CELLS) > 0.5f &&
                dvbt2_demod_alike(c + DVBT2_L1PRE_CELLS, e->cells + DVBT2_L1PRE_CELLS, post) > 0.5f) {
                *cfg = e->cfg;
                *li = e->l1;
                return 0;
            }
        }
    }
    d->st.l1_decodes++;
    rc = dvbt2_rx_l1(d->p2, n0, cfg, li);
    // kept once the mode is known: the next frame with this FRAME_IDX is compared with it
    if (rc == 0 && post && dvbt2_demod_same_mode(cfg, &d->st.cfg)) {
        e = &d->l1_seen[d->l1_next];
        d->l1_next = (d->l1_next + 1) % DVBT2_DEMOD_L1_KEEP;
        e->cfg = *cfg;
        e->l1 = *li;
        memcpy(e->cells, c, sizeof(dvbt2_cf) * (size_t)(DVBT2_L1PRE_CELLS + post));
        e->used = 1;
    }
    return rc;
}

// One record. Returns 1 when a frame went through the decoder.
static inline int dvbt2_demod_record(dvbt2_demod_t* d) {
    const dvbt2_frame_t* lay;
    const dvbt2_carriers_t* c;
    double noise = 0;
    dvbt2_demod_job_t* j;
    int sym, np;
    d->st.records++;
    if (d->tap && !d->f && !d->hold) d->tap(d->tap_user, d->rec);
    sym = (int)(d->rec[0] & 0xfffu);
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
        // the symbols end early, or this is another frame, which begins without its first symbol
        if (d->frame_ok && d->f && d->expect_sym < d->f->symbols) d->st.frames_broken++;
        if (sym < d->expect_sym && d->f) d->st.frames_broken++;
        d->frame_ok = 0;
    }
    d->expect_sym = sym + 1;
    if (sym == 0 && d->hold && !d->f) d->frame_ok = 0;
    if (!d->frame_ok) return 0;
    lay = d->f ? d->f : d->probe;
    if (sym >= DVBT2_N_P2 && (!d->f || sym >= d->f->symbols)) return 0;
    c = dvbt2_carriers_of(lay, d->lists, sym);
    np = dvbt2_rxword_equalize_words(c, lay->pn[sym], d->rec + 1, &d->theta, d->eq, &noise);
    if (sym < DVBT2_N_P2) {
        // for the decoder, and for L1 as floating point
        uint32_t* w = &d->p2w[(size_t)sym * DVBT2_C_P2];
        dvbt2_cf* p = &d->p2[(size_t)sym * DVBT2_C_P2];
        for (int i = 0; i < c->nd; i++) {
            w[i] = d->eq[c->data[i]];
            p[i].re = (float)(int16_t)(w[i] & 0xffffu) * (1.0f / DVBT2_EQ_ONE);
            p[i].im = (float)(int16_t)(w[i] >> 16) * (1.0f / DVBT2_EQ_ONE);
        }
        if (sym != DVBT2_N_P2 - 1) return 0;
        {
            // L1 of this frame, before its data symbols: it gives the mode when there is none,
            // and shows a change of mode before a frame is taken apart with the wrong layout
            dvbt2_cfg_t cfg;
            dvbt2_l1_info_t li;
            int err = 0;
            float n0 = d->f && d->st.n0 > 0.02f ? d->st.n0 : (d->f ? 0.02f : 0.05f);
            if (dvbt2_demod_l1(d, n0, &cfg, &li)) {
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
                    dvbt2_carrier_lists_set(d->f, d->lists);
                    if (dvbt2_demod_jobs_alloc(d)) { dvbt2_demod_unlock(d); d->frame_ok = 0; return 0; }
                    d->st.symbols = d->f->symbols;
                    d->st.locked = 1;
                }
                d->st.cfg = cfg;
            }
        }
        // a place for the data symbols
        if (dvbt2_demod_take(d, d->async_wait ? 1 : 0) < 1) {
            d->st.frames_skipped++;
            d->frame_ok = 0;
            return 0;
        }
        j = &d->job[d->sent % (uint32_t)d->jobs];
        for (int l = 0; l < DVBT2_N_P2; l++)
            dvbt2_rx_put(d->rx, l, l * DVBT2_C_P2, DVBT2_C_P2, 0, &d->p2w[(size_t)l * DVBT2_C_P2], j->cells);
        d->got = DVBT2_N_P2 * DVBT2_C_P2;
        return 0;
    }
    j = &d->job[d->sent % (uint32_t)d->jobs];
    dvbt2_rx_put(d->rx, sym, (int)d->got, c->nd, c->data, d->eq, j->cells);
    d->got += (size_t)c->nd;
    d->noise_sum += noise;
    d->noise_pilots += np;
    if (sym != d->f->symbols - 1) return 0;
    {
        // the frame is complete
        float n0 = dvbt2_rxword_n0(d->noise_sum, d->noise_pilots, 0.01f);
        d->frame_ok = 0;
        d->st.n0 = n0;
        d->st.mer_db = n0 > 0 ? (float)(-10.0 * log10(2.0 * (double)n0)) : 99.0f;
        d->st.slope_samples = (float)((double)d->theta * DVBT2_FFT / (2.0 * 3.14159265358979323846));
        j->n0 = n0;
        pthread_mutex_lock(&d->mu);
        d->sent++;
        if (!d->running) {
            dvbt2_demod_decode(d->rx, j);
            d->done++;
        }
        dvbt2_rx_set_waiting(d->rx, (int)(d->sent - d->done) - 1);
        pthread_cond_signal(&d->to_decoder);
        pthread_mutex_unlock(&d->mu);
        dvbt2_demod_take(d, 0);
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
    size_t i = 0;
    while (i < count) {
        size_t n;
        if (d->rec_n == 0 && !dvbt2_rxword_is_header(w[i])) {
            if (d->rec_full) {
                // Records follow each other without a gap, so words are missing in the one before: the
                // header of the next one is among its last words. Its frame ends with the symbol
                // missing from the sequence.
                int p = 1;
                d->rec_full = 0;
                d->st.resyncs++;
                while (p < DVBT2_RXWORD_RECORD && !dvbt2_rxword_is_header_strict(d->rec[p])) p++;
                if (p < DVBT2_RXWORD_RECORD) {
                    d->rec_n = DVBT2_RXWORD_RECORD - p;
                    memmove(d->rec, d->rec + p, sizeof d->rec[0] * (size_t)d->rec_n);
                    continue;
                }
            }
            d->st.stray_words++;
            i++;
            continue;
        }
        n = (size_t)(DVBT2_RXWORD_RECORD - d->rec_n);
        if (n > count - i) n = count - i;
        memcpy(&d->rec[d->rec_n], w + i, n * sizeof w[0]); // also the fast way out of DMA memory
        d->rec_n += (int)n;
        i += n;
        if (d->rec_n == DVBT2_RXWORD_RECORD) {
            d->rec_n = 0;
            d->rec_full = 1;
            dvbt2_demod_record(d);
        }
    }
    dvbt2_demod_take(d, 0);
    return dvbt2_demod_drain(d, ts, cap);
}

#ifdef __cplusplus
}
#endif

#endif // DVBT2_DEMOD_H
