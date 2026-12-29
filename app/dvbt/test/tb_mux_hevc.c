// tb_mux_hevc.c - host check of the repeater multiplexer with HEVC programs (phase H3).
//
// The multiplexer passes elementary streams through and rebuilds the tables around them, so an HEVC
// program must come out with stream_type 0x24, its descriptors, its own clock and untouched time stamps,
// exactly as an H.264 program does. Every input here is a synthetic single-program TS (PMT 0x1000, video
// 0x100 with the PCR, audio 0x101 / 0x102) on its own clock; every media packet carries a tag (source,
// codec, sequence number, the PTS it was given) so the output can be checked packet by packet:
//
//   1. one HEVC program: PAT / PMT (0x24 on 0x641, registration descriptor kept), PCR accuracy and spacing,
//      PTS untouched and ahead of the PCR, the WW7T directory, default-audio ordering;
//   2. the aux input with HEVC on either side (HEVC + HEVC, HEVC input + H.264 aux, H.264 input + HEVC
//      aux): aux video on 0x644 and its PTS mapped into the input's clock while the input is present, on
//      0x641 with its own clock while it is not, and back; no packet of one codec is ever sent while the
//      PMT announces the other on that PID;
//   3. an HEVC aux test card file, looped (dvbt_aux.h);
//   4. a mix of H.264 and HEVC services (the local input and two remote feeds), overload, a feed that
//      comes back with the other codec, and a publisher that changes codec in the running stream.
// Build and run: make -C app/dvbt test
#include <unistd.h>
#include "../src/dvbt_mux.h"
#include "../src/dvbt_aux.h"
#include "../src/dvbt_codec.h"

#define IN_PMT   0x1000
#define IN_V     0x100
#define IN_A0    0x101
#define IN_A1    0x102
#define TAG      40                       // tag: [40] source id, [41] video stream_type (0 = audio), [42..45]
#define FILL0    56                       // sequence, [46] has PTS, [47..54] PTS; pattern from byte 56 on
#define FRAME_NS 33366667LL               // 29.97 frames/s
#define LEAD_NS  300000000LL              // PTS = source clock + 300 ms
#define TS_MASK  0x1FFFFFFFFULL
#define S        1000000000LL

static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t ts90(int64_t ns) { return (uint64_t)((ns / 100000) * 9 + ((ns % 100000) * 9) / 100000) & TS_MASK; }
static int64_t ts90_diff(uint64_t a, uint64_t b) {
    int64_t d = (int64_t)((a - b) & TS_MASK);
    return d >= (1LL << 32) ? d - (1LL << 33) : d;
}
static double pcr_diff_ns(uint64_t pcr, int64_t clock_ns) {          // pcr - clock, in ns, modulo the PCR wrap
    double d = fmod((double)pcr - fmod((double)clock_ns * 0.027, MUX_PCR_WRAP), MUX_PCR_WRAP);
    if (d > MUX_PCR_WRAP / 2) d -= MUX_PCR_WRAP;
    if (d < -MUX_PCR_WRAP / 2) d += MUX_PCR_WRAP;
    return d / 0.027;
}
static uint8_t fill_byte(int id, uint32_t seq, int i) { return (uint8_t)(id * 17 + seq * 31 + i * 7 + (seq >> 8)); }

// ---- synthetic source ----------------------------------------------------------------------------------
typedef struct {
    int      id;
    uint8_t  vtype;                       // 0x1B or 0x24
    int      n_audio;
    int64_t  clk_off;                     // source clock = board time + clk_off
    uint8_t  cc_pat, cc_pmt, cc_v, cc_a[2];
    double   v_acc, a_acc[2];
    int64_t  next_psi, next_pcr, next_frame, last_t;
    uint32_t v_seq, a_seq[2];
    uint64_t v_in, a_in;
} Src;

static void src_init(Src* g, int id, uint8_t vtype, int n_audio, int64_t clk_off) {
    memset(g, 0, sizeof(*g));
    g->id = id; g->vtype = vtype; g->n_audio = n_audio; g->clk_off = clk_off;
}

// sink: 0..3 a mux source (the local input, a UDP source, a remote feed), -1 the aux input, or a file
static void sink_push(Mux* m, int sink, FILE* f, const uint8_t* p, int64_t t) {
    if (f) { if (fwrite(p, 1, 188, f) != 188) g_fail++; }
    else if (sink < 0) mux_aux_push(m, p, 1, t);
    else mux_source_push(m, sink, p, 1, t);
}

static void src_psi(Mux* m, Src* g, int sink, FILE* f, int64_t t) {
    uint8_t sec[256], pk[2][188];
    uint16_t sid = 1, pmt = IN_PMT;
    size_t l = si_build_pat(sec, sizeof(sec), 1, 0, 0x10, 1, &sid, &pmt);
    if (si_section_to_ts(sec, l, 0, &g->cc_pat, pk, 2) == 1) sink_push(m, sink, f, pk[0], t);
    SiEs es[3];
    memset(es, 0, sizeof(es));
    es[0].stream_type = g->vtype; es[0].pid = IN_V;
    if (g->vtype == 0x24) es[0].desc_len = (uint16_t)si_desc_registration(es[0].desc, "HEVC");   // as ffmpeg's muxer
    es[1].stream_type = 0x0F; es[1].pid = IN_A0; es[1].desc_len = (uint16_t)si_desc_iso639(es[1].desc, "eng");
    es[2].stream_type = 0x0F; es[2].pid = IN_A1; es[2].desc_len = (uint16_t)si_desc_iso639(es[2].desc, "fra");
    l = si_build_pmt(sec, sizeof(sec), 1, 0, IN_V, es, 1 + g->n_audio);
    if (si_section_to_ts(sec, l, IN_PMT, &g->cc_pmt, pk, 2) == 1) sink_push(m, sink, f, pk[0], t);
}

static void src_media(Src* g, uint8_t* p, int is_video, int ai, int64_t t, int with_pcr, int pes_start) {
    uint16_t pid = is_video ? IN_V : (ai ? IN_A1 : IN_A0);
    uint8_t* cc = is_video ? &g->cc_v : &g->cc_a[ai];
    uint32_t seq = is_video ? g->v_seq++ : g->a_seq[ai]++;
    for (int i = 0; i < 188; ++i) p[i] = fill_byte(g->id, seq, i);
    p[0] = 0x47; p[1] = (uint8_t)((pes_start ? 0x40 : 0) | ((pid >> 8) & 0x1F)); p[2] = (uint8_t)pid;
    p[3] = (uint8_t)(0x10 | (*cc & 0x0F));
    *cc = (uint8_t)((*cc + 1) & 0x0F);
    int off = 4;
    if (with_pcr) {
        p[3] |= 0x20; p[4] = 7; p[5] = 0x10;
        mux_pcr_set(p, (uint64_t)((double)(t + g->clk_off) * 0.027));
        off = 12;
    }
    uint64_t pts = 0;
    if (pes_start) {
        pts = ts90(t + g->clk_off + LEAD_NS);
        uint8_t* q = p + off;
        q[0] = 0; q[1] = 0; q[2] = 1; q[3] = is_video ? 0xE0 : 0xC0; q[4] = 0; q[5] = 0; q[6] = 0x80;
        if (is_video) {
            q[7] = 0xC0; q[8] = 10; q[9] = 0x30; q[14] = 0x10;
            mux_pes_ts_set(&q[9], pts);
            mux_pes_ts_set(&q[14], (pts - 3003) & TS_MASK);
            q += 19;
            // the access unit starts with its delimiter: HEVC AUD_NUT (35) / H.264 NAL type 9
            if (g->vtype == 0x24) { static const uint8_t aud[7] = {0, 0, 0, 1, 0x46, 0x01, 0x50}; memcpy(q, aud, 7); }
            else { static const uint8_t aud[6] = {0, 0, 0, 1, 0x09, 0xF0}; memcpy(q, aud, 6); }
        } else {
            q[7] = 0x80; q[8] = 5; q[9] = 0x20;
            mux_pes_ts_set(&q[9], pts);
        }
    }
    p[TAG] = (uint8_t)g->id; p[TAG + 1] = is_video ? g->vtype : 0;
    p[TAG + 2] = (uint8_t)(seq >> 24); p[TAG + 3] = (uint8_t)(seq >> 16); p[TAG + 4] = (uint8_t)(seq >> 8); p[TAG + 5] = (uint8_t)seq;
    p[TAG + 6] = (uint8_t)pes_start;
    for (int k = 0; k < 8; ++k) p[TAG + 7 + k] = (uint8_t)(pts >> (56 - 8 * k));
}

// one millisecond of the source at v_pps video and a_pps audio packets per second (per audio stream)
static void src_step(Mux* m, Src* g, int sink, FILE* f, int64_t t, double v_pps, double a_pps) {
    uint8_t p[188];
    if (v_pps <= 0.0) return;
    if (!g->last_t || t - g->last_t > 2000000) { g->next_psi = g->next_pcr = g->next_frame = t; }   // (re)start
    g->last_t = t;
    if (t >= g->next_psi) { src_psi(m, g, sink, f, t); g->next_psi = t + 100000000LL; }
    g->v_acc += v_pps * 1e-3;
    while (g->v_acc >= 1.0) {
        int pcr = (t >= g->next_pcr), start = (t >= g->next_frame);
        if (pcr) g->next_pcr = t + 20000000LL;
        if (start) g->next_frame += FRAME_NS;
        src_media(g, p, 1, 0, t, pcr, start);
        sink_push(m, sink, f, p, t);
        g->v_in++; g->v_acc -= 1.0;
    }
    for (int ai = 0; ai < g->n_audio; ++ai) {
        g->a_acc[ai] += a_pps * 1e-3;
        while (g->a_acc[ai] >= 1.0) {
            src_media(g, p, 0, ai, t, 0, (g->a_seq[ai] % 4) == 0);
            sink_push(m, sink, f, p, t);
            g->a_in++; g->a_acc[ai] -= 1.0;
        }
    }
}

// ---- output checker ---------------------------------------------------------------------------------------
typedef struct { uint8_t type; uint16_t pid; uint8_t desc[96]; int desc_len; } OutEs;
typedef struct { int seen, ver, n, changes; uint16_t pcr_pid; uint32_t crc; OutEs es[12]; } OutPmt;
typedef struct { unsigned sid, flags, vpid; int na; unsigned apid[4]; char lang[4][4]; } OutDirSvc;

#define NPID 64                            // output PIDs 0x640..0x67F
typedef struct {
    OutPmt   pmt[4];
    int      pat_n; uint16_t pat_sid[8], pat_pmt[8];
    int      dir_seen, dir_n; unsigned dir_def_sid, dir_def_v, dir_def_a; OutDirSvc dir[4];
    CodecSniff sniff;                      // what the daemon's status would say about this output
    // what the checker knows about the inputs
    int64_t  clk_ref[4];                   // clock offset of each service's source
    int      clk_on[4];
    int      aux_id;                       // source id of the aux input (0 = none)
    int64_t  clk_aux;
    int      pts_check_off, pcr_abs_off;   // looped card: its tags hold the PTS of loop 0, its clock is the file's
    // counters, never reset
    uint64_t pkts[NPID], pes[NPID], cc_err, seq_gap, bad_fill, codec_mismatch, pts_changed, pts_back, disc[4], nulls;
    int      last_cc[NPID], last_src[NPID]; uint32_t last_seq[NPID];
    int      have_pts[NPID]; uint64_t last_pts[NPID];
    // per phase (out_phase() resets them)
    double   pcr_err_max[4], map_err_max;
    int64_t  pcr_gap_max[4], last_pcr_t[4];
    uint64_t last_pcr[4], pcr_n[4];
    double   lead_min[NPID], lead_max[NPID];
    uint64_t lead_n[NPID];
} Out;

static void out_phase(Out* o) {
    for (int i = 0; i < 4; ++i) { o->pcr_err_max[i] = 0; o->pcr_gap_max[i] = 0; o->last_pcr_t[i] = 0; o->pcr_n[i] = 0; }
    for (int i = 0; i < NPID; ++i) { o->lead_min[i] = 1e9; o->lead_max[i] = -1e9; o->lead_n[i] = 0; }
    o->map_err_max = 0;
}

static void out_init(Out* o) {
    memset(o, 0, sizeof(*o));
    for (int i = 0; i < NPID; ++i) { o->last_cc[i] = -1; o->last_src[i] = -1; }
    out_phase(o);
}

static OutEs* out_es(OutPmt* pm, uint16_t pid) {
    for (int k = 0; k < pm->n; ++k) if (pm->es[k].pid == pid) return &pm->es[k];
    return NULL;
}

static int es_has_reg(const OutEs* e, const char* fourcc) {
    for (int d = 0; e && d + 2 <= e->desc_len; d += 2 + e->desc[d + 1])
        if (e->desc[d] == 0x05 && e->desc[d + 1] >= 4 && memcmp(&e->desc[d + 2], fourcc, 4) == 0) return 1;
    return 0;
}

static int es_has_lang(const OutEs* e, const char* lang) {
    for (int d = 0; e && d + 2 <= e->desc_len; d += 2 + e->desc[d + 1])
        if (e->desc[d] == 0x0A && e->desc[d + 1] >= 4 && memcmp(&e->desc[d + 2], lang, 3) == 0) return 1;
    return 0;
}

static int es_is_video(const OutEs* e) { return e->type == 0x1B || e->type == 0x24; }

static void out_pkt(Out* o, const uint8_t* p, int64_t t_slot) {
    uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
    if (pid == 0x1FFF) { o->nulls++; return; }
    codec_sniff_pkt(&o->sniff, p);
    int pusi = p[1] & 0x40;
    if (pid == 0 && pusi && p[4] == 0 && p[5] == 0x00) {
        int slen = ((p[6] & 0x0F) << 8) | p[7];
        int n = (slen - 9) / 4;
        o->pat_n = 0;
        for (int k = 0; k < n && k < 8; ++k) {
            const uint8_t* e = p + 13 + 4 * k;
            uint16_t sid = (uint16_t)((e[0] << 8) | e[1]);
            if (sid == 0) continue;
            o->pat_sid[o->pat_n] = sid;
            o->pat_pmt[o->pat_n++] = (uint16_t)(((e[2] & 0x1F) << 8) | e[3]);
        }
        return;
    }
    if (pid < 0x640 || pid >= 0x680) return;                        // the other tables
    int idx = pid - 0x640, svc = idx >> 4;
    if ((idx & 0x0F) == 0) {                                        // a PMT (they fit one packet here)
        if (!pusi || p[4] != 0 || p[5] != 0x02) { g_fail++; printf("FAIL: PMT PID 0x%x: not a one-packet PMT\n", pid); return; }
        const uint8_t* sec = p + 5;
        int slen = ((sec[1] & 0x0F) << 8) | sec[2], end = 3 + slen - 4;
        if (3 + slen > 183) { g_fail++; printf("FAIL: PMT PID 0x%x longer than a packet\n", pid); return; }
        OutPmt* pm = &o->pmt[svc];
        uint32_t crc = ((uint32_t)sec[end] << 24) | ((uint32_t)sec[end + 1] << 16) | ((uint32_t)sec[end + 2] << 8) | sec[end + 3];
        if (pm->seen && crc == pm->crc) return;
        if (si_crc32(sec, (size_t)(3 + slen)) != 0) { g_fail++; printf("FAIL: PMT PID 0x%x: bad CRC\n", pid); return; }
        if (pm->seen) pm->changes++;
        pm->seen = 1; pm->crc = crc;
        pm->ver = (sec[5] >> 1) & 0x1F;
        pm->pcr_pid = (uint16_t)(((sec[8] & 0x1F) << 8) | sec[9]);
        int i = 12 + (((sec[10] & 0x0F) << 8) | sec[11]);
        pm->n = 0;
        while (i + 5 <= end && pm->n < 12) {
            OutEs* e = &pm->es[pm->n++];
            e->type = sec[i];
            e->pid = (uint16_t)(((sec[i + 1] & 0x1F) << 8) | sec[i + 2]);
            e->desc_len = ((sec[i + 3] & 0x0F) << 8) | sec[i + 4];
            if (e->desc_len > (int)sizeof(e->desc)) e->desc_len = (int)sizeof(e->desc);
            memcpy(e->desc, &sec[i + 5], (size_t)e->desc_len);
            i += 5 + (((sec[i + 3] & 0x0F) << 8) | sec[i + 4]);
        }
        return;
    }
    if (pid == MUX_DATA_PID) {                                      // the WW7T directory
        if (!pusi || p[4] != 0 || p[5] != 0xFD) return;
        const uint8_t* sec = p + 5;
        o->dir_seen++;
        o->dir_def_sid = (unsigned)((sec[5] << 8) | sec[6]);
        o->dir_def_v = (unsigned)((sec[7] << 8) | sec[8]);
        o->dir_def_a = (unsigned)((sec[9] << 8) | sec[10]);
        o->dir_n = sec[11] > 4 ? 4 : sec[11];
        int q = 12;
        for (int k = 0; k < o->dir_n; ++k) {
            OutDirSvc* d = &o->dir[k];
            d->sid = (unsigned)((sec[q] << 8) | sec[q + 1]);
            d->flags = sec[q + 4];
            d->vpid = (unsigned)((sec[q + 5] << 8) | sec[q + 6]);
            q += 8 + sec[q + 7];
            d->na = sec[q] > 4 ? 4 : sec[q];
            q++;
            for (int a = 0; a < d->na; ++a) {
                d->apid[a] = (unsigned)((sec[q] << 8) | sec[q + 1]);
                memcpy(d->lang[a], &sec[q + 2], 3); d->lang[a][3] = 0;
                q += 6 + sec[q + 5];
            }
        }
        return;
    }
    OutPmt* pm = &o->pmt[svc];
    // with an aux input: the input is in service 1 exactly while its first audio (0x642) is in the PMT
    int main_in = (svc != 0 || !o->aux_id) ? 1 : (out_es(pm, 0x642) != NULL);
    int64_t clk = (svc == 0 && o->aux_id && !main_in) ? o->clk_aux : o->clk_ref[svc];
    uint64_t pcr;
    if (mux_pcr_get(p, &pcr)) {
        if (o->clk_on[svc] && !o->pcr_abs_off) {                    // every PCR of the service is on its clock
            double e = fabs(pcr_diff_ns(pcr, t_slot + clk));
            if (e > o->pcr_err_max[svc]) o->pcr_err_max[svc] = e;
        }
        if (pm->seen && pid == pm->pcr_pid) {
            if (o->last_pcr_t[svc] && t_slot - o->last_pcr_t[svc] > o->pcr_gap_max[svc]) o->pcr_gap_max[svc] = t_slot - o->last_pcr_t[svc];
            o->last_pcr_t[svc] = t_slot; o->last_pcr[svc] = pcr; o->pcr_n[svc]++;
            if (p[5] & 0x80) {                                      // a new time base: PTS may jump on every PID
                o->disc[svc]++;
                for (int k = svc * 16; k < svc * 16 + 16; ++k) o->have_pts[k] = 0;
            }
        }
    }
    if (!(p[3] & 0x10)) return;                                     // a PCR-only packet
    int cc = p[3] & 0x0F;
    if (o->last_cc[idx] >= 0 && cc != ((o->last_cc[idx] + 1) & 0x0F)) o->cc_err++;
    o->last_cc[idx] = cc;
    o->pkts[idx]++;
    int id = p[TAG], vt = p[TAG + 1];
    uint32_t seq = ((uint32_t)p[TAG + 2] << 24) | ((uint32_t)p[TAG + 3] << 16) | ((uint32_t)p[TAG + 4] << 8) | p[TAG + 5];
    for (int i = FILL0; i < 188; ++i) if (p[i] != fill_byte(id, seq, i)) { o->bad_fill++; break; }
    if (o->last_src[idx] == id && seq != o->last_seq[idx] + 1) o->seq_gap++;
    if (o->last_src[idx] != id) o->have_pts[idx] = 0;               // another stream took this PID
    o->last_src[idx] = id; o->last_seq[idx] = seq;
    OutEs* e = pm->seen ? out_es(pm, pid) : NULL;
    // the codec of a video packet is the one the PMT in force announces for its PID (and it is announced)
    if (!e || (vt ? e->type != vt : es_is_video(e))) o->codec_mismatch++;
    int dts_off, off = mux_pes_ts_offsets(p, &dts_off);
    if (!off) return;
    if (!p[TAG + 6]) { o->bad_fill++; return; }                     // a PES start the source did not send
    uint64_t pts = mux_pes_ts_get(&p[off]), orig = 0;
    for (int k = 0; k < 8; ++k) orig = (orig << 8) | p[TAG + 7 + k];
    o->pes[idx]++;
    if (id == o->aux_id && main_in) {                               // mapped into the input's clock
        int64_t delta = (o->clk_ref[0] - o->clk_aux) / 100000 * 9;
        double err = fabs((double)ts90_diff(pts, (orig + (uint64_t)delta) & TS_MASK));
        if (err > o->map_err_max) o->map_err_max = err;
    } else if (!o->pts_check_off && pts != orig) {
        o->pts_changed++;
    }
    if (o->have_pts[idx] && ts90_diff(pts, o->last_pts[idx]) <= 0) o->pts_back++;
    o->have_pts[idx] = 1; o->last_pts[idx] = pts;
    if (o->last_pcr_t[svc]) {                                       // what a decoder sees: PTS against the PCR clock
        double clock27 = fmod((double)o->last_pcr[svc] + (double)(t_slot - o->last_pcr_t[svc]) * 0.027, MUX_PCR_WRAP);
        double lead = (double)ts90_diff(pts, (uint64_t)(clock27 / 300.0) & TS_MASK) / 90.0;   // ms
        if (lead < o->lead_min[idx]) o->lead_min[idx] = lead;
        if (lead > o->lead_max[idx]) o->lead_max[idx] = lead;
        o->lead_n[idx]++;
    }
}

// ---- bench ---------------------------------------------------------------------------------------------------
typedef struct { Src* g; int sink; double v_pps, a_pps; } Feed;
typedef struct { Mux* m; Out* o; double slot_t; AuxCard* card; } Bench;

static void run(Bench* b, const Feed* fd, int nfd, int64_t t0, int64_t t1) {
    double slot_ns = 1504.0e9 / (double)b->m->muxrate_bps;
    if (b->slot_t < (double)t0) b->slot_t = (double)t0;
    for (int64_t t = t0; t < t1; t += 1000000) {
        for (int i = 0; i < nfd; ++i) src_step(b->m, fd[i].g, fd[i].sink, NULL, t, fd[i].v_pps, fd[i].a_pps);
        if (b->card) aux_card_pump(b->card, b->m, t);
        while (b->slot_t < (double)(t + 1000000)) {
            uint8_t p[188];
            int64_t ts = (int64_t)b->slot_t;
            mux_next(b->m, p, ts, (time_t)1800000000);
            out_pkt(b->o, p, ts);
            b->slot_t += slot_ns;
        }
    }
}

static void check_counters(const Out* o, const char* what, int seq_ok) {
    CHECK(o->cc_err == 0, "%s: %llu output continuity errors", what, (unsigned long long)o->cc_err);
    CHECK(o->bad_fill == 0, "%s: %llu packets with a changed payload", what, (unsigned long long)o->bad_fill);
    CHECK(o->codec_mismatch == 0, "%s: %llu media packets not matching the PMT in force (codec / PID)", what,
          (unsigned long long)o->codec_mismatch);
    CHECK(o->pts_changed == 0, "%s: %llu PTS changed on a stream that keeps its clock", what, (unsigned long long)o->pts_changed);
    CHECK(o->pts_back == 0, "%s: %llu PTS going backwards", what, (unsigned long long)o->pts_back);
    if (seq_ok) CHECK(o->seq_gap == 0, "%s: %llu packets lost or reordered", what, (unsigned long long)o->seq_gap);
}

static void check_clock(const Out* o, int svc, const char* what, int abs_ok) {
    if (abs_ok) CHECK(o->pcr_n[svc] > 20 && o->pcr_err_max[svc] < 500000.0, "%s: service %d PCR off the source clock by up to %.1f us (%llu PCRs)",
                      what, svc + 1, o->pcr_err_max[svc] / 1e3, (unsigned long long)o->pcr_n[svc]);
    CHECK(o->pcr_n[svc] > 20 && o->pcr_gap_max[svc] <= 40000000LL, "%s: service %d PCR gap up to %.1f ms (%llu PCRs)", what, svc + 1,
          o->pcr_gap_max[svc] / 1e6, (unsigned long long)o->pcr_n[svc]);
}

static void check_lead(const Out* o, uint16_t pid, const char* what) {
    int idx = pid - 0x640;
    CHECK(o->lead_n[idx] > 10 && o->lead_min[idx] > 150.0 && o->lead_max[idx] < 320.0,
          "%s: PID 0x%x PTS - PCR between %.1f and %.1f ms over %llu PES (expected about 300)", what, pid,
          o->lead_min[idx], o->lead_max[idx], (unsigned long long)o->lead_n[idx]);
}

static const char* cname(uint8_t t) { return codec_stream_type_name(t); }

// ---- 1. one HEVC program ------------------------------------------------------------------------------------
static void scenario_single(void) {
    static Mux m; static Out o;
    mux_init(&m); out_init(&o);
    m.enabled = 1; m.n_src = MUX_MAX_SRC; m.src[0].enabled = 1; m.muxrate_bps = 3000000;
    snprintf(m.src[0].kind, sizeof(m.src[0].kind), "main");
    snprintf(m.callsign, sizeof(m.callsign), "N0CALL");
    Src g;
    src_init(&g, 1, 0x24, 2, 7 * 3600 * S + 123456789LL);
    o.clk_ref[0] = g.clk_off; o.clk_on[0] = 1;
    Bench b = {&m, &o, 0, NULL};
    const Feed fd[1] = {{&g, 0, 900, 60}};                          // 1.53 Mbit/s into 3 Mbit/s
    int64_t t0 = mux_now_ns();
    run(&b, fd, 1, t0, t0 + 1 * S);
    out_phase(&o);
    run(&b, fd, 1, t0 + 1 * S, t0 + 7 * S);

    OutPmt* pm = &o.pmt[0];
    CHECK(o.pat_n == 1 && o.pat_sid[0] == 435 && o.pat_pmt[0] == 0x640, "single: PAT (%d programs)", o.pat_n);
    CHECK(pm->seen && pm->n == 4 && pm->pcr_pid == 0x641, "single: PMT has %d streams, PCR PID 0x%x", pm->n, pm->pcr_pid);
    CHECK(pm->es[0].type == 0x24 && pm->es[0].pid == 0x641, "single: first stream is type 0x%02x on 0x%x, expected 0x24 on 0x641",
          pm->es[0].type, pm->es[0].pid);
    CHECK(es_has_reg(&pm->es[0], "HEVC"), "single: the HEVC registration descriptor was not passed through");
    CHECK(pm->es[1].type == 0x0F && pm->es[1].pid == 0x642 && es_has_lang(&pm->es[1], "eng"), "single: audio 1 (0x%x)", pm->es[1].pid);
    CHECK(pm->es[2].type == 0x0F && pm->es[2].pid == 0x644 && es_has_lang(&pm->es[2], "fra"), "single: audio 2 (0x%x)", pm->es[2].pid);
    CHECK(pm->es[3].type == 0x05 && pm->es[3].pid == 0x643 && es_has_reg(&pm->es[3], "WW7T"), "single: data stream");
    check_counters(&o, "single", 1);
    check_clock(&o, 0, "single", 1);
    check_lead(&o, 0x641, "single"); check_lead(&o, 0x642, "single"); check_lead(&o, 0x644, "single");
    CHECK(m.src[0].drop_pkts == 0 && m.src[0].ovf_pkts == 0, "single: drops %llu", (unsigned long long)m.src[0].drop_pkts);
    CHECK(o.pkts[1] + 60 >= g.v_in && o.pkts[1] <= g.v_in, "single: video in %llu, out %llu", (unsigned long long)g.v_in,
          (unsigned long long)o.pkts[1]);
    CHECK(o.dir_seen > 3 && o.dir_def_sid == 435 && o.dir_def_v == 0x641 && o.dir_def_a == 0x642,
          "single: directory default %u / 0x%x / 0x%x (%d seen)", o.dir_def_sid, o.dir_def_v, o.dir_def_a, o.dir_seen);
    CHECK(o.dir_n == 1 && (o.dir[0].flags & 3) == 3 && o.dir[0].vpid == 0x641 && o.dir[0].na == 2 && o.dir[0].apid[0] == 0x642 &&
          o.dir[0].apid[1] == 0x644 && strcmp(o.dir[0].lang[0], "eng") == 0 && strcmp(o.dir[0].lang[1], "fra") == 0,
          "single: directory service entry");
    int vpid = 0, st = 0;
    CHECK(codec_sniff_primary(&o.sniff, &vpid, &st) == VC_HEVC && vpid == 0x641 && st == 0x24,
          "single: status would report %s on 0x%x", codec_name(codec_sniff_primary(&o.sniff, NULL, NULL)), vpid);
    {
        static char js[32768];
        mux_status_json(&m, js, sizeof(js));
        CHECK(strstr(js, "\"type\":36,\"codec\":\"hevc\",\"in_pid\":256,\"out_pid\":1601,\"kind\":\"video\"") != NULL,
              "single: mux status JSON does not name the HEVC stream");
        CHECK(strstr(js, "\"type\":15,\"codec\":\"\"") != NULL, "single: mux status JSON audio entry");
    }
    printf("single HEVC program: PCR within %.2f us of the source clock, gap <= %.1f ms, PTS - PCR %.0f..%.0f ms\n",
           o.pcr_err_max[0] / 1e3, o.pcr_gap_max[0] / 1e6, o.lead_min[1], o.lead_max[1]);

    // default audio: the second audio becomes the first audio of the PMT; the video entry stays first
    int ver0 = pm->ver;
    pthread_mutex_lock(&m.lock); m.default_audio = 1; pthread_mutex_unlock(&m.lock);
    run(&b, fd, 1, t0 + 7 * S, t0 + 9 * S);
    CHECK(pm->es[0].type == 0x24 && pm->es[0].pid == 0x641 && pm->es[1].pid == 0x644 && pm->es[2].pid == 0x642,
          "default audio: PMT order 0x%x 0x%x 0x%x", pm->es[0].pid, pm->es[1].pid, pm->es[2].pid);
    CHECK(pm->ver != ver0, "default audio: PMT version not bumped (%d)", pm->ver);
    CHECK(o.dir_def_a == 0x644 && o.dir[0].apid[0] == 0x642 && o.dir[0].apid[1] == 0x644, "default audio: directory default 0x%x", o.dir_def_a);
    check_counters(&o, "default audio", 1);
}

// ---- 2. the aux input -------------------------------------------------------------------------------------------
static void scenario_aux(uint8_t main_vt, uint8_t aux_vt) {
    static Mux m; static Out o;
    char nm[48];
    snprintf(nm, sizeof(nm), "aux (%s input, %s aux)", cname(main_vt), cname(aux_vt));
    mux_init(&m); out_init(&o);
    m.enabled = 1; m.n_src = MUX_MAX_SRC; m.src[0].enabled = 1; m.muxrate_bps = 4000000;
    m.aux.enabled = 1; m.src[0].reserve_aux = 1;                    // as mux_aux_config_apply_locked() does
    snprintf(m.callsign, sizeof(m.callsign), "N0CALL");
    Src g, x;
    src_init(&g, 1, main_vt, 2, 3 * 3600 * S + 111111111LL);
    src_init(&x, 9, aux_vt, 1, 11 * 3600 * S + 987654321LL);
    o.clk_ref[0] = g.clk_off; o.clk_on[0] = 1; o.aux_id = 9; o.clk_aux = x.clk_off;
    Bench b = {&m, &o, 0, NULL};
    const Feed both[2] = {{&g, 0, 900, 60}, {&x, -1, 300, 40}};
    const Feed only_aux[1] = {{&x, -1, 300, 40}};
    OutPmt* pm = &o.pmt[0];
    int vpid = 0;
    int64_t t = mux_now_ns();

    // input and aux together
    run(&b, both, 2, t, t + 3 * S); t += 3 * S;
    out_phase(&o);
    run(&b, both, 2, t, t + 4 * S); t += 4 * S;
    OutEs *v = out_es(pm, 0x641), *av = out_es(pm, 0x644), *aa = out_es(pm, 0x645);
    CHECK(pm->n == 6 && pm->pcr_pid == 0x641, "%s: PMT has %d streams, PCR PID 0x%x", nm, pm->n, pm->pcr_pid);
    CHECK(v && v == &pm->es[0] && v->type == main_vt, "%s: input video is type 0x%02x on 0x641", nm, v ? v->type : 0);
    CHECK(av && av->type == aux_vt, "%s: aux video is type 0x%02x on 0x644", nm, av ? av->type : 0);
    CHECK(es_has_reg(v, "HEVC") == (main_vt == 0x24) && es_has_reg(av, "HEVC") == (aux_vt == 0x24), "%s: HEVC registration descriptors", nm);
    CHECK(aa && aa->type == 0x0F && es_has_lang(aa, "eng"), "%s: aux audio on 0x645", nm);
    CHECK(out_es(pm, 0x642) && out_es(pm, 0x646), "%s: input audio on 0x642 / 0x646", nm);
    CHECK(o.pkts[4] > 1000 && o.pkts[5] > 100 && m.aux.pts_mapped > 100, "%s: aux carried (video %llu, audio %llu, mapped %llu)", nm,
          (unsigned long long)o.pkts[4], (unsigned long long)o.pkts[5], (unsigned long long)m.aux.pts_mapped);
    CHECK(o.map_err_max < 90.0, "%s: aux PTS mapped into the input clock with up to %.0f ticks of error", nm, o.map_err_max);
    check_counters(&o, nm, 0);
    check_clock(&o, 0, nm, 1);
    check_lead(&o, 0x641, nm); check_lead(&o, 0x644, nm); check_lead(&o, 0x645, nm);
    CHECK(codec_of_stream_type(main_vt) == codec_sniff_primary(&o.sniff, &vpid, NULL) && vpid == 0x641, "%s: status codec with the input present", nm);
    printf("%s: aux PTS mapping error <= %.0f ticks, PCR within %.2f us, aux video PTS - PCR %.0f..%.0f ms\n", nm,
           o.map_err_max, o.pcr_err_max[0] / 1e3, o.lead_min[4], o.lead_max[4]);

    // default audio by PID: the aux audio (0x645) first
    pthread_mutex_lock(&m.lock); m.default_audio_pid = 0x645; pthread_mutex_unlock(&m.lock);
    run(&b, both, 2, t, t + 2 * S); t += 2 * S;
    {
        int first_audio = -1;
        for (int k = 0; k < pm->n; ++k) if (pm->es[k].type == 0x0F) { first_audio = pm->es[k].pid; break; }
        CHECK(first_audio == 0x645 && pm->es[0].pid == 0x641 && pm->es[0].type == main_vt, "%s: default audio PID: first audio 0x%x", nm, first_audio);
        CHECK(o.dir_def_a == 0x645 && o.dir_def_v == 0x641, "%s: directory default audio 0x%x", nm, o.dir_def_a);
    }

    // the input stops: the aux video takes 0x641 (its own codec) and the aux input owns the clock
    uint64_t disc0 = o.disc[0];
    int ver0 = pm->ver;
    run(&b, only_aux, 1, t, t + 4 * S); t += 4 * S;
    out_phase(&o);
    run(&b, only_aux, 1, t, t + 3 * S); t += 3 * S;
    v = out_es(pm, 0x641);
    CHECK(pm->n == 3 && v && v->type == aux_vt && out_es(pm, 0x645) && !out_es(pm, 0x644) && !out_es(pm, 0x642),
          "%s: without the input the PMT has %d streams, 0x641 is type 0x%02x", nm, pm->n, v ? v->type : 0);
    CHECK(es_has_reg(v, "HEVC") == (aux_vt == 0x24), "%s: descriptors of the aux video on 0x641", nm);
    CHECK(pm->pcr_pid == 0x641 && pm->ver != ver0, "%s: PCR PID 0x%x, PMT version %d -> %d", nm, pm->pcr_pid, ver0, pm->ver);
    CHECK(o.disc[0] > disc0, "%s: no discontinuity_indicator when the clock changed owner", nm);
    check_counters(&o, nm, 0);
    check_clock(&o, 0, nm, 1);
    check_lead(&o, 0x641, nm); check_lead(&o, 0x645, nm);
    CHECK(codec_of_stream_type(aux_vt) == codec_sniff_primary(&o.sniff, &vpid, NULL) && vpid == 0x641, "%s: status codec with the aux input alone", nm);

    // the input returns
    disc0 = o.disc[0];
    run(&b, both, 2, t, t + 3 * S); t += 3 * S;
    out_phase(&o);
    run(&b, both, 2, t, t + 3 * S); t += 3 * S;
    v = out_es(pm, 0x641); av = out_es(pm, 0x644);
    CHECK(pm->n == 6 && v && v->type == main_vt && av && av->type == aux_vt && pm->pcr_pid == 0x641,
          "%s: input back: %d streams, 0x641 type 0x%02x, 0x644 type 0x%02x", nm, pm->n, v ? v->type : 0, av ? av->type : 0);
    CHECK(o.disc[0] > disc0, "%s: no discontinuity_indicator when the input took the clock back", nm);
    CHECK(o.map_err_max < 90.0, "%s: aux PTS mapping after the input returned: %.0f ticks", nm, o.map_err_max);
    check_counters(&o, nm, 0);
    check_clock(&o, 0, nm, 1);
    check_lead(&o, 0x641, nm); check_lead(&o, 0x644, nm);
    CHECK(codec_of_stream_type(main_vt) == codec_sniff_primary(&o.sniff, NULL, NULL), "%s: status codec with the input back", nm);
    CHECK(codec_sniff_any_hevc(&o.sniff) == (main_vt == 0x24), "%s: HEVC flag (first video of the service)", nm);
    for (int i = 0; i < MUX_MAX_SRC; ++i) free(m.src[i].q);
    free(m.aux.s.q);
}

// ---- 3. an HEVC aux test card, looped --------------------------------------------------------------------------
static void scenario_card(void) {
    static Mux m; static Out o; static AuxCard card;
    mux_init(&m); out_init(&o);
    m.enabled = 1; m.n_src = MUX_MAX_SRC; m.src[0].enabled = 1; m.muxrate_bps = 2000000;
    m.aux.enabled = 1; m.src[0].reserve_aux = 1;
    // a 2.002 s card (60 frames), 250 + 30 packets/s (about 420 kbit/s), written the way a TS file is
    char path[] = "/tmp/tb_mux_hevc_card_XXXXXX";
    int fdn = mkstemp(path);
    FILE* f = fdn >= 0 ? fdopen(fdn, "wb") : NULL;
    CHECK(f != NULL, "card: cannot create %s", path);
    if (!f) return;
    Src c;
    src_init(&c, 5, 0x24, 1, 1000 * S);
    int64_t tc = 5 * S;
    for (int64_t t = tc; t < tc + 2002000000LL; t += 1000000) src_step(NULL, &c, 0, f, t, 250, 30);
    fclose(f);
    int rc = aux_card_load(&card, path);
    unlink(path);
    CHECK(rc == 0 && card.n > 500, "card: aux_card_load() = %d, %d packets", rc, card.n);
    if (rc != 0) return;
    // 60 frames of video PTS = 2.002 s; the loader stretches it to the file's PCR span when that is longer
    // (this file is not strictly CBR), always to whole 90 kHz ticks
    CHECK(card.period27 >= 60LL * 3003 * 300 && card.period27 < 2030 * 27000LL && card.period27 % 300 == 0,
          "card: loop length %.4f s, expected 2.002 to 2.03", card.period27 / 27e6);
    o.aux_id = 5; o.pts_check_off = 1; o.pcr_abs_off = 1;
    mux_aux_restart(&m, "testcard");
    Bench b = {&m, &o, 0, &card};
    int64_t t = mux_now_ns();
    run(&b, NULL, 0, t, t + 1 * S); t += 1 * S;
    out_phase(&o);
    run(&b, NULL, 0, t, t + 9 * S); t += 9 * S;                      // four loop points
    OutPmt* pm = &o.pmt[0];
    OutEs* v = out_es(pm, 0x641);
    CHECK(card.loop >= 4, "card: %lld loops played", (long long)card.loop);
    CHECK(pm->n == 3 && v && v->type == 0x24 && es_has_reg(v, "HEVC") && out_es(pm, 0x645) && pm->pcr_pid == 0x641,
          "card: PMT has %d streams, 0x641 is type 0x%02x", pm->n, v ? v->type : 0);
    check_counters(&o, "card", 0);
    check_clock(&o, 0, "card", 0);
    check_lead(&o, 0x641, "card"); check_lead(&o, 0x645, "card");
    CHECK(o.pes[1] > 250, "card: %llu video PES in 10 s", (unsigned long long)o.pes[1]);
    CHECK(codec_sniff_primary(&o.sniff, NULL, NULL) == VC_HEVC, "card: status codec");
    printf("HEVC aux test card: %lld loops, %llu video PES, PTS - PCR %.0f..%.0f ms, PCR gap <= %.1f ms\n", (long long)card.loop,
           (unsigned long long)o.pes[1], o.lead_min[1], o.lead_max[1], o.pcr_gap_max[0] / 1e6);
    aux_card_free(&card);
}

// ---- 4. H.264 and HEVC services side by side ---------------------------------------------------------------------
static void scenario_mixed(void) {
    static Mux m; static Out o;
    mux_init(&m); out_init(&o);
    m.enabled = 1; m.n_src = MUX_MAX_SRC; m.muxrate_bps = 6030000;
    snprintf(m.callsign, sizeof(m.callsign), "N0CALL");
    static const char* kinds[3] = {"main", "feed", "udp"};
    static const uint8_t vts[3] = {0x1B, 0x24, 0x24};
    Src g[3];
    for (int i = 0; i < 3; ++i) {
        m.src[i].enabled = 1; m.src[i].cap_kbps = 0;
        snprintf(m.src[i].kind, sizeof(m.src[i].kind), "%s", kinds[i]);
        src_init(&g[i], i + 1, vts[i], 1, (int64_t)(i + 1) * 3600 * S + 123456789LL * (i + 1));
        o.clk_ref[i] = g[i].clk_off; o.clk_on[i] = 1;
    }
    snprintf(m.src[1].name, sizeof(m.src[1].name), "RX SITE B");
    Bench b = {&m, &o, 0, NULL};
    Feed fd[3] = {{&g[0], 0, 700, 100}, {&g[1], 1, 700, 100}, {&g[2], 2, 700, 100}};
    int64_t t = mux_now_ns();
    run(&b, fd, 3, t, t + 1 * S); t += 1 * S;
    out_phase(&o);
    run(&b, fd, 3, t, t + 6 * S); t += 6 * S;
    CHECK(o.pat_n == 3 && o.pat_sid[0] == 435 && o.pat_sid[1] == 436 && o.pat_sid[2] == 437, "mixed: PAT lists %d services", o.pat_n);
    for (int i = 0; i < 3; ++i) {
        OutPmt* pm = &o.pmt[i];
        uint16_t base = (uint16_t)(0x640 + 0x10 * i);
        OutEs* v = out_es(pm, (uint16_t)(base + 1));
        CHECK(pm->seen && v && v->type == vts[i] && pm->pcr_pid == base + 1 && out_es(pm, (uint16_t)(base + 2)),
              "mixed: service %d video is type 0x%02x on 0x%x", i + 1, v ? v->type : 0, base + 1);
        CHECK(es_has_reg(v, "HEVC") == (vts[i] == 0x24), "mixed: service %d HEVC registration descriptor", i + 1);
        CHECK(codec_get(&o.sniff.r_sid[i]) == 435 + i && codec_get(&o.sniff.r_type[i]) == vts[i] && codec_get(&o.sniff.r_vpid[i]) == base + 1,
              "mixed: status would report service %d as %s", i + 1, codec_name(codec_of_result(codec_get(&o.sniff.r_type[i]))));
        check_clock(&o, i, "mixed", 1);
        check_lead(&o, (uint16_t)(base + 1), "mixed"); check_lead(&o, (uint16_t)(base + 2), "mixed");
        CHECK(m.src[i].drop_pkts == 0, "mixed: source %d dropped %llu", i, (unsigned long long)m.src[i].drop_pkts);
        CHECK(o.dir_n == 3 && o.dir[i].sid == 435u + (unsigned)i && o.dir[i].vpid == base + 1u && o.dir[i].na == 1,
              "mixed: directory entry of service %d", i + 1);
    }
    check_counters(&o, "mixed", 1);
    CHECK(codec_sniff_primary(&o.sniff, NULL, NULL) == VC_H264 && codec_sniff_any_hevc(&o.sniff), "mixed: status codec h264 with the HEVC flag");
    CHECK(o.dir_def_sid == 435 && o.dir_def_v == 0x641 && o.dir_def_a == 0x642, "mixed: directory default");
    {
        static char js[32768];
        mux_status_json(&m, js, sizeof(js));
        CHECK(strstr(js, "\"type\":27,\"codec\":\"h264\"") && strstr(js, "\"type\":36,\"codec\":\"hevc\"") && strstr(js, "\"kind\":\"feed\""),
              "mixed: mux status JSON codecs");
    }
    printf("mixed services (h264 / hevc feed / hevc): PCR within %.2f / %.2f / %.2f us of each source clock\n",
           o.pcr_err_max[0] / 1e3, o.pcr_err_max[1] / 1e3, o.pcr_err_max[2] / 1e3);

    // the output too small for all three: the local H.264 program keeps everything, the HEVC feeds are shed
    uint64_t gap0 = o.seq_gap;
    uint64_t v0 = o.pkts[1], a0 = o.pkts[2], in0 = g[0].v_in + g[0].a_in;
    pthread_mutex_lock(&m.lock); m.muxrate_bps = 1510000; pthread_mutex_unlock(&m.lock);
    run(&b, fd, 3, t, t + 8 * S); t += 8 * S;
    CHECK(m.src[0].ovf_pkts == 0, "overload: the local program lost %llu packets", (unsigned long long)m.src[0].ovf_pkts);
    CHECK((o.pkts[1] - v0) + (o.pkts[2] - a0) + 200 >= g[0].v_in + g[0].a_in - in0, "overload: local program not carried in full");
    CHECK(m.src[1].ovf_pkts + m.src[2].ovf_pkts > 4000, "overload: the HEVC feeds were not shed (%llu)",
          (unsigned long long)(m.src[1].ovf_pkts + m.src[2].ovf_pkts));
    CHECK(o.seq_gap > gap0, "overload: no feed packets missing in the output");
    check_counters(&o, "overload", 0);
    printf("overload: capacity drops: local %llu, HEVC feed %llu, HEVC source %llu\n", (unsigned long long)m.src[0].ovf_pkts,
           (unsigned long long)m.src[1].ovf_pkts, (unsigned long long)m.src[2].ovf_pkts);

    // room again; the feed goes away and comes back as H.264 on the same PIDs (another publisher)
    pthread_mutex_lock(&m.lock); m.muxrate_bps = 6030000; pthread_mutex_unlock(&m.lock);
    int ver1 = o.pmt[1].ver;
    fd[1].v_pps = 0;
    run(&b, fd, 3, t, t + 3 * S); t += 3 * S;
    g[1].vtype = 0x1B; fd[1].v_pps = 700;
    run(&b, fd, 3, t, t + 4 * S); t += 4 * S;
    {
        OutEs* v = out_es(&o.pmt[1], 0x651);
        CHECK(v && v->type == 0x1B && !es_has_reg(v, "HEVC") && o.pmt[1].ver != ver1,
              "codec change (new session): service 2 video type 0x%02x, PMT version %d -> %d", v ? v->type : 0, ver1, o.pmt[1].ver);
        CHECK(codec_get(&o.sniff.r_type[1]) == 0x1B && codec_sniff_any_hevc(&o.sniff), "codec change (new session): status");
    }
    check_counters(&o, "codec change (new session)", 0);

    // the local publisher changes codec in the running stream: new PMT, then HEVC, no gap
    int ver0 = o.pmt[0].ver;
    uint64_t drop0 = m.src[0].drop_pkts;
    // (H.264 packets are still queued when the new PMT arrives: they must be dropped, not sent as HEVC)
    for (int k = 0; k < 20; ++k) src_step(&m, &g[0], 0, NULL, t, 700, 100);
    g[0].vtype = 0x24; g[0].next_psi = t;
    run(&b, fd, 3, t, t + 4 * S); t += 4 * S;
    CHECK(m.src[0].drop_pkts > drop0, "codec change (in stream): the queued H.264 packets were not dropped");
    {
        OutEs* v = out_es(&o.pmt[0], 0x641);
        CHECK(v && v->type == 0x24 && es_has_reg(v, "HEVC") && o.pmt[0].ver != ver0,
              "codec change (in stream): service 1 video type 0x%02x, PMT version %d -> %d", v ? v->type : 0, ver0, o.pmt[0].ver);
        CHECK(codec_sniff_primary(&o.sniff, NULL, NULL) == VC_HEVC, "codec change (in stream): status");
    }
    check_counters(&o, "codec change (in stream)", 0);
    printf("codec changes: no packet sent under the other codec's PMT (%llu queued packets of the old codec dropped)\n",
           (unsigned long long)(m.src[0].drop_pkts - drop0));
}

int main(void) {
    scenario_single();
    scenario_aux(0x24, 0x24);
    scenario_aux(0x24, 0x1B);
    scenario_aux(0x1B, 0x24);
    scenario_card();
    scenario_mixed();
    if (g_fail) printf("tb_mux_hevc: %d of %d checks FAILED\n", g_fail, g_checks);
    else printf("tb_mux_hevc: all checks passed (%d checks)\n", g_checks);
    return g_fail ? 1 : 0;
}
