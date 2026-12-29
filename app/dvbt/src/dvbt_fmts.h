/*
 * The transport stream of the FM ATV receiver: one program with MPEG-2 pictures and MP2 sound. The pictures come from
 * dvbt_m2v.h; the sound comes as the transport stream of an ffmpeg that only codes sound, and gets new packets and times.
 * Time runs with the pictures and the samples, so both stay together.
 */
#ifndef DVBT_FMTS_H
#define DVBT_FMTS_H
#include <stdint.h>
#include <string.h>
#include "dvbt_si.h"

#define FMTS_PMT    0x1000
#define FMTS_VIDEO  0x0100
#define FMTS_AUDIO  0x0101
#define FMTS_DELAY  18000                   /* PTS after PCR, 90 kHz: time for the coders */
#define FMTS_ABYTES 384                     /* MP2 frame: 1152 samples at 48 kHz, 128 kbit/s */
#define FMTS_APAD   902                     /* the 481 samples by which the MP2 filters are late, 90 kHz */

typedef struct {
    void   (*out)(void *arg, const uint8_t *pkt);
    void    *arg;
    uint64_t base, npic, naud;              /* 90 kHz; since base */
    unsigned tick;                          /* of a picture */
    uint8_t  cc[4];                         /* PAT, PMT/SDT, video, audio */
    uint8_t  ccs;
    uint8_t  es[FMTS_ABYTES * 4]; int esn;
} FmTs;

/* new coders: time goes on */
static void fmts_start(FmTs *t, int pal) {
    t->base += t->npic * t->tick; t->npic = t->naud = 0;
    t->tick = pal ? 3600 : 3003; t->esn = 0;
}

static void fmts_section(FmTs *t, int pid, uint8_t *cc, const uint8_t *sec, size_t n) {
    uint8_t p[188];
    memset(p, 0xFF, sizeof(p));
    p[0] = 0x47; p[1] = (uint8_t)(0x40 | pid >> 8); p[2] = (uint8_t)pid; p[3] = (uint8_t)(0x10 | (*cc)++ % 16); p[4] = 0;
    memcpy(p + 5, sec, n);
    t->out(t->arg, p);
}
static void fmts_tables(FmTs *t) {
    static const uint8_t pat[] = { 0x00, 0xB0, 0, 0, 1, 0xC1, 0, 0, 0, 1, 0xE0 | FMTS_PMT >> 8, FMTS_PMT & 255 };
    static const uint8_t pmt[] = { 0x02, 0xB0, 0, 0, 1, 0xC1, 0, 0, 0xE0 | FMTS_VIDEO >> 8, FMTS_VIDEO & 255, 0xF0, 0,
        0x02, 0xE0 | FMTS_VIDEO >> 8, FMTS_VIDEO & 255, 0xF0, 0, 0x03, 0xE0 | FMTS_AUDIO >> 8, FMTS_AUDIO & 255, 0xF0, 0 };
    static const uint8_t sdt[] = { 0x42, 0xF0, 0, 0, 1, 0xC1, 0, 0, 0, 1, 0xFF, 0, 1, 0xFC, 0x80, 14,
        0x48, 12, 1, 3, 'A', 'T', 'V', 6, 'F', 'M', ' ', 'A', 'T', 'V' };
    uint8_t b[64]; size_t n;
    memcpy(b, pat, sizeof(pat)); n = si_finish(b, sizeof(pat), 1, sizeof(b)); fmts_section(t, 0, &t->cc[0], b, n);
    memcpy(b, pmt, sizeof(pmt)); n = si_finish(b, sizeof(pmt), 1, sizeof(b)); fmts_section(t, FMTS_PMT, &t->cc[1], b, n);
    if (t->npic % 15 == 0) { memcpy(b, sdt, sizeof(sdt)); n = si_finish(b, sizeof(sdt), 1, sizeof(b)); fmts_section(t, SI_PID_SDT, &t->ccs, b, n); }
}

/* one PES; pcr < 0: without */
static void fmts_pes(FmTs *t, int pid, uint8_t *cc, uint8_t sid, uint64_t pts, int64_t pcr, const uint8_t *d, size_t n) {
    pts &= 0x1FFFFFFFFULL;
    const size_t len = n + 8;
    uint8_t h[14] = { 0, 0, 1, sid, 0, 0, 0x84, 0x80, 5, (uint8_t)(0x21 | (pts >> 29 & 14)), (uint8_t)(pts >> 22), (uint8_t)(pts >> 14 | 1),
                      (uint8_t)(pts >> 7), (uint8_t)(pts << 1 | 1) };
    if (sid < 0xE0) { h[4] = (uint8_t)(len >> 8); h[5] = (uint8_t)len; }    /* pictures: without a length */
    size_t hn = sizeof(h);
    for (int first = 1; hn + n > 0; first = 0) {
        uint8_t p[188];
        p[0] = 0x47; p[1] = (uint8_t)((first ? 0x40 : 0) | pid >> 8); p[2] = (uint8_t)pid;
        size_t af = first && pcr >= 0 ? 8 : 0;                             /* bytes of the adaptation field */
        const size_t left = hn + n;
        if (left < 184 - af) af = 184 - left;
        p[3] = (uint8_t)((af ? 0x30 : 0x10) | (*cc)++ % 16);
        if (af) {
            p[4] = (uint8_t)(af - 1);
            if (af > 1) { p[5] = 0; memset(p + 6, 0xFF, af - 2); }
            if (first && pcr >= 0) {
                const uint64_t c = (uint64_t)pcr & 0x1FFFFFFFFULL;
                p[5] = 0x50;                                               /* a decoder can begin here */
                p[6] = (uint8_t)(c >> 25); p[7] = (uint8_t)(c >> 17); p[8] = (uint8_t)(c >> 9); p[9] = (uint8_t)(c >> 1);
                p[10] = (uint8_t)(c << 7 | 0x7E); p[11] = 0;
            }
        }
        uint8_t *q = p + 4 + af; size_t room = 184 - af;
        if (hn) { memcpy(q, h, hn); q += hn; room -= hn; hn = 0; }
        memcpy(q, d, room); d += room; n -= room;
        t->out(t->arg, p);
    }
}
static void fmts_picture(FmTs *t, const uint8_t *d, size_t n) {
    const uint64_t at = t->base + t->npic * t->tick;
    if (t->npic % 3 == 0) fmts_tables(t);
    t->npic++;
    fmts_pes(t, FMTS_VIDEO, &t->cc[2], 0xE0, at + FMTS_DELAY, (int64_t)at, d, n);
}
/* a packet of the other transport stream: the sound out of it, in frames */
static void fmts_sound(FmTs *t, const uint8_t *p) {
    const int pid = (p[1] & 31) << 8 | p[2];
    if (p[0] != 0x47 || pid < 0x100 || pid >= 0x1000 || !(p[3] & 0x10)) return;
    int o = 4;
    if (p[3] & 0x20) o += 1 + p[4];
    if (p[1] & 0x40) {
        if (o + 9 > 188 || p[o] || p[o + 1] || p[o + 2] != 1) return;
        o += 9 + p[o + 8];
    }
    if (o >= 188) return;
    memcpy(t->es + t->esn, p + o, (size_t)(188 - o)); t->esn += 188 - o;
    while (t->esn >= FMTS_ABYTES) {
        int skip = 0;
        while (skip + 1 < t->esn && !(t->es[skip] == 0xFF && t->es[skip + 1] == 0xFD)) skip++;      /* MPEG-1 layer II */
        if (!skip) {
            fmts_pes(t, FMTS_AUDIO, &t->cc[3], 0xC0, t->base + FMTS_DELAY + t->naud++ * 2160 - FMTS_APAD, -1, t->es, FMTS_ABYTES);
            skip = FMTS_ABYTES;
        }
        t->esn -= skip; memmove(t->es, t->es + skip, (size_t)t->esn);
    }
}
#endif
