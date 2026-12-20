// tb_mux_feeds.c - host check of the multiplexer with remote receivers (feeds) next to the local input.
//
// Three inputs, each a synthetic single-program TS that uses the SAME input PIDs (PMT 0x1000, video 0x100
// with the PCR, audio 0x101) on its own clock: mux source 0 (the local receiver) and sources 1 and 2 (two
// feeds, pushed the way feed_ingest_thread pushes them). mux_next() runs at a fixed output rate. Phases:
//   1. everything fits           -> the PAT lists three services (435, 436, 437), every service has its
//                                   own PMT and PID block, no drops, no continuity errors;
//   2. the output is too small   -> the local program loses nothing, the feeds are shed;
//   3. only a feed has a signal  -> its service is still carried (a feed that may key the transmitter).
// Build and run: make -C app/dvbt test
#include "../src/dvbt_mux.h"

#define NSRC 3
#define VPID 0x100
#define APID 0x101
#define PMT_PID 0x1000

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { uint8_t cc_v, cc_a, cc_pat, cc_pmt; int64_t clk_off; double v_acc, a_acc; int64_t next_psi, next_pcr; } Src;
static Src g_src[NSRC];

static void media_pkt(uint8_t* p, uint16_t pid, uint8_t* cc, int with_pcr, int64_t pcr_ns) {
    memset(p, 0xAA, 188);
    p[0] = 0x47; p[1] = (uint8_t)((pid >> 8) & 0x1F); p[2] = (uint8_t)pid;
    p[3] = (uint8_t)(0x10 | (*cc & 0x0F));
    *cc = (uint8_t)((*cc + 1) & 0x0F);
    if (with_pcr) {
        p[3] |= 0x20; p[4] = 7; p[5] = 0x10;
        mux_pcr_set(p, (uint64_t)((double)pcr_ns * 0.027));
    }
}

static void push_psi(Mux* m, int si, int64_t t) {
    Src* g = &g_src[si];
    uint8_t sec[256], pk[2][188];
    uint16_t sid = 1, pmt = PMT_PID;
    size_t l = si_build_pat(sec, sizeof(sec), 1, 0, 0x10, 1, &sid, &pmt);
    if (si_section_to_ts(sec, l, 0, &g->cc_pat, pk, 2) == 1) mux_source_push(m, si, pk[0], 1, t);
    SiEs es[2];
    memset(es, 0, sizeof(es));
    es[0].stream_type = 0x1B; es[0].pid = VPID;
    es[1].stream_type = 0x0F; es[1].pid = APID;
    l = si_build_pmt(sec, sizeof(sec), 1, 0, VPID, es, 2);
    if (si_section_to_ts(sec, l, PMT_PID, &g->cc_pmt, pk, 2) == 1) mux_source_push(m, si, pk[0], 1, t);
}

typedef struct {
    uint64_t v_in[NSRC], a_in[NSRC], v_out[NSRC], a_out[NSRC], pmt_out[NSRC], cc_err, other;
    int last_cc_v[NSRC], last_cc_a[NSRC];
    int pat_n; uint16_t pat_sid[8], pat_pmt[8];        // the last output PAT
} Tally;

static void tally_out(Tally* ty, const uint8_t* p) {
    uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
    int has_pl = p[3] & 0x10, cc = p[3] & 0x0F;
    if (pid == 0x1FFF) return;
    if (pid == 0 && (p[1] & 0x40) && p[4] == 0 && p[5] == 0x00) {       // PAT, section starts in this packet
        int slen = ((p[6] & 0x0F) << 8) | p[7];
        int n = (slen - 9) / 4;
        ty->pat_n = 0;
        for (int k = 0; k < n && k < 8; ++k) {
            const uint8_t* e = p + 13 + 4 * k;
            uint16_t sid = (uint16_t)((e[0] << 8) | e[1]);
            if (sid == 0) continue;                                     // network PID entry
            ty->pat_sid[ty->pat_n] = sid;
            ty->pat_pmt[ty->pat_n++] = (uint16_t)(((e[2] & 0x1F) << 8) | e[3]);
        }
        return;
    }
    for (int i = 0; i < NSRC; ++i) {
        uint16_t base = (uint16_t)(0x640 + 0x10 * i);
        if (pid == base) { ty->pmt_out[i]++; return; }
        if (pid == base + 1 && has_pl) {
            if (ty->last_cc_v[i] >= 0 && cc != ((ty->last_cc_v[i] + 1) & 0x0F)) ty->cc_err++;
            ty->last_cc_v[i] = cc; ty->v_out[i]++;
            return;
        }
        if (pid == base + 2 && has_pl) {
            if (ty->last_cc_a[i] >= 0 && cc != ((ty->last_cc_a[i] + 1) & 0x0F)) ty->cc_err++;
            ty->last_cc_a[i] = cc; ty->a_out[i]++;
            return;
        }
    }
    if (pid >= 0x640 && pid < 0x680 && pid != MUX_DATA_PID && has_pl) ty->other++;   // media on an unexpected PID
}

// run [t0, t1): source i sends v_pps[i] video and a_pps[i] audio packets per second (0 = silent)
static void run(Mux* m, Tally* ty, int64_t t0, int64_t t1, const double* v_pps, const double* a_pps, double out_pps) {
    double o_acc = 0;
    const int64_t step = 1000000;                      // 1 ms
    for (int i = 0; i < NSRC; ++i) { g_src[i].next_psi = t0; g_src[i].next_pcr = t0; }
    for (int64_t t = t0; t < t1; t += step) {
        uint8_t p[188];
        for (int i = 0; i < NSRC; ++i) {
            Src* g = &g_src[i];
            if (v_pps[i] <= 0.0) continue;
            if (t >= g->next_psi) { push_psi(m, i, t); g->next_psi = t + 100000000LL; }
            g->v_acc += v_pps[i] * 1e-3; g->a_acc += a_pps[i] * 1e-3;
            while (g->v_acc >= 1.0) {
                int pcr = (t >= g->next_pcr);
                if (pcr) g->next_pcr = t + 20000000LL;
                media_pkt(p, VPID, &g->cc_v, pcr, t + g->clk_off);
                mux_source_push(m, i, p, 1, t);
                ty->v_in[i]++; g->v_acc -= 1.0;
            }
            while (g->a_acc >= 1.0) {
                media_pkt(p, APID, &g->cc_a, 0, 0);
                mux_source_push(m, i, p, 1, t);
                ty->a_in[i]++; g->a_acc -= 1.0;
            }
        }
        o_acc += out_pps * 1e-3;
        while (o_acc >= 1.0) {
            mux_next(m, p, t, (time_t)1800000000);
            o_acc -= 1.0;
            tally_out(ty, p);
        }
    }
}

int main(void) {
    static Mux m;
    mux_init(&m);
    m.enabled = 1; m.n_src = MUX_MAX_SRC;
    for (int i = 0; i < NSRC; ++i) {
        m.src[i].enabled = 1;
        m.src[i].cap_kbps = 0;                          // no per-feed cap: the scheduler alone decides
        snprintf(m.src[i].kind, sizeof(m.src[i].kind), "%s", i == 0 ? "main" : "feed");
        g_src[i].clk_off = (int64_t)i * 3600000000000LL + 123456789LL * i;   // every input on its own clock
    }
    snprintf(m.src[1].name, sizeof(m.src[1].name), "RX SITE B");
    snprintf(m.src[2].name, sizeof(m.src[2].name), "RX SITE C");
    snprintf(m.callsign, sizeof(m.callsign), "N0CALL");
    Tally ty;
    memset(&ty, 0, sizeof(ty));
    for (int i = 0; i < NSRC; ++i) ty.last_cc_v[i] = ty.last_cc_a[i] = -1;
    const int64_t S = 1000000000LL;
    int64_t t0 = mux_now_ns();

    // phase 1: 3 x (700 + 100) packets/s into 6.03 Mbit/s (4009 packets/s): fits
    m.muxrate_bps = 6030000;
    const double v1[NSRC] = {700, 700, 700}, a1[NSRC] = {100, 100, 100};
    run(&m, &ty, t0, t0 + 6 * S, v1, a1, m.muxrate_bps / 1504.0);
    printf("phase 1: PAT lists %d services:", ty.pat_n);
    for (int k = 0; k < ty.pat_n; ++k) printf(" %u (PMT 0x%x)", ty.pat_sid[k], ty.pat_pmt[k]);
    printf("\n");
    CHECK(ty.pat_n == 3, "phase 1: PAT lists %d services, expected 3", ty.pat_n);
    for (int i = 0; i < NSRC && i < ty.pat_n; ++i) {
        CHECK(ty.pat_sid[i] == 435 + i && ty.pat_pmt[i] == 0x640 + 0x10 * i,
              "phase 1: PAT entry %d is service %u PMT 0x%x", i, ty.pat_sid[i], ty.pat_pmt[i]);
    }
    for (int i = 0; i < NSRC; ++i) {
        MuxSource* s = &m.src[i];
        CHECK(ty.pmt_out[i] > 40, "phase 1: service %d: %llu PMT packets in 6 s", i + 1, (unsigned long long)ty.pmt_out[i]);
        CHECK(ty.v_out[i] > 3500 && ty.a_out[i] > 500, "phase 1: service %d media not carried (v %llu a %llu)", i + 1,
              (unsigned long long)ty.v_out[i], (unsigned long long)ty.a_out[i]);
        CHECK(s->ovf_pkts == 0 && s->drop_pkts == 0, "phase 1: source %d dropped (ovf %llu, drop %llu)", i,
              (unsigned long long)s->ovf_pkts, (unsigned long long)s->drop_pkts);
        CHECK(s->cs_locked, "phase 1: source %d clock not recovered", i);
        CHECK(s->out_pcr_pid == 0x641 + 0x10 * i, "phase 1: source %d PCR PID 0x%x", i, s->out_pcr_pid);
    }
    CHECK(ty.cc_err == 0, "phase 1: %llu output continuity errors", (unsigned long long)ty.cc_err);
    CHECK(ty.other == 0, "phase 1: %llu media packets on unexpected PIDs", (unsigned long long)ty.other);
    {
        static char js[32768];
        mux_status_json(&m, js, sizeof(js));
        CHECK(strstr(js, "\"kind\":\"feed\"") && strstr(js, "RX SITE B") && strstr(js, "\"service_id\":437"),
              "status JSON: feed sources missing");
    }

    // phase 2: the same three inputs (2400 packets/s) into 1.51 Mbit/s (1004 packets/s)
    m.muxrate_bps = 1510000;
    uint64_t v0_in = ty.v_in[0], v0_out = ty.v_out[0], a0_in = ty.a_in[0], a0_out = ty.a_out[0];
    run(&m, &ty, t0 + 6 * S, t0 + 16 * S, v1, a1, m.muxrate_bps / 1504.0);
    printf("phase 2: capacity drops: local %llu, feed 1 %llu, feed 2 %llu\n", (unsigned long long)m.src[0].ovf_pkts,
           (unsigned long long)m.src[1].ovf_pkts, (unsigned long long)m.src[2].ovf_pkts);
    CHECK(m.src[0].ovf_pkts == 0, "phase 2: the local program lost %llu packets", (unsigned long long)m.src[0].ovf_pkts);
    {
        uint64_t in0 = (ty.v_in[0] - v0_in) + (ty.a_in[0] - a0_in), out0 = (ty.v_out[0] - v0_out) + (ty.a_out[0] - a0_out);
        CHECK(out0 + 200 >= in0, "phase 2: local program in %llu, out %llu", (unsigned long long)in0, (unsigned long long)out0);
    }
    CHECK(m.src[1].ovf_pkts + m.src[2].ovf_pkts > 5000, "phase 2: the feeds were not shed (%llu)",
          (unsigned long long)(m.src[1].ovf_pkts + m.src[2].ovf_pkts));
    CHECK(mux_src_overload(&m.src[1], t0 + 16 * S, NULL) || mux_src_overload(&m.src[2], t0 + 16 * S, NULL),
          "phase 2: no feed reports overload");
    CHECK(ty.cc_err == 0, "phase 2: %llu output continuity errors (the mux restamps)", (unsigned long long)ty.cc_err);

    // phase 3: 3 s of silence, then only feed 1 has a signal
    const double vz[NSRC] = {0, 0, 0}, v3[NSRC] = {0, 700, 0}, a3[NSRC] = {0, 100, 0};
    run(&m, &ty, t0 + 16 * S, t0 + 19 * S, vz, vz, m.muxrate_bps / 1504.0);
    uint64_t v1_out = ty.v_out[1], v0b = ty.v_out[0], v2b = ty.v_out[2], d1 = m.src[1].ovf_pkts;
    run(&m, &ty, t0 + 19 * S, t0 + 25 * S, v3, a3, m.muxrate_bps / 1504.0);
    CHECK(ty.v_out[1] - v1_out > 3500, "phase 3: feed-only service carried %llu video packets in 6 s",
          (unsigned long long)(ty.v_out[1] - v1_out));
    CHECK(ty.v_out[0] == v0b && ty.v_out[2] == v2b, "phase 3: silent sources still produced media");
    CHECK(m.src[1].ovf_pkts == d1, "phase 3: the feed lost packets with the channel to itself");
    {
        int has436 = 0;
        for (int k = 0; k < ty.pat_n; ++k) if (ty.pat_sid[k] == 436) has436 = 1;
        CHECK(has436, "phase 3: the PAT does not list the feed's service 436");
    }
    printf("phase 3: feed-only: %llu video packets of service 436 in 6 s\n", (unsigned long long)(ty.v_out[1] - v1_out));

    printf(g_fail ? "tb_mux_feeds: %d FAILED\n" : "tb_mux_feeds: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
