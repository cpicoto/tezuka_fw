// The received program's sound for the AllStarLink node, on images with package/asl3-node.
//
//   dvbt_rx_daemon (here) --(UDP 127.0.0.1:15648)--> asl_dvbt_rx --(only if its gate is open)--> the node
//
// This side only says what is received: the sound of the first program, and the name the station gives itself
// in the signal (the service name in the SDT). Whether any of it goes to AllStarLink is decided by asl_dvbt_rx
// (package/asl3-node/src), which needs the name for that. So a name must never be older than the station it
// is sent with: it is forgotten at every sign that the signal is another one (lock lost, tables changed,
// packets missing, a jump in the sound's clock) and is used again only after a new SDT.
//
// A datagram: "ASLR", codec (AslRxCodec), flags (bit 0: the sound does not follow on the last datagram), two
// zero bytes, the name (64 bytes, zero padded, empty when it is not known), then 0 to 6 TS packets of the sound.
//
// Not taken: PID 0x645, the AllStar sound of a repeater, which would go back to where it came from.
#ifndef DVBT_ASL_RX_H
#define DVBT_ASL_RX_H

#include <stdint.h>
#include <string.h>
#include "dvbt_si.h"

#define ASL_RX_PORT      15648
#define ASL_RX_HDR       72
#define ASL_RX_NAME      64
#define ASL_RX_PKTS      6
#define ASL_RX_LINK_PID  0x645

typedef enum { ASL_RX_NONE = 0, ASL_RX_MPEG, ASL_RX_AAC, ASL_RX_LATM, ASL_RX_AC3 } AslRxCodec;

typedef struct { uint8_t b[SI_MAX_SECTION + 3]; int n, cc; } AslRxSec;

typedef struct {
    AslRxSec pat, pmt, sdt;
    int      sid, pmt_pid, pid, codec;           // -1: not known
    int      cc;                                 // of the sound, -1: none yet
    int64_t  pts;                                // 90 kHz, -1: none yet
    char     name[ASL_RX_NAME];
    int      fresh, n;                           // flag for the next datagram; packets in it
    uint8_t  out[ASL_RX_HDR + ASL_RX_PKTS * 188];
    void   (*send)(void* ctx, const uint8_t* d, int len);
    void*    ctx;
} AslRxTap;

static inline void asl_rx_init(AslRxTap* t, void (*send)(void*, const uint8_t*, int), void* ctx) {
    memset(t, 0, sizeof(*t));
    t->pat.cc = t->pmt.cc = t->sdt.cc = t->sid = t->pmt_pid = t->pid = t->cc = -1;
    t->pts = -1;
    t->fresh = 1;
    t->send = send;
    t->ctx = ctx;
}

static inline void asl_rx_flush(AslRxTap* t, int even_empty) {
    if (!t->n && !even_empty) return;
    memset(t->out, 0, ASL_RX_HDR);
    memcpy(t->out, "ASLR", 4);
    t->out[4] = (uint8_t)t->codec;
    t->out[5] = (uint8_t)t->fresh;
    memcpy(t->out + 8, t->name, strlen(t->name));
    t->send(t->ctx, t->out, ASL_RX_HDR + t->n * 188);
    t->n = t->fresh = 0;
}

// The signal may be another station's from here on
static inline void asl_rx_forget(AslRxTap* t) {
    asl_rx_flush(t, 0);
    t->name[0] = '\0';
    t->sdt.n = 0;                                // a section that began before does not count
    t->sdt.cc = -1;
    t->fresh = 1;
    t->pts = -1;
}

static inline void asl_rx_lost(AslRxTap* t) {
    if (t->sid < 0 && !t->name[0]) return;
    asl_rx_forget(t);
    asl_rx_init(t, t->send, t->ctx);
}

static inline void asl_rx_section(AslRxTap* t, AslRxSec* s, const uint8_t* b, int len) {
    if (s == &t->pat && b[0] == 0x00) {
        for (int i = 8; i + 4 <= len - 4; i += 4) {
            int sid = b[i] << 8 | b[i + 1], pid = (b[i + 2] & 0x1F) << 8 | b[i + 3];
            if (!sid) continue;
            if (sid != t->sid || pid != t->pmt_pid) {
                asl_rx_forget(t);
                t->sid = sid; t->pmt_pid = pid; t->pid = t->cc = t->pmt.cc = -1; t->codec = ASL_RX_NONE; t->pmt.n = 0;
            }
            break;
        }
        if (t->pid < 0) asl_rx_flush(t, 1);      // a signal without sound: say that there is one
    } else if (s == &t->pmt && b[0] == 0x02 && (b[3] << 8 | b[4]) == t->sid && len >= 16) {
        int pid = -1, codec = ASL_RX_NONE;
        for (int i = 12 + ((b[10] & 0x0F) << 8 | b[11]); i + 5 <= len - 4 && pid < 0;) {
            int type = b[i], p = (b[i + 1] & 0x1F) << 8 | b[i + 2], dl = (b[i + 3] & 0x0F) << 8 | b[i + 4], c = ASL_RX_NONE;
            if (type == 0x03 || type == 0x04) c = ASL_RX_MPEG;
            else if (type == 0x0F) c = ASL_RX_AAC;
            else if (type == 0x11) c = ASL_RX_LATM;
            else if (type == 0x81) c = ASL_RX_AC3;
            else if (type == 0x06)
                for (int k = i + 5; k + 2 <= i + 5 + dl && k + 2 <= len - 4; k += 2 + b[k + 1]) if (b[k] == 0x6A) c = ASL_RX_AC3;
            if (c && p != ASL_RX_LINK_PID) { pid = p; codec = c; }
            i += 5 + dl;
        }
        if (pid != t->pid || codec != t->codec) {
            asl_rx_forget(t);
            t->pid = pid; t->codec = codec; t->cc = -1;
        }
    } else if (s == &t->sdt && b[0] == 0x42) {
        for (int i = 11; i + 5 <= len - 4;) {
            int sid = b[i] << 8 | b[i + 1], end = i + 5 + ((b[i + 3] & 0x0F) << 8 | b[i + 4]);
            if (end > len - 4) return;
            if (sid == t->sid)
                for (int k = i + 5; k + 2 <= end && k + 2 + b[k + 1] <= end; k += 2 + b[k + 1]) {
                    if (b[k] != 0x48 || b[k + 1] < 3 || 5 + b[k + 3] > 2 + b[k + 1]) continue;
                    const uint8_t* p = b + k + 4 + b[k + 3];         // length of the name, then the name
                    int l = p[0], o = 0;
                    if (p + 1 + l > b + k + 2 + b[k + 1]) return;
                    char nm[ASL_RX_NAME];
                    for (int m = 1; m <= l && o < ASL_RX_NAME - 1; m++) {
                        if (m == 1 && p[m] == 0x10) { m += 2; continue; }  // which character table: not text
                        if (p[m] >= 0x20 && p[m] <= 0x7E && p[m] != '"' && p[m] != '\\') nm[o++] = (char)p[m];
                    }
                    while (o && nm[o - 1] == ' ') o--;
                    nm[o] = '\0';
                    if (strcmp(nm, t->name) != 0) { asl_rx_flush(t, 0); strcpy(t->name, nm); }
                    return;
                }
            i = end;
        }
    }
}

// Collects sections from the packets of one table PID; only those with a right checksum count
static inline void asl_rx_table(AslRxTap* t, AslRxSec* s, const uint8_t* pkt) {
    int o = 4 + ((pkt[3] & 0x20) ? 1 + pkt[4] : 0), cc = pkt[3] & 15;
    if (!(pkt[3] & 0x10) || o >= 188) return;
    if (s->cc >= 0 && cc == s->cc) return;                             // sent twice
    if (s->cc >= 0 && cc != ((s->cc + 1) & 15)) s->n = 0;
    s->cc = cc;
    int start = -1;
    if (pkt[1] & 0x40) {
        start = o + 1 + pkt[o];
        o++;
        if (start > 188) { s->n = 0; return; }
    } else if (!s->n) return;                                          // in the middle of one
    for (int part = 0; part < 2; part++) {
        if (part == 0 && start >= 0 && !s->n) continue;                // nothing to finish
        if (part == 1) {
            if (start < 0) return;
            s->n = 0; o = start;
        }
        int end = part == 0 && start >= 0 ? start : 188;
        while (o < end) {
            if (!s->n && pkt[o] == 0xFF) return;                       // stuffing
            int room = (int)sizeof(s->b) - s->n, c = end - o < room ? end - o : room;
            memcpy(s->b + s->n, pkt + o, (size_t)c);
            int before = s->n, len;
            s->n += c;
            if (s->n < 3) break;
            len = 3 + ((s->b[1] & 0x0F) << 8 | s->b[2]);
            if (len > SI_MAX_SECTION || len < 12) { s->n = 0; return; }
            if (s->n < len) break;
            o += len - before;
            s->n = 0;
            if ((s->b[5] & 1) && si_crc32(s->b, (size_t)len) == 0) asl_rx_section(t, s, s->b, len);
        }
    }
}

// One received TS packet
static inline void asl_rx_push(AslRxTap* t, const uint8_t* pkt) {
    if (pkt[0] != 0x47 || (pkt[1] & 0x80)) return;
    int pid = (pkt[1] & 0x1F) << 8 | pkt[2];
    if (pid == 0) { asl_rx_table(t, &t->pat, pkt); return; }
    if (pid == 0x11) { asl_rx_table(t, &t->sdt, pkt); return; }
    if (pid == t->pmt_pid) { asl_rx_table(t, &t->pmt, pkt); return; }
    if (pid != t->pid || !(pkt[3] & 0x10)) return;
    int cc = pkt[3] & 15, o = 4 + ((pkt[3] & 0x20) ? 1 + pkt[4] : 0);
    if (cc == t->cc) return;                                           // sent twice
    if (t->cc >= 0 && cc != ((t->cc + 1) & 15)) asl_rx_forget(t);
    t->cc = cc;
    if (pkt[1] & 0x40) {
        asl_rx_flush(t, 0);
        const uint8_t* p = pkt + o;
        if (o + 14 <= 188 && !p[0] && !p[1] && p[2] == 1 && (p[7] & 0x80)) {
            int64_t pts = (int64_t)(p[9] >> 1 & 7) << 30 | (int64_t)p[10] << 22 | (int64_t)(p[11] >> 1) << 15 | p[12] << 7 | p[13] >> 1;
            int64_t d = (pts - t->pts) & 0x1FFFFFFFFLL;
            if (t->pts >= 0 && d > 2 * 90000) asl_rx_forget(t);        // also when it goes back
            t->pts = pts;
        }
    }
    memcpy(t->out + ASL_RX_HDR + t->n * 188, pkt, 188);
    if (++t->n == ASL_RX_PKTS) asl_rx_flush(t, 0);
}

#endif
