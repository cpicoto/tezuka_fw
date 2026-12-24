// dvbt_aux.h - auxiliary input of the repeater multiplexer (see dvbt_mux.h, doc/dvbt_repeater_dev.md)
//
// The aux input is one MPEG-TS whose first video and first audio the multiplexer merges into service 1:
//   - endpoint: MPEG-TS over UDP (raw, 1..7 x 188 bytes per datagram) or RTP (RFC 2250 / 3551 payload
//     type 33, the 12-byte header plus CSRCs and extension are skipped), received on a listen port, with an
//     optional IPv4 multicast group to join;
//   - test card: a small pre-encoded TS (colour bars) looped while the endpoint sends nothing. Each loop
//     is shifted forward by the loop length on PCR, PTS and DTS, and continuity counters run on across the
//     loop point, so to the multiplexer it is one endless, continuous stream.
//
// Header-only; aux_card_* are also exercised by the host test (doc/dvbt_repeater_dev.md, "Host checks").
#ifndef DVBT_AUX_H
#define DVBT_AUX_H

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dvbt_codec.h"
#include "dvbt_mux.h"

#define AUX_CARD_MAX_BYTES (16 * 1024 * 1024)
#define AUX_CARD_USER   "/boot/dvbt/aux_testcard.ts"       // an operator's own card, if present
#define AUX_CARD_SYSTEM "/usr/share/dvbt/aux_testcard.ts"  // installed by package/dvbt
#define AUX_CARD_USER_HEVC   "/boot/dvbt/aux_testcard_hevc.ts"      // the same two as H.265
#define AUX_CARD_SYSTEM_HEVC "/usr/share/dvbt/aux_testcard_hevc.ts"
#define AUX_EP_IDLE_NS  1000000000LL                       // endpoint silent this long: test card

typedef struct {
    uint8_t* pkts;          // the file's packets without null packets
    int64_t* t27;           // each one's time from the loop start (27 MHz)
    int      n;
    int64_t  period27;      // loop length (27 MHz), a whole number of 90 kHz ticks
    double   kbps;          // average rate of the kept packets
    // playback
    int64_t  t0_ns;         // board time of loop 0, packet time 0
    int64_t  loop;
    int      idx;
    uint8_t  cc[8192];
    uint8_t  cc_seen[8192];
} AuxCard;

static inline void aux_card_free(AuxCard* c) {
    free(c->pkts); free(c->t27);
    memset(c, 0, sizeof(*c));
}

static inline void aux_card_rewind(AuxCard* c) { c->t0_ns = 0; c->loop = 0; c->idx = 0; }

// Load a TS file: packet times from its PCRs (linear between PCRs, extrapolated at the ends), loop length
// from its video PTS (last - first + one frame), else from its PCR rate. Returns 0 on success.
static inline int aux_card_load(AuxCard* c, const char* path) {
    aux_card_free(c);
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 188 * 8 || sz > AUX_CARD_MAX_BYTES) { fclose(f); return -2; }
    uint8_t* buf = (uint8_t*)malloc((size_t)sz);
    if (!buf) { fclose(f); return -3; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    int N = (int)(rd / 188);
    for (int i = 0; i < N; ++i) if (buf[188 * i] != 0x47) { free(buf); return -4; }
    // PCRs of the first PCR PID
    int pcr_pid = -1, np = 0;
    int* pi = (int*)malloc(sizeof(int) * (size_t)N);
    double* pv = (double*)malloc(sizeof(double) * (size_t)N);
    if (!pi || !pv) { free(buf); free(pi); free(pv); return -3; }
    for (int i = 0; i < N; ++i) {
        const uint8_t* p = buf + 188 * i;
        uint64_t pcr;
        if (!mux_pcr_get(p, &pcr)) continue;
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        if (pcr_pid < 0) pcr_pid = pid;
        if (pid != pcr_pid) continue;
        double v = (double)pcr;
        while (np > 0 && v < pv[np - 1]) v += MUX_PCR_WRAP;   // unwrap
        pi[np] = i; pv[np] = v; np++;
    }
    if (np < 2 || pi[np - 1] <= pi[0] || pv[np - 1] <= pv[0]) { free(buf); free(pi); free(pv); return -5; }
    double tick_per_pkt = (pv[np - 1] - pv[0]) / (double)(pi[np - 1] - pi[0]);
    // video PTS span
    uint64_t pmin = 0, pmax = 0, fd = 0;
    int have_pts = 0, vpid = -1;
    uint64_t prev = 0;
    for (int i = 0; i < N; ++i) {
        const uint8_t* p = buf + 188 * i;
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        int dts_off, off = mux_pes_ts_offsets(p, &dts_off);
        if (!off) continue;
        uint8_t sid = p[off - 9 + 3];
        if (sid < 0xE0 || sid > 0xEF) continue;
        if (vpid < 0) vpid = pid;
        if (pid != vpid) continue;
        uint64_t v = mux_pes_ts_get(&p[off]);
        if (!have_pts) { pmin = pmax = v; have_pts = 1; }
        else {
            if (v < pmin) pmin = v;
            if (v > pmax) pmax = v;
            uint64_t d = v > prev ? v - prev : prev - v;
            if (d > 0 && (fd == 0 || d < fd)) fd = d;
        }
        prev = v;
    }
    // per-packet times (27 MHz, unwrapped), the kept packets and their offsets from packet 0
    c->pkts = (uint8_t*)malloc((size_t)N * 188);
    c->t27 = (int64_t*)malloc(sizeof(int64_t) * (size_t)N);
    if (!c->pkts || !c->t27) { free(buf); free(pi); free(pv); aux_card_free(c); return -3; }
    double t_first = pv[0] - (double)pi[0] * tick_per_pkt;
    int seg = 0;
    for (int i = 0; i < N; ++i) {
        double t;
        if (i <= pi[0]) t = pv[0] - (double)(pi[0] - i) * tick_per_pkt;
        else if (i >= pi[np - 1]) t = pv[np - 1] + (double)(i - pi[np - 1]) * tick_per_pkt;
        else {
            while (seg + 1 < np && pi[seg + 1] < i) seg++;
            double a = pv[seg], b = pv[seg + 1];
            t = a + (b - a) * (double)(i - pi[seg]) / (double)(pi[seg + 1] - pi[seg]);
        }
        const uint8_t* p = buf + 188 * i;
        if ((((p[1] & 0x1F) << 8) | p[2]) == 0x1FFF) continue;
        memcpy(c->pkts + 188 * c->n, p, 188);
        c->t27[c->n] = (int64_t)llround(t - t_first);
        c->n++;
    }
    int64_t span_pcr = (int64_t)llround((double)N * tick_per_pkt);      // the whole file at its PCR rate
    int64_t period = (have_pts && fd > 0 && pmax > pmin) ? (int64_t)((pmax - pmin + fd) * 300) : span_pcr;
    int64_t last = c->n ? c->t27[c->n - 1] : 0;
    int64_t min_period = last + (int64_t)llround(tick_per_pkt);
    if (period < min_period) period = min_period;
    period = ((period + 299) / 300) * 300;                               // whole 90 kHz ticks
    c->period27 = period;
    c->kbps = (double)c->n * 1504.0 / ((double)period / 27e6) / 1000.0;
    free(buf); free(pi); free(pv);
    aux_card_rewind(c);
    memset(c->cc_seen, 0, sizeof(c->cc_seen));
    return c->n > 0 ? 0 : -6;
}

// Time of the next packet from the start of playback (27 MHz)
static inline int64_t aux_card_next_t27(const AuxCard* c) { return c->loop * c->period27 + c->t27[c->idx]; }

// Copy the next packet to p and step on. delay27: how much later than its time in the file it is sent
// (27 MHz); it goes into the PCR only, so that the PCR is right for the position it has on the air.
static inline void aux_card_take(AuxCard* c, uint8_t* p, int64_t delay27) {
    memcpy(p, c->pkts + 188 * c->idx, 188);
    uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
    int64_t shift27 = c->loop * c->period27;
    uint64_t pcr;
    if ((shift27 || delay27) && mux_pcr_get(p, &pcr))
        mux_pcr_set(p, (uint64_t)(((double)pcr + fmod((double)(shift27 + delay27), MUX_PCR_WRAP))) % (uint64_t)MUX_PCR_WRAP);
    if (shift27) {
        int dts_off, off = mux_pes_ts_offsets(p, &dts_off);
        if (off) {
            uint64_t sh = (uint64_t)(shift27 / 300) % (uint64_t)MUX_PTS_WRAP;
            mux_pes_ts_set(&p[off], (mux_pes_ts_get(&p[off]) + sh) % (uint64_t)MUX_PTS_WRAP);
            if (dts_off > 0) mux_pes_ts_set(&p[dts_off], (mux_pes_ts_get(&p[dts_off]) + sh) % (uint64_t)MUX_PTS_WRAP);
        }
    }
    // continuity counters run on across the loop point
    if (p[3] & 0x10) {
        if (!c->cc_seen[pid]) { c->cc_seen[pid] = 1; c->cc[pid] = p[3] & 0x0F; }
        p[3] = (uint8_t)((p[3] & 0xF0) | (c->cc[pid] & 0x0F));
        c->cc[pid] = (uint8_t)((c->cc[pid] + 1) & 0x0F);
    } else if (c->cc_seen[pid]) {
        p[3] = (uint8_t)((p[3] & 0xF0) | ((c->cc[pid] - 1) & 0x0F));
    }
    if (++c->idx >= c->n) { c->idx = 0; c->loop++; }
}

// One slot of a constant-rate output that carries nothing but the card: slot k leaves k * 1504 / bps
// seconds after the first. Returns 1 with the packet in p, or 0 when none is due (send a null packet).
static inline int aux_card_slot(AuxCard* c, int64_t k, int bps, uint8_t* p) {
    if (!c->n || c->period27 <= 0 || bps <= 0) return 0;
    int64_t slot27 = (int64_t)((double)k * 1504.0 * 27e6 / (double)bps);
    int64_t tt = aux_card_next_t27(c);
    if (tt > slot27) return 0;
    aux_card_take(c, p, slot27 - tt);
    return 1;
}

// The card fits an output of bps with 3 % to spare (the SDT the transmitter adds, and the peaks)
static inline int aux_card_fits(const AuxCard* c, int bps) { return c->n > 0 && c->kbps * 1000.0 <= 0.97 * (double)bps; }

// Load path, or when it does not fit bps the largest of its smaller versions that does: NAME_<rate>k.ts
// next to NAME.ts, as tools/make_testcards.py --muxrate names them. Returns 0 = c holds a card that fits,
// 1 = none fits (c holds the one asked for), < 0 = path cannot be loaded.
static inline int aux_card_load_fit(AuxCard* c, const char* path, int bps, char* used, size_t used_sz) {
    if (used_sz) snprintf(used, used_sz, "%s", path);
    int rc = aux_card_load(c, path);
    if (rc != 0) return rc;
    if (aux_card_fits(c, bps)) return 0;
    char dir[256], base[256];
    const char* sl = strrchr(path, '/');
    const char* dot = strrchr(path, '.');
    if (!sl || !dot || dot < sl || (size_t)(dot - path) >= sizeof(dir)) return 1;
    snprintf(dir, sizeof(dir), "%.*s", (int)(sl - path), path);
    snprintf(base, sizeof(base), "%.*s_", (int)(dot - sl - 1), sl + 1);
    for (long below = 1000000; below > 0;) {       // from the highest rate in the name down
        long best = 0;
        char best_name[256] = "";
        DIR* dh = opendir(dir[0] ? dir : "/");
        if (!dh) return 1;
        for (struct dirent* e; (e = readdir(dh));) {
            if (strncmp(e->d_name, base, strlen(base)) != 0) continue;
            char* end = NULL;
            long k = strtol(e->d_name + strlen(base), &end, 10);
            if (!end || strcmp(end, "k.ts") != 0 || k <= best || k >= below) continue;
            best = k;
            snprintf(best_name, sizeof(best_name), "%s", e->d_name);
        }
        closedir(dh);
        if (best <= 0) break;
        char full[520];
        snprintf(full, sizeof(full), "%s/%s", dir, best_name);
        if (aux_card_load(c, full) == 0 && aux_card_fits(c, bps)) {
            if (used_sz) snprintf(used, used_sz, "%s", full);
            return 0;
        }
        below = best;
    }
    return aux_card_load(c, path) == 0 ? 1 : -1;
}

// The aux card of a codec: the operator's own if there is one, else the installed one
static inline const char* aux_card_path(int hevc) {
    const char* user = hevc ? AUX_CARD_USER_HEVC : AUX_CARD_USER;
    FILE* f = fopen(user, "rb");
    if (!f) return hevc ? AUX_CARD_SYSTEM_HEVC : AUX_CARD_SYSTEM;
    fclose(f);
    return user;
}

// Video codec of a card, from the PAT and PMT in its first 128 KB (VC_UNKNOWN when there are none)
static inline int aux_card_codec(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return VC_UNKNOWN;
    CodecSniff cs;
    memset(&cs, 0, sizeof(cs));
    uint8_t p[188];
    int vc = VC_UNKNOWN;
    for (int i = 0; i < 700 && vc == VC_UNKNOWN && fread(p, 1, 188, f) == 188; ++i) {
        codec_sniff_pkt(&cs, p);
        vc = codec_sniff_primary(&cs, NULL, NULL);
    }
    fclose(f);
    return vc;
}

// NAME_<rate>k.ts is a smaller or larger version of NAME.ts (aux_card_load_fit() picks it): its rate, else 0
static inline long aux_card_version(const char* name) {
    const char* u = strrchr(name, '_');
    char* end = NULL;
    long k = u && u[1] >= '0' && u[1] <= '9' ? strtol(u + 1, &end, 10) : 0;
    return k > 0 && strcmp(end, "k.ts") == 0 ? k : 0;
}

static inline int aux_name_cmp(const void* a, const void* b) { return strcmp((const char*)a, (const char*)b); }

// The transmit cards in dir (test_*.ts, without their other versions) as a JSON array, sorted by name
static inline int aux_cards_json(const char* dir, char* out, size_t sz) {
    enum { MAXC = 32, NAMEL = 64 };
    char names[MAXC][NAMEL];
    int n = 0;
    DIR* dh = opendir(dir);
    for (struct dirent* e; dh && n < MAXC && (e = readdir(dh));) {
        size_t l = strlen(e->d_name);
        if (l < 9 || l >= NAMEL || strncmp(e->d_name, "test_", 5) != 0 || strcmp(e->d_name + l - 3, ".ts") != 0) continue;
        // the characters that POST /api/tx/start accepts in a file name
        if (strspn(e->d_name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.") != l || strstr(e->d_name, "..")) continue;
        if (aux_card_version(e->d_name)) continue;
        memcpy(names[n++], e->d_name, l + 1);
    }
    if (dh) closedir(dh);
    qsort(names, (size_t)n, NAMEL, aux_name_cmp);
    size_t pos = 0;
    if (sz) out[0] = '\0';
    for (int i = 0; i < n; ++i) {
        char full[512];
        snprintf(full, sizeof(full), "%.400s/%.63s", dir, names[i]);
        int k = snprintf(out + pos, sz - pos, "%s{\"name\":\"%.*s\",\"source\":\"file:%s\",\"codec\":\"%s\"}", i ? "," : "[",
                         (int)strlen(names[i]) - 3, names[i], full, codec_name(aux_card_codec(full)));
        if (k < 0 || pos + (size_t)k + 2 > sz) { out[pos] = '\0'; break; }      // full: leave the rest out
        pos += (size_t)k;
    }
    pos += (size_t)snprintf(out + pos, sz - pos, "%s", pos ? "]" : "[]");
    return (int)pos;
}

// Push every packet that is due at now_ns into the aux input (si < 0) or mux source si; returns the number pushed
static inline int aux_card_pump_src(AuxCard* c, Mux* m, int64_t now_ns, int si) {
    if (!c->n || c->period27 <= 0) return 0;
    if (!c->t0_ns) c->t0_ns = now_ns;
    int pushed = 0;
    uint8_t p[188];
    for (int guard = 0; guard < 2000; ++guard) {
        int64_t tt = aux_card_next_t27(c);
        int64_t t_ns = c->t0_ns + tt * 1000 / 27;
        if (t_ns > now_ns) break;
        if (now_ns - t_ns > 1000000000LL + m->hold_ns) {   // more than 1 s behind (stalled): re-anchor on now
            c->t0_ns = now_ns - tt * 1000 / 27;
            t_ns = now_ns;
        }
        aux_card_take(c, p, 0);
        if (si < 0) mux_aux_push(m, p, 1, t_ns);
        else mux_source_push(m, si, p, 1, t_ns);
        pushed++;
    }
    return pushed;
}

static inline int aux_card_pump(AuxCard* c, Mux* m, int64_t now_ns) { return aux_card_pump_src(c, m, now_ns, -1); }

// Strip an RTP header (version 2, CSRCs, extension) in front of TS packets; returns the TS offset or -1
static inline int aux_rtp_ts_offset(const uint8_t* b, int n) {
    if (n >= 188 && b[0] == 0x47) return 0;
    if (n < 12 + 188 || (b[0] & 0xC0) != 0x80) return -1;
    int off = 12 + 4 * (b[0] & 0x0F);
    if (b[0] & 0x10) {                                     // header extension
        if (off + 4 > n) return -1;
        off += 4 + 4 * ((b[off + 2] << 8) | b[off + 3]);
    }
    if (off + 188 > n || b[off] != 0x47) return -1;
    return off;
}

#endif // DVBT_AUX_H
