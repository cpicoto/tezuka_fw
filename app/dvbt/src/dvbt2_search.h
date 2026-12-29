// ============================================================================
// DVB-T2 receive: the search for a signal, and when the FPGA core must restart
// ============================================================================
// The front end (fpga/dvbt/docs/t2_rx_front_end.md) finds the symbol timing and
// the fraction of a carrier of frequency offset. Software has to find the whole
// carriers of offset (T2_CFG icfo) and the guard interval (gi_sel), and has to
// restart the core when its FFT is out of step. The decisions are here, without
// registers or clocks of their own, so that the receive daemon and the bench
// (fpga/dvbt/sim/tb_t2_rx_lock.cpp) run the same ones.
//
// Offset. A wrong offset shows as L1 that does not decode, once per T2 frame
// (about 64 ms). Three such frames end a try: the one in the DMA ring and the
// one the change fell into say nothing about the new value. Time alone only
// decides when no frame comes at all. The search starts from the last offset
// that gave good frames, or from the one the daemon knows of this transmitter: the values up to
// max from 0 are tried and, if the start is further off than that, those up to max from there. In
// the narrower channels a usual crystal can be further off, so every third round is a wide one
// (t2_search_max()).
//
// The DMA ring can hold more than those frames when the reader is late. A try therefore begins to
// count when the data is surely newer than the change: t2_search_block() is told of every block.
// Frames before that need no decoding (t2_search_old()), and two failed ones after it are enough.
//
// On noise the P1 detector finds frames too, and their L1 fails. So a try starts afresh when the guard interval
// locks. Without that, those failures and the ones still in the ring used up the first try, the one of the right
// offset, 0.1 s after the signal came, and it took all the other offsets (7 s) to come back to it.
// And a guard interval lock on noise that came and went between two polls leaves the FFT out of step (below),
// so that the right offset cannot decode. So the offset the search starts on gets a second try after a restart of
// the core (T2_SEARCH_AGAIN) before any other has its turn.
//
// An L1 that decodes soon after a change may still be of the offset before it: the frame was on
// its way. Such a lock is in doubt until T2_SURE_N more L1 have decoded; if one fails before that,
// the offset before the change was the right one. Taking the new one instead was a fault that could
// go on for ever: the wrong offset was also kept as the last good one, and the next search, which
// started there, missed by one again (seen at 1265 MHz, where the offset is not 0).
//
// Half a carrier. The FPGA takes out the fraction of a carrier and says which: -0.5 to 0.5 at each new lock,
// and it follows it from there. With an offset near half a carrier, 1.47 say, noise decides at every lock
// whether that is 0.47 on top of 1 or -0.53 on top of 2. A restart of the core could so turn a right offset
// into one that is wrong by one, and the search took 2 to 5 s to find that. The sum of both does not change:
// t2_search_total() keeps the one of the last good frames, and t2_search_side() after a lock puts the whole
// carriers right for the fraction the FPGA has now.
//
// FFT out of step (issue 62). In T2 mode the FFT window is behind the symbol
// counter, and the core drops its guard interval lock at a point where 13
// samples of a window have gone to the FFT already. The FFT counts samples and
// is not reset by the loss of lock: from then on each of its frames starts 13
// samples early, 13 more after the next loss. The signal still decodes, at a
// MER of 15 to 16 dB at most (13 dB after two losses, 11 dB after three), and
// in the end not at all. Only enable = 0 clears it.
// ============================================================================

#ifndef DVBT2_SEARCH_H
#define DVBT2_SEARCH_H

#include <math.h>
#include <stdint.h>

// Times in seconds for a sample rate of 6.857 MHz; three times as long with the 3x decimator
#define T2_GI_TRY_S   0.2     // guard interval correlator not locked this long: next guard interval
#define T2_L1_TRY_S   1.2     // locked but no L1, not even a failed one, this long: next frequency offset
#define T2_L1_TRY_N   3       // frames whose L1 failed: next frequency offset
#define T2_L1_TRY_NEW 2       // the same when t2_search_block() tells which frames are new
#define T2_SURE_N     3       // L1 decoded after the first one: the offset is the right one
#define T2_ALIGN_MER  18.0f   // dB; an FFT out of step cannot reach this
#define T2_ALIGN_DROP 3.0f    // dB; a fall of the MER to below T2_ALIGN_MER by this much is suspicious
#define T2_ALIGN_OWN  0.75    // s; frames broken this soon after a restart are the restart's doing
#define T2_ALIGN_SEE  0.4     // s; after a broken frame: until the MER is that of the frames after it
#define T2_ALIGN_SURE 1.5     // s; not one frame with a MER of T2_ALIGN_MER this long after the broken one: restart
#define T2_ALIGN_MAX  32.0    // s; longest wait between restarts for a low MER; twice this without one: short again

typedef struct {
    int good;           // offset that gave good frames last
    int base, step;     // the search goes base, base + 1, base - 1, base + 2, ...
    int icfo;           // the offset being tried: to be written to T2_CFG
    uint32_t fail0;     // L1 failures before this try
    double t0;          // start of this try
    int prev, changed;  // the offset before the last change, and whether there was one
    int doubt;          // locked, but perhaps with a frame of the offset before
    uint32_t ok0, bad0; // L1 decoded and failed at the lock in doubt
    int ring;           // blocks the DMA ring holds, 0 = t2_search_block() is not used
    int old_blocks;     // blocks to come that may be older than the last change
    int rounds;         // times that all offsets were tried since the start
    int gi_was;         // guard interval lock at the last poll
    int again;          // the first offset has had its second try
    double total;       // carriers of offset with the fraction, of the last good frames
    int total_ok;       // there is one
} t2_search_t;

// ICFO: write icfo. GI: next guard interval, and write icfo. AGAIN: restart the core as it is
enum { T2_SEARCH_STAY = 0, T2_SEARCH_ICFO = 1, T2_SEARCH_GI = 2, T2_SEARCH_AGAIN = 3 };

// A new try of the present offset
static inline void t2_search_try(t2_search_t* s, uint32_t l1_fail, double now) { s->fail0 = l1_fail; s->t0 = now; }

// The offset was changed
static inline void t2_search_step_(t2_search_t* s, int icfo) {
    s->prev = s->icfo;
    s->changed = 1;
    s->icfo = icfo;
    s->old_blocks = s->ring > 0 ? s->ring + 1 : 0;
}

// A block came from the DMA. waited: the ring was empty before it, so the next one is new throughout
static inline void t2_search_block(t2_search_t* s, int waited) {
    if (s->old_blocks <= 0) return;
    if (waited && s->old_blocks > 2) s->old_blocks = 2;
    s->old_blocks--;
}

// 1 = the block that has just come may hold words from before the last change
static inline int t2_search_old(const t2_search_t* s) { return s->old_blocks > 0; }

// The search starts over, at the last good offset. Write s->icfo.
static inline void t2_search_start(t2_search_t* s, uint32_t l1_fail, double now) {
    s->base = s->doubt ? s->prev : s->good;
    s->doubt = s->changed = 0;
    if (s->icfo != s->base) t2_search_step_(s, s->base);
    s->step = 0;
    s->rounds = s->gi_was = s->again = 0;
    t2_search_try(s, l1_fail, now);
}

// How far this round goes: max, or wide in the second round and every third one after it. Not every
// second one: if two guard intervals lock, one of them would then never get a wide round.
static inline int t2_search_max(const t2_search_t* s, int max, int wide) {
    return (s->rounds % 3 == 1 && wide > max) ? wide : max;
}

// While there is no L1: what to do next. gi_locked: the core's guard interval lock. l1_fail: the
// count of dvbt2_demod_status_t. max: whole carriers searched either way. slow: 3 with the 3x
// decimator, else 1.
static inline int t2_search_poll(t2_search_t* s, int gi_locked, uint32_t l1_fail, int max, double slow, double now) {
    const int far = s->base < -max || s->base > max;    // then also up to max from there
    int last;
    if (!gi_locked) {
        s->gi_was = 0;
        if (now - s->t0 < T2_GI_TRY_S * slow) return T2_SEARCH_STAY;
        s->again = 0;
        t2_search_try(s, l1_fail, now);
        return T2_SEARCH_GI;
    }
    if (!s->gi_was) {
        s->gi_was = 1;
        s->old_blocks = s->ring > 0 ? s->ring + 1 : 0;
        t2_search_try(s, l1_fail, now);
    }
    if (s->old_blocks > 0) s->fail0 = l1_fail;
    if (l1_fail - s->fail0 < (uint32_t)(s->ring > 0 ? T2_L1_TRY_NEW : T2_L1_TRY_N) && now - s->t0 < T2_L1_TRY_S * slow) return T2_SEARCH_STAY;
    t2_search_try(s, l1_fail, now);
    if (s->step == 0 && !s->again) {
        s->again = 1;
        s->old_blocks = s->ring > 0 ? s->ring + 1 : 0;
        return T2_SEARCH_AGAIN;
    }
    last = 2 * (max + (s->base < 0 ? -s->base : s->base));
    while (++s->step <= last) {
        const int v = s->base + ((s->step & 1) ? (s->step + 1) / 2 : -(s->step / 2));
        if ((v < -max || v > max) && (!far || v < s->base - max || v > s->base + max)) continue;
        t2_search_step_(s, v);
        return T2_SEARCH_ICFO;
    }
    s->step = 0;        // all tried
    s->rounds++;
    s->gi_was = s->again = 0;
    t2_search_step_(s, s->base);
    return T2_SEARCH_GI;
}

// L1 has decoded and there is a mode now. Call it before the next t2_search_try().
static inline void t2_search_locked(t2_search_t* s, uint32_t l1_ok, uint32_t l1_fail) {
    s->doubt = s->changed && (s->old_blocks > 0 || l1_fail - s->fail0 < T2_L1_TRY_N);
    s->changed = 0;
    s->ok0 = l1_ok;
    s->bad0 = l1_fail;
}

// While locked: 1 = the lock was of the offset before the change. Write s->icfo, which is that one again.
static inline int t2_search_confirm(t2_search_t* s, uint32_t l1_ok, uint32_t l1_fail) {
    if (!s->doubt) return 0;
    if (l1_fail != s->bad0) {
        t2_search_step_(s, s->prev);
        s->good = s->icfo;      // its L1 decoded
        s->doubt = s->changed = 0;
        return 1;
    }
    if (s->old_blocks > 0) s->ok0 = l1_ok;
    if (l1_ok - s->ok0 >= T2_SURE_N) s->doubt = 0;
    return 0;
}

// A frame with every block decoded
static inline void t2_search_good(t2_search_t* s) { if (!s->doubt) s->good = s->icfo; }

// Another transmitter, or the LO was moved: what is known of the offset with its fraction. known = 0: nothing
static inline void t2_search_expect(t2_search_t* s, int known, double total) { s->total = total; s->total_ok = known; }

// Good frames for a while on this lock: icfo is right, and frac is the FPGA's fraction. 0 = that does not
// go together (the FPGA has locked anew meanwhile): t2_search_side() has to see to it
static inline int t2_search_total(t2_search_t* s, double frac) {
    const double total = (double)s->icfo + frac;
    if (s->doubt || (s->total_ok && s->step == 0 && fabs(total - s->total) > 0.7)) return 0;
    s->total = total;
    s->total_ok = 1;
    s->base = s->icfo;
    s->step = 0;
    return 1;
}

// The guard interval is locked. 1 = the FPGA took the fraction from the other side: write icfo.
// Only while the offset is the one of the last good frames: the search has its own way.
static inline int t2_search_side(t2_search_t* s, double frac) {
    const double d = s->total - (double)s->icfo - frac;
    if (!s->total_ok || s->step != 0 || s->doubt || fabs(d) <= 0.7 || fabs(d) >= 1.5) return 0;
    s->icfo += d > 0 ? 1 : -1;
    s->good = s->base = s->icfo;
    s->changed = 0;     // the frames on their way are of the same offset
    s->old_blocks = s->ring > 0 ? s->ring + 1 : 0;
    return 1;
}

typedef struct {
    int gi_was;         // guard interval lock at the last poll
    uint32_t broken;    // frames_broken at the last poll
    int wanted;         // a frame broke, or the MER fell: the lock may have been lost and found between two polls
    double t_broke;     // when that was
    float mer;          // last MER above T2_ALIGN_MER, 0 = none since the last suspicion
    double t0;          // last restart
    double t_mer, gap;  // last restart for a low MER, and the least time to the next one
} t2_align_t;

// The core was restarted (by any of the reasons there are)
static inline void t2_align_restarted(t2_align_t* a, double now) { a->gi_was = 0; a->wanted = 0; a->t0 = now; }

// 1 = restart the core now. frames_broken and mer_db as in dvbt2_demod_status_t; decoding: its
// `locked`, without which those two say nothing.
static inline int t2_align_poll(t2_align_t* a, int gi_locked, int decoding, uint32_t frames_broken, float mer_db, double now) {
    const int lost = a->gi_was && !gi_locked;
    int broke = frames_broken != a->broken;
    a->gi_was = gi_locked;
    a->broken = frames_broken;
    if (lost) return 1;
    if (!decoding) { a->wanted = 0; a->mer = 0; return 0; }
    // a gap between two frames breaks none, but the MER tells
    if (mer_db >= T2_ALIGN_MER) a->mer = mer_db;
    else if (a->mer > 0 && a->mer - mer_db >= T2_ALIGN_DROP) { broke = 1; a->mer = 0; }
    // Frames break for other reasons too (words lost on the way to the decoder), so only with a MER
    // that an FFT out of step would give, and less and less often: a weak or fading signal looks the
    // same, and each restart costs it a frame or two. One frame above T2_ALIGN_MER shows that the FFT is
    // in step: a signal of 15 to 21 dB is not restarted for the frames that happen to be below.
    if (broke && !a->wanted && now - a->t0 > T2_ALIGN_OWN) { a->wanted = 1; a->t_broke = now; }
    if (!a->wanted || now - a->t_broke < T2_ALIGN_SEE) return 0;
    if (mer_db >= T2_ALIGN_MER) { a->wanted = 0; return 0; }
    if (now - a->t_broke < T2_ALIGN_SURE) return 0;
    if (now - a->t_mer >= 2 * T2_ALIGN_MAX) a->gap = 0;
    if (now - a->t_mer < a->gap) return 0;
    a->gap = a->gap <= 0 ? 1.0 : a->gap * 2.0 > T2_ALIGN_MAX ? T2_ALIGN_MAX : a->gap * 2.0;
    a->t_mer = now;
    return 1;
}

// The guard intervals of the channels received last. The search tries one guard interval after the other, 0.2 s
// each (0.6 s with the 3x decimator), so on a channel received before it begins with the one that worked there.
#define T2_GI_MEM_N 8
typedef struct { struct { long long hz; double bw; int gi; } e[T2_GI_MEM_N]; int n; } t2_gi_mem_t;   // the newest first

static inline int t2_gi_mem_find_(const t2_gi_mem_t* m, long long hz, double bw) {
    for (int i = 0; i < m->n; ++i) {
        const double tol = m->e[i].bw * 0.25e6 < 1e5 ? m->e[i].bw * 0.25e6 : 1e5, d = (double)(hz - m->e[i].hz);
        if (d <= tol && d >= -tol && bw < m->e[i].bw * 1.01 && bw > m->e[i].bw * 0.99) return i;
    }
    return -1;
}

// Frames are received on this channel. 1 = that is new
static inline int t2_gi_mem_note(t2_gi_mem_t* m, long long hz, double bw, int gi) {
    int i = t2_gi_mem_find_(m, hz, bw);
    if (hz <= 0 || bw <= 0) return 0;
    if (i == 0 && m->e[0].gi == gi) return 0;
    if (i < 0) i = m->n < T2_GI_MEM_N ? m->n++ : T2_GI_MEM_N - 1;
    for (; i > 0; --i) m->e[i] = m->e[i - 1];
    m->e[0].hz = hz; m->e[0].bw = bw; m->e[0].gi = gi & 3;
    return 1;
}

// The guard interval to begin with, -1 = channel not known
static inline int t2_gi_mem_get(const t2_gi_mem_t* m, long long hz, double bw) {
    const int i = t2_gi_mem_find_(m, hz, bw);
    return i < 0 ? -1 : m->e[i].gi;
}

#endif // DVBT2_SEARCH_H
