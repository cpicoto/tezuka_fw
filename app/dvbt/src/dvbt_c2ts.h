// dvbt_c2ts.h - Codec 2 voice as an MPEG transport stream (doc/dvbt_codec2_voice.md has the format)
//
// For the narrow channels, which are too slow for MPEG or AAC sound. One "unit" of 170 bytes fills one TS
// packet: 4 bytes TS header, 14 bytes PES header with a PTS, 14 bytes unit header, up to 156 bytes of codec
// frames. So a lost packet costs the frames in it and nothing else, and there are no stuffing bytes.
// The codec itself is not used here: this packs what codec2_encode() returns, and is checked without the library.
#ifndef DVBT_C2TS_H
#define DVBT_C2TS_H

#include <ctype.h>
#include <stdint.h>
#include <string.h>

#include "dvbt_si.h"

#define C2_FOURCC     "WC2A"                 // registration descriptor in the PMT, stream_type 0x06
#define C2_UNIT       170
#define C2_UNIT_HDR   14
#define C2_UNIT_DATA  (C2_UNIT - C2_UNIT_HDR)
#define C2_PID_PMT    0x1000
#define C2_PID_ES     0x0101
#define C2_PID_PCR    0x0102

enum { C2_TALK = 1, C2_LAST = 2, C2_TEST = 4 };      // flags of a unit

// number: byte 1 of a unit, which is the CODEC2_MODE_* of the library
typedef struct { const char* name; int number, bits, samples, frames; } C2Mode;   // frames: most in one unit

static inline const C2Mode* c2_mode(const char* name) {
    static const C2Mode m[] = {
        {"3200", 0, 64, 160, 19}, {"2400", 1, 48, 160, 26}, {"1600", 2, 64, 320, 19}, {"1400", 3, 56, 320, 22},
        {"1300", 4, 52, 320, 24}, {"1200", 5, 48, 320, 26}, {"700C", 8, 28, 320, 44}};
    for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) if (!strcmp(m[i].name, name)) return &m[i];
    return NULL;
}

// Callsign as a number to base 40, the first character worth the least. 0: none, or it cannot be written so
// (longer than 9 characters, or another character in it). An ending "_TEST" is a flag and not part of it.
static inline uint64_t c2_call(const char* s, int* test) {
    static const char set[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.";
    size_t n = strlen(s);
    uint64_t v = 0;
    *test = n > 5 && !strcmp(s + n - 5, "_TEST");
    if (*test) n -= 5;
    if (n > 9) return 0;
    while (n--) {
        const char* p = s[n] ? strchr(set, toupper((unsigned char)s[n])) : NULL;
        if (!p) return 0;
        v = v * 40 + (uint64_t)(p - set);
    }
    return v;
}

typedef void (*C2Out)(void* arg, const uint8_t pkt[188]);

typedef struct {
    const C2Mode* mode;
    uint64_t call;
    int      test;
    C2Out    out;
    void*    arg;
    int      n;                              // frames in the unit being filled
    uint32_t first, next;                    // their numbers
    uint8_t  data[C2_UNIT_DATA];
    uint64_t pts0;                           // of frame 0, 90 kHz
    uint8_t  cc_es, cc_pat, cc_pmt;
} C2Ts;

static inline void c2_init(C2Ts* c, C2Out out, void* arg) { memset(c, 0, sizeof(*c)); c->out = out; c->arg = arg; }

static inline uint32_t c2_frame_90k(const C2Mode* m) { return (uint32_t)(m->samples * 90000 / 8000); }

// A unit leaves when its last frame is complete: its first frame is to be heard that long after it was spoken,
// and 0.8 s more for the way through the multiplexer, which takes up to 0.4 s of it in the narrow channels.
static inline uint32_t c2_lead_90k(const C2Mode* m) { return (uint32_t)m->frames * c2_frame_90k(m) + 72000; }

// The key goes down. t90: the time of the first sample on the clock of c2_pcr()
static inline void c2_begin(C2Ts* c, const C2Mode* m, const char* callsign, uint64_t t90) {
    c->mode = m;
    c->call = c2_call(callsign, &c->test);
    c->n = 0; c->first = c->next = 0;
    c->pts0 = t90 + c2_lead_90k(m);
}

static inline void c2_emit(C2Ts* c, int flags) {
    uint8_t p[188];
    memset(p, 0, sizeof(p));
    uint8_t *h = p + 4, *u = p + 18;
    uint64_t t = (c->pts0 + (uint64_t)c->first * c2_frame_90k(c->mode)) & 0x1FFFFFFFFULL;
    p[0] = 0x47; p[1] = 0x40 | (C2_PID_ES >> 8); p[2] = C2_PID_ES & 0xFF; p[3] = (uint8_t)(0x10 | (c->cc_es++ & 15));
    h[2] = 1; h[3] = 0xBD;                                          // private_stream_1
    h[5] = C2_UNIT + 8; h[6] = 0x84; h[7] = 0x80; h[8] = 5;         // aligned, PTS only
    h[9] = (uint8_t)(0x21 | ((t >> 29) & 0x0E));
    si_put16(h + 10, (unsigned)(((t >> 14) & 0xFFFE) | 1));
    si_put16(h + 12, (unsigned)(((t << 1) & 0xFFFE) | 1));
    u[0] = (uint8_t)(0x10 | flags | (c->test ? C2_TEST : 0));       // version 1
    u[1] = (uint8_t)c->mode->number;
    u[2] = (uint8_t)c->n;
    si_put16(u + 4, c->first >> 16); si_put16(u + 6, c->first & 0xFFFF);
    for (int i = 0; i < 6; i++) u[8 + i] = (uint8_t)(c->call >> (40 - 8 * i));
    memcpy(u + C2_UNIT_HDR, c->data, C2_UNIT_DATA);
    c->out(c->arg, p);
    c->n = 0;
}

// One codec frame. A full unit waits for the frame after it, so that the last unit is known to be the last.
static inline void c2_frame(C2Ts* c, const uint8_t* bits) {
    if (c->n == c->mode->frames) c2_emit(c, C2_TALK);
    if (!c->n) { c->first = c->next; memset(c->data, 0, sizeof(c->data)); }
    for (int i = 0, o = c->n * c->mode->bits; i < c->mode->bits; i++, o++)
        if (bits[i >> 3] & (0x80 >> (i & 7))) c->data[o >> 3] |= (uint8_t)(0x80 >> (o & 7));
    c->n++; c->next++;
}

// The key goes up.
static inline void c2_end(C2Ts* c) { if (c->n) c2_emit(c, C2_TALK | C2_LAST); }

// ---- the rest of the stream: tables, and the clock in packets of its own (a unit leaves no room for it)

static inline void c2_tables(C2Ts* c) {
    uint8_t sec[256], pk[2][188];
    uint16_t sid = 1, pmt = C2_PID_PMT;
    SiEs es;
    memset(&es, 0, sizeof(es));
    es.stream_type = 0x06; es.pid = C2_PID_ES;
    es.desc_len = (uint16_t)si_desc_registration(es.desc, C2_FOURCC);
    size_t n = si_build_pat(sec, sizeof(sec), 1, 0, 0x10, 1, &sid, &pmt);
    if (si_section_to_ts(sec, n, 0, &c->cc_pat, pk, 2) == 1) c->out(c->arg, pk[0]);
    n = si_build_pmt(sec, sizeof(sec), sid, 0, C2_PID_PCR, &es, 1);
    if (si_section_to_ts(sec, n, C2_PID_PMT, &c->cc_pmt, pk, 2) == 1) c->out(c->arg, pk[0]);
}

static inline void c2_pcr(C2Ts* c, uint64_t t27) {
    uint8_t p[188];
    uint64_t b = (t27 / 300) & 0x1FFFFFFFFULL;
    unsigned x = (unsigned)(t27 % 300);
    memset(p, 0xFF, sizeof(p));
    p[0] = 0x47; p[1] = C2_PID_PCR >> 8; p[2] = C2_PID_PCR & 0xFF; p[3] = 0x20; p[4] = 183; p[5] = 0x10;
    p[6] = (uint8_t)(b >> 25); p[7] = (uint8_t)(b >> 17); p[8] = (uint8_t)(b >> 9); p[9] = (uint8_t)(b >> 1);
    p[10] = (uint8_t)((b << 7) | 0x7E | (x >> 8)); p[11] = (uint8_t)x;
    c->out(c->arg, p);
}

#endif // DVBT_C2TS_H
