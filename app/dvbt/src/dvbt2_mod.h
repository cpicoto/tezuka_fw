// ============================================================================
// DVB-T2 modulator for the transmit daemon: 188-byte packets in, DMA words out
// ============================================================================
// The T2 counterpart of dvbt_tx_fec.h for the symbol mode of the FPGA transmit
// core (fpga/dvbt/docs/t2_symbol_mode.md). It joins
//
//   dvbt2_tx.h       transport stream bytes of one T2 frame -> its cells
//   dvbt2_frame.h    cells -> the 1705 carriers of each OFDM symbol, and P1
//   dvbt2_symword.h  carriers -> DMA words
//
//   dvbt2_mod_default_cfg()  a valid configuration from the few user settings
//   dvbt2_mod_ts_bps()       exact transport stream rate of a configuration
//   dvbt2_mod_open()
//   dvbt2_mod_feed_ts()      one packet in; returns 1 when that completed a
//                            T2 frame, whose words are then ready
//   dvbt2_mod_read()         take the words, in pieces of any size
//
// A T2 frame is built in one go when its last byte arrives: the output comes
// in bursts of one frame (dvbt2_mod_frame_words() words), and every word of a
// frame must be read before the packet that completes the next one is fed.
//
// Plain C99 (also valid C++). The daemon links dvbt2_tx.cpp and the T2
// library of app/zynqrx, which are C++.
// ============================================================================

#ifndef DVBT2_MOD_H
#define DVBT2_MOD_H

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "dvbt2_symword.h"
#include "dvbt2_tx.h"
#include "dvbt_narrow.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    dvbt2_tx_t* tx;
    const dvbt2_frame_t* f;
    int frame_bytes;        // transport stream bytes carried by one T2 frame
    uint32_t frame_words;   // DMA words of one T2 frame
    uint8_t* ts;            // frame_bytes + 188
    int ts_fill;
    dvbt2_cf* cells;
    uint32_t* words;        // one frame
    int* sym_cells;         // first cell of each OFDM symbol in `cells`
    int direct;             // 1 = the frames are built in `words` at once (dvbt2_tx_frame_words); no cells
    uint32_t rd, avail;     // read position and words left in `words`
    uint32_t p1[DVBT2_SYMWORD_P1_WORDS];
    uint64_t frames;        // T2 frames built
    uint64_t clipped;       // I or Q values that did not fit 16 bits (stays 0)
    uint64_t overruns;      // frames built while words of the one before were unread (caller's error)
} Dvbt2Mod;

// Sample rate of the T2 signal for a channel bandwidth in MHz: 8/7 x bandwidth, except the
// 1.7 MHz channel, whose elementary period is 71/131 us (EN 302 755 table 65), not 8/7 x 1.7
static inline double dvbt2_mod_fs_hz(double bw_mhz) {
    if (bw_mhz > 1.65 && bw_mhz < 1.75) return 131.0e6 / 71.0;
    return dvbt_bw_exact_mhz(bw_mhz) * (8.0e6 / 7.0);
}

// A configuration for one PLP that fills the frame. `mod` 0..3 = QPSK, 16-QAM, 64-QAM, 256-QAM;
// `cod` 0..7 = 1/2, 3/5, 2/3, 3/4, 4/5, 5/6, 1/3, 2/5 (the last two make it a T2-Lite signal); `gi` 0..3 = 1/32, 1/16, 1/8, 1/4. `pp` 0 picks the
// pilot pattern for the guard interval (PP4, PP4, PP2, PP1), else 1..7. `frame_ms` is the frame
// duration aimed at for bandwidth `bw_mhz` (0 = 64 ms); the number of data symbols is rounded to
// an even number and kept within 16..1000 and the 250 ms the standard allows (narrow channels: dvbt_narrow_t2_limit_s).
// Returns 0, or -1 when the mode is not supported, -2 when nothing fits.
static inline int dvbt2_mod_default_cfg(dvbt2_cfg_t* c, int mod, int cod, int gi, int pp, double bw_mhz, double frame_ms) {
    static const int def_pp[4] = {4, 4, 2, 1};
    memset(c, 0, sizeof *c);
    if (mod < 0 || mod > 3 || cod < 0 || cod > 7 || gi < 0 || gi > 3 || bw_mhz <= 0.0) return -1;
    c->plp_mod = mod;
    c->plp_cod = cod;
    c->lite = cod > 5;
    if (c->lite) c->t2_version = 2;
    c->gi = gi;
    c->pp = pp ? pp : def_pp[gi];
    c->num_t2_frames = 2;
    c->network_id = 0x3085;
    c->t2_system_id = 0x8001;
    c->plp_group_id = 1;
    {
        double fs = dvbt2_mod_fs_hz(bw_mhz), sym_s = (double)(DVBT2_FFT + (DVBT2_FFT >> (5 - gi))) / fs;
        double want = (frame_ms > 0.0 ? frame_ms : 64.0) * 1e-3 * dvbt_narrow_t2_stretch(bw_mhz);
        double most = dvbt_narrow_t2_limit_s(bw_mhz) - (double)DVBT2_P1_LEN / fs;
        int n = (int)((want - (double)DVBT2_P1_LEN / fs) / sym_s + 0.5) - DVBT2_N_P2;
        int cap = (int)(most / sym_s) - DVBT2_N_P2;
        if (n > cap) n = cap;
        if (n > 1000) n = 1000;
        if (n < 16) n = 16;
        c->data_symbols = n & ~1;
    }
    c->fec_blocks = 1;
    c->fec_blocks = dvbt2_tx_max_fec_blocks(c);
    return c->fec_blocks >= 1 ? 0 : (c->fec_blocks == 0 ? -2 : -1);
}

// Time interleaving over the whole T2 frame, or off. It spreads a short burst of interference over all
// FEC blocks of the frame and does not change the delay, since a frame is built in one go anyway.
// The frame is made short enough for one interleaver block of 2^19 cells: EN 302 755 allows several
// blocks in a longer frame, but a TBS 5530 decodes nothing then (16 Dec 2026). T2-Lite has half of that.
static inline void dvbt2_mod_set_ti(dvbt2_cfg_t* c, int on) {
    static const int bits[4] = {2, 4, 6, 8};
    const int most = (1 << (c->lite ? 18 : 19)) / (16200 / bits[c->plp_mod & 3]);
    c->ti_blocks = on ? 1 : 0;
    if (!on) return;
    while (c->fec_blocks > most && c->data_symbols > 16) {
        const int n = (int)((long)c->data_symbols * most / c->fec_blocks) & ~1;
        c->data_symbols = n < c->data_symbols ? (n > 16 ? n : 16) : c->data_symbols - 2;
        c->fec_blocks = 1;
        c->fec_blocks = dvbt2_tx_max_fec_blocks(c);
    }
}

// Samples of one T2 frame at the 8/7 x bandwidth sample rate
static inline long dvbt2_mod_cfg_frame_samples(const dvbt2_cfg_t* c) {
    return (long)DVBT2_P1_LEN + (long)(DVBT2_N_P2 + c->data_symbols) * (long)(DVBT2_FFT + (DVBT2_FFT >> (5 - c->gi)));
}

// Transport stream bytes one T2 frame carries: fec_blocks x (K_bch - 80) / 8
static inline int dvbt2_mod_cfg_frame_bytes(const dvbt2_cfg_t* c) {
    static const int kbch[8] = {7032, 9552, 10632, 11712, 12432, 13152, 5232, 6312};
    if (c->plp_cod < 0 || c->plp_cod > 7) return 0;
    return c->fec_blocks * (kbch[c->plp_cod] - 80) / 8;
}

// Exact transport stream rate in bit/s: what the multiplexer has to deliver, no more, no less
static inline double dvbt2_mod_ts_bps(const dvbt2_cfg_t* c, double bw_mhz) {
    return (double)dvbt2_mod_cfg_frame_bytes(c) * 8.0 * dvbt2_mod_fs_hz(bw_mhz) / (double)dvbt2_mod_cfg_frame_samples(c);
}

static inline void dvbt2_mod_close(Dvbt2Mod* m) {
    if (m->tx) dvbt2_tx_close(m->tx);
    free(m->ts);
    free(m->cells);
    free(m->words);
    free(m->sym_cells);
    memset(m, 0, sizeof *m);
}

// 0, or the error of dvbt2_tx_open (-1 unsupported, -2 does not fit, -3 internal), -4 no memory
// dvbt2_mod_open_as() with 0 builds the frames by way of their cells, for comparison
static inline int dvbt2_mod_open_as(Dvbt2Mod* m, const dvbt2_cfg_t* cfg, int allow_direct) {
    int err = 0;
    memset(m, 0, sizeof *m);
    m->tx = dvbt2_tx_open(cfg, &err);
    if (!m->tx) return err ? err : -3;
    m->f = dvbt2_tx_layout(m->tx);
    m->frame_bytes = dvbt2_tx_frame_bytes(m->tx);
    m->frame_words = dvbt2_symword_frame_words(m->f->symbols);
    m->ts = (uint8_t*)malloc((size_t)m->frame_bytes + 188);
    m->words = (uint32_t*)malloc(sizeof(uint32_t) * (size_t)m->frame_words);
    if (!m->ts || !m->words || m->frame_bytes != dvbt2_mod_cfg_frame_bytes(cfg)) {
        int rc = (!m->ts || !m->words) ? -4 : -3;
        dvbt2_mod_close(m);
        return rc;
    }
    m->clipped += (uint64_t)dvbt2_symword_pack_p1(m->f->symbols, m->f->p1, m->p1);
    memcpy(m->words, m->p1, sizeof m->p1);
    m->direct = allow_direct && dvbt2_tx_words_open(m->tx, m->words + DVBT2_SYMWORD_P1_WORDS);
    if (!m->direct) {
        m->cells = (dvbt2_cf*)malloc(sizeof(dvbt2_cf) * (size_t)m->f->frame_cells);
        m->sym_cells = (int*)malloc(sizeof(int) * (size_t)m->f->symbols);
        if (!m->cells || !m->sym_cells) { dvbt2_mod_close(m); return -4; }
    }
    if (!m->direct) {
        // where each symbol's cells start: dvbt2_symbol_carriers says how many it takes
        dvbt2_cf car[DVBT2_K_TOTAL];
        int at = 0;
        memset(m->cells, 0, sizeof(dvbt2_cf) * (size_t)m->f->frame_cells);
        for (int l = 0; l < m->f->symbols; l++) {
            m->sym_cells[l] = at;
            at += dvbt2_symbol_carriers(m->f, l, m->cells + at, car);
        }
    }
    // both cores of the Zynq; on one core a frame takes most of its own duration in 16-QAM at 2 MHz
    dvbt2_tx_set_threads(m->tx, sysconf(_SC_NPROCESSORS_ONLN) > 1 ? 2 : 1);
    return 0;
}

static inline int dvbt2_mod_open(Dvbt2Mod* m, const dvbt2_cfg_t* cfg) { return dvbt2_mod_open_as(m, cfg, 1); }

static inline uint32_t dvbt2_mod_frame_words(const Dvbt2Mod* m) { return m->frame_words; }
static inline uint32_t dvbt2_mod_avail(const Dvbt2Mod* m) { return m->avail; }

// The words of one OFDM symbol; the symbols are independent
static inline void dvbt2_mod_symbol(void* ctx, int l, int thread) {
    Dvbt2Mod* m = (Dvbt2Mod*)ctx;
    dvbt2_cf car[DVBT2_K_TOTAL];
    int clip;
    (void)thread;
    (void)dvbt2_symbol_carriers(m->f, l, m->cells + m->sym_cells[l], car);
    clip = dvbt2_symword_pack_symbol(l, car, m->words + DVBT2_SYMWORD_P1_WORDS + (size_t)l * DVBT2_SYMWORD_SYM_WORDS);
    if (clip) __atomic_fetch_add(&m->clipped, (uint64_t)clip, __ATOMIC_RELAXED);
}

// One 188-byte packet. Returns 1 when it completed a T2 frame: dvbt2_mod_frame_words() words
// are then waiting in dvbt2_mod_read(). Returns 0 otherwise.
static inline int dvbt2_mod_feed_ts(Dvbt2Mod* m, const uint8_t pkt[188]) {
    memcpy(m->ts + m->ts_fill, pkt, 188);
    m->ts_fill += 188;
    if (m->ts_fill < m->frame_bytes) return 0;
    if (m->avail) m->overruns++;
    if (m->direct) dvbt2_tx_frame_words(m->tx, m->ts, m->words + DVBT2_SYMWORD_P1_WORDS);
    else dvbt2_tx_frame(m->tx, m->ts, m->cells);
    m->ts_fill -= m->frame_bytes;
    memmove(m->ts, m->ts + m->frame_bytes, (size_t)m->ts_fill);
    if (!m->direct) dvbt2_tx_parallel(m->tx, m->f->symbols, dvbt2_mod_symbol, m);
    m->rd = 0;
    m->avail = m->frame_words;
    m->frames++;
    return 1;
}

// Up to `max` words of the frame that is waiting; returns the number copied (0 when none is left)
static inline uint32_t dvbt2_mod_read(Dvbt2Mod* m, uint32_t* out, uint32_t max) {
    uint32_t n = m->avail < max ? m->avail : max;
    memcpy(out, m->words + m->rd, sizeof(uint32_t) * (size_t)n);
    m->rd += n;
    m->avail -= n;
    return n;
}

// The next `n` words without a copy, or NULL when fewer are left. Valid until the next frame is built.
static inline const uint32_t* dvbt2_mod_take(Dvbt2Mod* m, uint32_t n) {
    const uint32_t* p = m->words + m->rd;
    if (m->avail < n) return NULL;
    m->rd += n;
    m->avail -= n;
    return p;
}

#ifdef __cplusplus
}
#endif

#endif // DVBT2_MOD_H
