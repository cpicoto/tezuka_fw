// tb_slate.c - host check of the idle slate through the multiplexer (doc/dvbt_repeater.md, "Idle slate").
//
// Plays a slate file (made by dvbt_slate) through the aux input the way dvbt_tx_daemon does in netmode
// with no input, on a virtual clock, into the slowest output mode (2 MHz QPSK 1/2, 1.66 Mbit/s):
//   A. 70 s of slate (two loop points)   -> service 1 carries it on 0x641 (video) and 0x645 (audio), the
//                                           aux input loses nothing, the PCR runs on without a jump;
//   B. 10 s of a real input on source 0  -> the slate stops at once; the input takes 0x641 / 0x642;
//   C. the input stops                   -> after the unkey idle time (2 s) the slate is back on 0x641.
// Through all three the program clock on air runs on: no PCR jump, and every video PTS stays just ahead
// of the PCR. A jump at a switch freezes players such as mpegts.js on the old picture until they reconnect.
// The output TS is written for a decoder check (doc/dvbt_repeater_dev.md, "Host checks"):
//   tb_slate idle_slate.ts input.ts out.ts && ffmpeg -v error -i out.ts -f null -
// Without arguments it looks for idle_slate.ts and tb_input.ts in the current directory, and is skipped
// (exit 0) when they are not there.
#include "../src/dvbt_aux.h"

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define MUXRATE 1659000                                  // 2 MHz, QPSK 1/2, GI 1/4

typedef struct {
    int last_cc[8192];
    uint64_t pkts[8192], cc_err;
    char pmt[96];                                        // the last PMT of service 1: "1b:641 0f:645 ..."
    uint64_t pcr_jumps, pts_bad, pts_n;
    double last_pcr_s, last_pcr_t;
    double pts_lead_min, pts_lead_max;                   // video PTS - PCR (s)
} Tally;

static void tally(Tally* ty, const uint8_t* p, double t) {
    uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
    if (pid == 0x1FFF) return;
    ty->pkts[pid]++;
    if (p[3] & 0x10) {
        int cc = p[3] & 15;
        if (ty->last_cc[pid] >= 0 && cc != ((ty->last_cc[pid] + 1) & 15) && pid != 0x12 && pid != 0x14) ty->cc_err++;
        ty->last_cc[pid] = cc;
    }
    uint64_t pcr;
    if (mux_pcr_get(p, &pcr)) {                          // the PCR follows the output clock (no jump)
        double s = (double)pcr / 27e6;
        if (ty->last_pcr_t > 0) {
            double d = (s - ty->last_pcr_s) - (t - ty->last_pcr_t);
            if (fabs(d) > 0.010) ty->pcr_jumps++;
        }
        ty->last_pcr_s = s; ty->last_pcr_t = t;
    }
    int dts_off, pts_off;
    if (pid == MUX_MAIN_VPID && ty->last_pcr_t > 0 && (pts_off = mux_pes_ts_offsets(p, &dts_off)) != 0) {
        double pcr_now = ty->last_pcr_s + (t - ty->last_pcr_t);
        double lead = fmod((double)mux_pes_ts_get(p + pts_off) / 90000.0 - fmod(pcr_now, MUX_PTS_WRAP / 90000.0),
                           MUX_PTS_WRAP / 90000.0);
        if (lead > MUX_PTS_WRAP / 180000.0) lead -= MUX_PTS_WRAP / 90000.0;
        if (lead < -MUX_PTS_WRAP / 180000.0) lead += MUX_PTS_WRAP / 90000.0;
        if (!ty->pts_n || lead < ty->pts_lead_min) ty->pts_lead_min = lead;
        if (!ty->pts_n || lead > ty->pts_lead_max) ty->pts_lead_max = lead;
        ty->pts_n++;
        if (lead < -0.1 || lead > 3.0) ty->pts_bad++;
    }
    if (pid == MUX_MAIN_VPID - 1 && (p[1] & 0x40)) {     // PMT of service 1 (0x640)
        int o = 4 + ((p[3] & 0x20) ? 1 + p[4] : 0);
        o += 1 + p[o];
        const uint8_t* s = p + o;
        int slen = ((s[1] & 0x0F) << 8) | s[2];
        int j = 12 + (((s[10] & 0x0F) << 8) | s[11]);
        char buf[96] = "";
        size_t n = 0;
        while (j < 3 + slen - 4 && o + j + 5 <= 188 && n < sizeof(buf) - 12) {
            int ep = ((s[j + 1] & 0x1F) << 8) | s[j + 2];
            n += (size_t)snprintf(buf + n, sizeof(buf) - n, "%s%02x:%x", n ? " " : "", s[j], ep);
            j += 5 + (((s[j + 3] & 0x0F) << 8) | s[j + 4]);
        }
        snprintf(ty->pmt, sizeof(ty->pmt), "%s", buf);
    }
}

typedef enum { PLAY_SLATE, PLAY_INPUT, PLAY_NONE } Play;

// [t0, t1) on a 1 ms tick; the slate / input pumped like the daemon's threads, output at MUXRATE
static void run(Mux* m, Tally* ty, FILE* out, AuxCard* slate, AuxCard* in, Play play, int64_t t0, int64_t t1,
                int64_t vt0) {
    static double o_acc;
    for (int64_t t = t0; t < t1; t += 1000000) {
        if (play == PLAY_SLATE) aux_card_pump(slate, m, t);
        else if (play == PLAY_INPUT) aux_card_pump_src(in, m, t, 0);
        o_acc += MUXRATE / 1504.0 * 1e-3;
        while (o_acc >= 1.0) {
            uint8_t p[188];
            mux_next(m, p, t, (time_t)1800000000);
            tally(ty, p, (double)(t - vt0) / 1e9);
            if (out) fwrite(p, 1, 188, out);
            o_acc -= 1.0;
        }
    }
}

static void slate_set(Mux* m, int on) {
    pthread_mutex_lock(&m->lock);
    m->aux.slate_on = on;
    pthread_mutex_unlock(&m->lock);
    mux_aux_restart(m, on ? "slate" : "");
}

int main(int argc, char** argv) {
    const char* slate_path = argc > 1 ? argv[1] : "idle_slate.ts";
    const char* in_path = argc > 2 ? argv[2] : "tb_input.ts";
    const char* out_path = argc > 3 ? argv[3] : NULL;
    static AuxCard slate, in;
    if (aux_card_load(&slate, slate_path) != 0 || aux_card_load(&in, in_path) != 0) {
        printf("tb_slate: skipped (needs %s and %s; see the header comment)\n", slate_path, in_path);
        return 0;
    }
    printf("slate: %d pkts, loop %.3f s, %.0f kbps; input: %d pkts, %.0f kbps\n", slate.n, slate.period27 / 27e6,
           slate.kbps, in.n, in.kbps);
    CHECK(fabs(slate.period27 / 27e6 - 32.0) < 0.0005, "slate loop is %.4f s, expected exactly 32 s", slate.period27 / 27e6);
    CHECK(slate.kbps < MUXRATE / 1000.0 * 0.5, "slate takes %.0f kbps of %d", slate.kbps, MUXRATE / 1000);

    static Mux m;
    mux_init(&m);
    m.enabled = 1; m.n_src = MUX_MAX_SRC; m.muxrate_bps = MUXRATE;
    m.src[0].enabled = 1;
    snprintf(m.src[0].kind, sizeof(m.src[0].kind), "main");
    m.aux.enabled = 0;                                   // the slate turns the aux input on by itself
    snprintf(m.callsign, sizeof(m.callsign), "N0CALL");
    FILE* out = out_path ? fopen(out_path, "wb") : NULL;
    static Tally ty;
    for (int i = 0; i < 8192; ++i) ty.last_cc[i] = -1;
    const int64_t S = 1000000000LL;
    int64_t t0 = mux_now_ns();

    // A: slate only
    slate_set(&m, 1);
    run(&m, &ty, out, &slate, &in, PLAY_SLATE, t0, t0 + 70 * S, t0);
    printf("A slate:  PMT [%s], video %llu audio %llu pkts, aux drops %llu, cc errors %llu, PCR jumps %llu\n", ty.pmt,
           (unsigned long long)ty.pkts[0x641], (unsigned long long)ty.pkts[0x645],
           (unsigned long long)m.aux.s.drop_pkts, (unsigned long long)ty.cc_err, (unsigned long long)ty.pcr_jumps);
    CHECK(strcmp(ty.pmt, "1b:641 0f:645 05:643") == 0, "A: PMT of service 1 is [%s]", ty.pmt);
    CHECK(m.aux.s.ovf_pkts == 0, "A: the slate lost %llu packets in the slowest mode", (unsigned long long)m.aux.s.ovf_pkts);
    CHECK(ty.cc_err == 0, "A: %llu continuity errors", (unsigned long long)ty.cc_err);
    CHECK(ty.pcr_jumps == 0, "A: %llu PCR jumps across the loop points", (unsigned long long)ty.pcr_jumps);
    uint64_t a_v = ty.pkts[0x641];

    // B: a real input arrives: the slate stops (the daemon does it within 50 ms of the first packet)
    slate_set(&m, 0);
    run(&m, &ty, out, &slate, &in, PLAY_INPUT, t0 + 70 * S, t0 + 80 * S, t0);
    printf("B input:  PMT [%s], video %llu, input drops %llu\n", ty.pmt, (unsigned long long)(ty.pkts[0x641] - a_v),
           (unsigned long long)m.src[0].ovf_pkts);
    CHECK(strncmp(ty.pmt, "1b:641 0f:642", 13) == 0 && !strstr(ty.pmt, "645"), "B: PMT of service 1 is [%s]", ty.pmt);
    CHECK(m.src[0].ovf_pkts == 0, "B: the input lost %llu packets", (unsigned long long)m.src[0].ovf_pkts);
    CHECK(ty.pcr_jumps == 0, "B: %llu PCR jumps at the switch to the input", (unsigned long long)ty.pcr_jumps);
    CHECK(ty.pts_bad == 0, "B: %llu video PTS off the clock on air", (unsigned long long)ty.pts_bad);
    uint64_t b_a = ty.pkts[0x645];

    // C: the input stops; the slate comes back after the unkey idle time
    run(&m, &ty, out, &slate, &in, PLAY_NONE, t0 + 80 * S, t0 + 82 * S, t0);
    CHECK(ty.pkts[0x645] == b_a, "C: slate audio during the idle time");
    slate_set(&m, 1);
    aux_card_rewind(&slate);
    run(&m, &ty, out, &slate, &in, PLAY_SLATE, t0 + 82 * S, t0 + 92 * S, t0);
    printf("C slate:  PMT [%s], audio %llu pkts\n", ty.pmt, (unsigned long long)(ty.pkts[0x645] - b_a));
    CHECK(strcmp(ty.pmt, "1b:641 0f:645 05:643") == 0, "C: PMT of service 1 is [%s]", ty.pmt);
    CHECK(ty.pkts[0x645] - b_a > 300, "C: the slate audio did not come back");
    printf("clock:    PCR jumps %llu, video PTS - PCR %.2f .. %.2f s over %llu PES, %llu off\n",
           (unsigned long long)ty.pcr_jumps, ty.pts_lead_min, ty.pts_lead_max, (unsigned long long)ty.pts_n,
           (unsigned long long)ty.pts_bad);
    CHECK(ty.pcr_jumps == 0, "C: %llu PCR jumps at the switch back to the slate", (unsigned long long)ty.pcr_jumps);
    CHECK(ty.pts_bad == 0, "C: %llu video PTS off the clock on air", (unsigned long long)ty.pts_bad);
    if (out) fclose(out);
    printf(g_fail ? "tb_slate: %d FAILED\n" : "tb_slate: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
