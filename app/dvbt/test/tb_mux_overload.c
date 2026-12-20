// tb_mux_overload.c - host check of the mux overload accounting (dvbt_mux.h), issue 13.
//
// Feeds mux source 0 with a synthetic program (PAT, PMT, one video PID carrying the PCR, one audio PID)
// on simulated time and runs mux_next() at a fixed output rate. Three phases:
//   1. the input fits            -> no capacity drops, no overload flag;
//   2. the input is ~4x too big  -> every input packet is sent, dropped or still queued; the drops are
//                                   counted per stream; the flag rises only after MUX_OVF_MIN_NS;
//   3. the input fits again      -> the flag falls MUX_OVF_GAP_NS after the last drop.
// Build and run: make -C app/dvbt test
#include "../src/dvbt_mux.h"

#define VPID 0x100
#define APID 0x101
#define PMT_PID 0x1000

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t cc_v, cc_a, cc_pat, cc_pmt;

static void media_pkt(uint8_t* p, uint16_t pid, uint8_t* cc, int with_pcr, int64_t t_ns) {
    memset(p, 0xAA, 188);
    p[0] = 0x47; p[1] = (uint8_t)((pid >> 8) & 0x1F); p[2] = (uint8_t)pid;
    p[3] = (uint8_t)(0x10 | (*cc & 0x0F));
    *cc = (uint8_t)((*cc + 1) & 0x0F);
    if (with_pcr) {
        p[3] |= 0x20; p[4] = 7; p[5] = 0x10;
        mux_pcr_set(p, (uint64_t)((double)t_ns * 0.027));
    }
}

static void push_psi(Mux* m, int64_t t) {
    uint8_t sec[256], pk[2][188];
    uint16_t sid = 1, pmt = PMT_PID;
    size_t l = si_build_pat(sec, sizeof(sec), 1, 0, 0x10, 1, &sid, &pmt);
    if (si_section_to_ts(sec, l, 0, &cc_pat, pk, 2) == 1) mux_source_push(m, 0, pk[0], 1, t);
    SiEs es[2];
    memset(es, 0, sizeof(es));
    es[0].stream_type = 0x1B; es[0].pid = VPID;
    es[1].stream_type = 0x0F; es[1].pid = APID;
    l = si_build_pmt(sec, sizeof(sec), 1, 0, VPID, es, 2);
    if (si_section_to_ts(sec, l, PMT_PID, &cc_pmt, pk, 2) == 1) mux_source_push(m, 0, pk[0], 1, t);
}

typedef struct { uint64_t v_in, a_in, v_out, a_out, cc_err; int last_cc_v, last_cc_a; } Tally;

// run [t0, t1) of simulated time: video at v_pps, audio at a_pps, output at out_pps
static void run(Mux* m, Tally* ty, int64_t t0, int64_t t1, double v_pps, double a_pps, double out_pps,
                int64_t* flag_rise_ns) {
    double v_acc = 0, a_acc = 0, o_acc = 0;
    int64_t next_psi = t0, next_pcr = t0;
    const int64_t step = 1000000;                      // 1 ms
    for (int64_t t = t0; t < t1; t += step) {
        if (t >= next_psi) { push_psi(m, t); next_psi = t + 100000000LL; }
        v_acc += v_pps * 1e-3; a_acc += a_pps * 1e-3; o_acc += out_pps * 1e-3;
        uint8_t p[188];
        while (v_acc >= 1.0) {
            int pcr = (t >= next_pcr);
            if (pcr) next_pcr = t + 20000000LL;
            media_pkt(p, VPID, &cc_v, pcr, t);
            mux_source_push(m, 0, p, 1, t);
            ty->v_in++; v_acc -= 1.0;
        }
        while (a_acc >= 1.0) { media_pkt(p, APID, &cc_a, 0, t); mux_source_push(m, 0, p, 1, t); ty->a_in++; a_acc -= 1.0; }
        while (o_acc >= 1.0) {
            mux_next(m, p, t, (time_t)1800000000);
            o_acc -= 1.0;
            uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
            int has_pl = p[3] & 0x10, cc = p[3] & 0x0F;
            if (pid == 0x641 && has_pl) {
                if (ty->last_cc_v >= 0 && cc != ((ty->last_cc_v + 1) & 0x0F)) ty->cc_err++;
                ty->last_cc_v = cc; ty->v_out++;
            } else if (pid == 0x642 && has_pl) {
                if (ty->last_cc_a >= 0 && cc != ((ty->last_cc_a + 1) & 0x0F)) ty->cc_err++;
                ty->last_cc_a = cc; ty->a_out++;
            }
        }
        if (flag_rise_ns && !*flag_rise_ns) {
            pthread_mutex_lock(&m->src[0].lock);
            if (mux_src_overload(&m->src[0], t, NULL)) *flag_rise_ns = t;
            pthread_mutex_unlock(&m->src[0].lock);
        }
    }
}

int main(void) {
    static Mux m;
    mux_init(&m);
    m.enabled = 1; m.n_src = 1; m.src[0].enabled = 1;
    snprintf(m.src[0].kind, sizeof(m.src[0].kind), "udp");
    m.muxrate_bps = 1510000;                            // QPSK 1/2 GI 1/32 at 2 MHz
    const double out_pps = m.muxrate_bps / 1504.0;      // ~1004 packets/s
    MuxSource* s = &m.src[0];
    Tally ty;
    memset(&ty, 0, sizeof(ty));
    ty.last_cc_v = ty.last_cc_a = -1;
    const int64_t S = 1000000000LL;
    int64_t t0 = mux_now_ns();                           // status JSON compares against the real clock

    // phase 1: 700 + 100 packets/s into ~1004: fits
    run(&m, &ty, t0, t0 + 5 * S, 700, 100, out_pps, NULL);
    CHECK(s->ovf_pkts == 0 && s->drop_pkts == 0, "phase 1: drops with an input that fits (ovf %llu, drop %llu)",
          (unsigned long long)s->ovf_pkts, (unsigned long long)s->drop_pkts);
    CHECK(!mux_src_overload(s, t0 + 5 * S, NULL), "phase 1: overload flag set");
    CHECK(ty.v_out > 3000 && ty.a_out > 400, "phase 1: media not forwarded (v %llu a %llu)",
          (unsigned long long)ty.v_out, (unsigned long long)ty.a_out);

    // phase 2: the bench case of issue 13, 4226 payload packets/s (64-QAM 7/8 less 20 % null) into ~1004
    int64_t rise = 0;
    run(&m, &ty, t0 + 5 * S, t0 + 25 * S, 4000, 226, out_pps, &rise);
    uint64_t es_drops = 0, es_out = 0;
    for (int k = 0; k < s->n_es; ++k) { es_drops += s->es[k].drop_pkts; es_out += s->es[k].out_pkts; }
    uint64_t in_media = ty.v_in + ty.a_in;
    printf("phase 2: in %llu, out %llu, overflow drops %llu (video %llu, audio %llu), queued %d, episodes %llu\n",
           (unsigned long long)in_media, (unsigned long long)es_out, (unsigned long long)s->ovf_pkts,
           (unsigned long long)s->es[0].drop_pkts, (unsigned long long)s->es[1].drop_pkts, s->q_count,
           (unsigned long long)s->ovf_episodes);
    CHECK(in_media == es_out + s->ovf_pkts + (uint64_t)s->q_count, "phase 2: in %llu != out %llu + dropped %llu + queued %d",
          (unsigned long long)in_media, (unsigned long long)es_out, (unsigned long long)s->ovf_pkts, s->q_count);
    CHECK(es_drops + s->ovf_other_pkts == s->ovf_pkts, "phase 2: per-stream drops %llu + other %llu != %llu",
          (unsigned long long)es_drops, (unsigned long long)s->ovf_other_pkts, (unsigned long long)s->ovf_pkts);
    CHECK(s->drop_pkts == s->ovf_pkts, "phase 2: drop_pkts %llu != overflow %llu", (unsigned long long)s->drop_pkts,
          (unsigned long long)s->ovf_pkts);
    CHECK(s->ovf_pkts > in_media / 2, "phase 2: too few drops for a 4x overload");
    CHECK(s->ovf_episodes == 1, "phase 2: %llu episodes, expected 1", (unsigned long long)s->ovf_episodes);
    double rise_s = (double)(rise - (t0 + 5 * S)) * 1e-9;
    printf("phase 2: overload flag rose %.2f s into the overload\n", rise_s);
    CHECK(rise && rise_s >= 3.0 && rise_s < 4.5, "phase 2: flag rose at %.2f s (expected 3.0 .. 4.5)", rise_s);
    CHECK(ty.cc_err == 0, "output continuity errors: %llu (the mux restamps, so there are none)", (unsigned long long)ty.cc_err);
    {
        static char js[16384];
        mux_status_json(&m, js, sizeof(js));
        CHECK(strstr(js, "\"overload\":true") != NULL, "status JSON: no overload:true");
        CHECK(strstr(js, "\"overflow_drops\":") && strstr(js, "\"drop_pkts\":") && strstr(js, "\"overload_s\":"),
              "status JSON: counters missing");
        double secs = 0; uint64_t drops = 0;
        CHECK(mux_overload_get(&m, 0, &secs, &drops) && drops == s->ovf_pkts && secs > 15.0,
              "mux_overload_get: on with %.1f s, %llu drops", secs, (unsigned long long)drops);
    }

    // phase 3: fits again; the queue backlog drains or is shed within the first second
    uint64_t ovf2 = s->ovf_pkts;
    run(&m, &ty, t0 + 25 * S, t0 + 26 * S, 700, 100, out_pps, NULL);
    uint64_t ovf3 = s->ovf_pkts;
    run(&m, &ty, t0 + 26 * S, t0 + 32 * S, 700, 100, out_pps, NULL);
    CHECK(s->ovf_pkts == ovf3, "phase 3: still dropping after the input fits again (%llu more)",
          (unsigned long long)(s->ovf_pkts - ovf3));
    CHECK(!mux_src_overload(s, t0 + 32 * S, NULL), "phase 3: overload flag still set 6 s after the last drop");
    CHECK(mux_src_overload(s, s->ovf_last_ns + MUX_OVF_GAP_NS, NULL) &&
          !mux_src_overload(s, s->ovf_last_ns + MUX_OVF_GAP_NS + 1, NULL), "phase 3: flag does not fall at the gap");
    printf("phase 3: %llu packets shed while the backlog cleared, none after\n", (unsigned long long)(ovf3 - ovf2));

    printf(g_fail ? "tb_mux_overload: %d FAILED\n" : "tb_mux_overload: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
