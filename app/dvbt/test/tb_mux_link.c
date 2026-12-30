// tb_mux_link.c - host check of the link audio (the board's AllStarLink node) in the multiplexer.
//
// MPEG-1 layer II frames, numbered, go in with mux_link_push() as asl_audio_thread does it, next to a local
// input and an aux input that are synthetic TS on clocks of their own. mux_next() runs at a fixed output
// rate, and its slot clock runs ahead of real time by an amount that changes, as in the transmitter.
// Checked in every phase: the streams in the PMT, that the audio frames come out whole and in order, their
// PTS against the PCR of the program, PCR spacing, continuity counters. Phases:
//   input + aux + link, aux + link, link only (it owns the clock), input + link, link stopped, overload,
//   and the narrow channels, which take their packets in bursts and long before the air (mux_set_hold).
// Build and run: make -C app/dvbt test
//
// tb_mux_link <in.mp2> <out.ts> instead sends the frames of a file through the multiplexer with nothing
// else on, for a look with a real decoder (tools/asl3/test_node_package.sh).
#include "../src/dvbt_mux.h"

#define MS 1000000LL
#define S  1000000000LL
#define FLEN 288                               // 96 kbit/s

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ---- inputs: a TS with video 0x100 (with the PCR, or the audio has it) and audio 0x101
typedef struct { int si, pcr_on_audio; int64_t clk; uint8_t cc[2][1]; uint8_t ccv, cca; double acc; int64_t psi, pcr; int n; } Src;

static void src_push(Mux* m, Src* g, const uint8_t* p, int64_t t) {
    if (g->si < 0) mux_aux_push(m, p, 1, t); else mux_source_push(m, g->si, p, 1, t);
}

static void src_ms(Mux* m, Src* g, int64_t t, int pps) {
    if (t >= g->psi) {
        uint8_t sec[256], pk[2][188];
        uint16_t sid = 1, pmt = 0x1000;
        size_t l = si_build_pat(sec, sizeof(sec), 1, 0, 0x10, 1, &sid, &pmt);
        if (si_section_to_ts(sec, l, 0, g->cc[0], pk, 2) == 1) src_push(m, g, pk[0], t);
        SiEs es[4];
        memset(es, 0, sizeof(es));
        es[0].stream_type = 0x1B; es[0].pid = 0x100;
        for (int k = 1; k < 4; ++k) { es[k].stream_type = 0x0F; es[k].pid = (uint16_t)(0x100 + k); }
        l = si_build_pmt(sec, sizeof(sec), 1, 0, g->pcr_on_audio ? 0x101 : 0x100, es, g->si < 0 ? 2 : 4);
        if (si_section_to_ts(sec, l, 0x1000, g->cc[1], pk, 2) == 1) src_push(m, g, pk[0], t);
        g->psi = t + 100 * MS;
    }
    for (g->acc += pps / 1000.0; g->acc >= 1; g->acc -= 1) {
        int audio = ++g->n % 8 == 0;
        uint8_t p[188], *cc = audio ? &g->cca : &g->ccv;
        memset(p, 0xAA, 188);
        p[0] = 0x47; p[1] = 0x01; p[2] = (uint8_t)audio; p[3] = (uint8_t)(0x10 | (*cc)++ % 16);
        if (audio == g->pcr_on_audio && t >= g->pcr) {
            g->pcr = t + 20 * MS;
            p[3] |= 0x20; p[4] = 7; p[5] = 0x10;
            mux_pcr_set(p, (uint64_t)((double)(t + g->clk) * 0.027));
        }
        src_push(m, g, p, t);
    }
}

static void make_frame(uint8_t* f, uint32_t seq) {
    for (int i = 0; i < FLEN; ++i) f[i] = (uint8_t)(seq * 7 + (uint32_t)i * 3);
    f[0] = 0xFF; f[1] = 0xFD; f[2] = 0x64; f[3] = 0;          // MPEG-1, layer II, 96 kbit/s, 48 kHz, stereo
    f[4] = (uint8_t)(seq >> 8); f[5] = (uint8_t)seq;
}

// ---- output
typedef struct {
    int      cc[8192];
    uint64_t cc_err, n[8192];
    uint16_t pid[12], pcr_pid; uint8_t type[12]; int np;       // PMT of service 1
    int      lang, disc;
    uint64_t pcr; int64_t pcr_t, pcr_gap; int have_pcr;
    uint8_t  pes[4096]; int len, need;
    int      frames, bad, lost; long seq;
    double   lead_min, lead_max;                              // PTS - PCR now, ms
    int      pts_n; uint64_t pts_last; int64_t pts_step_bad;
} Out;

static void phase(Out* o) {
    o->pcr_gap = 0; o->have_pcr = 0; o->frames = o->bad = o->lost = o->pts_n = 0; o->pts_step_bad = 0;
    o->lead_min = 1e9; o->lead_max = -1e9; o->seq = -1; o->len = 0; o->need = 0; o->cc_err = 0; o->disc = 0;
    memset(o->n, 0, sizeof(o->n));
}

static void out_audio(Out* o, const uint8_t* p, int64_t t) {
    int off = 4 + ((p[3] & 0x20) ? 1 + p[4] : 0);
    if (p[1] & 0x40) {
        if (o->need) o->bad++;                                // the last PES was cut short
        o->len = 0;
        o->need = 6 + ((p[off + 4] << 8) | p[off + 5]);
        int dts, po = mux_pes_ts_offsets(p, &dts);
        if (!po || p[off + 3] != 0xC0) { o->bad++; return; }
        uint64_t pts = mux_pes_ts_get(p + po);
        if (o->have_pcr) {
            double d = fmod((double)pts * 300 - ((double)o->pcr + (double)(t - o->pcr_t) * 0.027), MUX_PCR_WRAP);
            if (d < -MUX_PCR_WRAP / 2) d += MUX_PCR_WRAP;
            if (d > MUX_PCR_WRAP / 2) d -= MUX_PCR_WRAP;
            d /= 27000;
            if (d < o->lead_min) o->lead_min = d;
            if (d > o->lead_max) o->lead_max = d;
            int64_t st = (int64_t)((pts - o->pts_last) & 0x1FFFFFFFFULL) - 6480;      // three frames of 24 ms
            if (o->pts_n++ && (st > 90 || st < -90)) o->pts_step_bad++;
            o->pts_last = pts;
        }
    } else if (!o->need) return;
    int k = 188 - off;
    if (o->len + k > (int)sizeof(o->pes)) { o->bad++; o->need = 0; return; }
    memcpy(o->pes + o->len, p + off, (size_t)k);
    o->len += k;
    if (o->len < o->need) return;
    if (o->len != o->need || (o->need - 14) % FLEN) o->bad++;
    for (int i = 14; i + FLEN <= o->need; i += FLEN) {
        uint8_t f[FLEN];
        uint32_t seq = (uint32_t)((o->pes[i + 4] << 8) | o->pes[i + 5]);
        make_frame(f, seq);
        if (memcmp(f, o->pes + i, FLEN)) o->bad++;
        if (o->seq >= 0 && seq != (uint32_t)o->seq + 1) o->lost++;
        o->seq = seq;
        o->frames++;
    }
    o->need = 0;
}

static void out_pkt(Out* o, const uint8_t* p, int64_t t) {
    int pid = ((p[1] & 0x1F) << 8) | p[2];
    if (pid == 0x1FFF) return;
    o->n[pid]++;
    if (p[3] & 0x10) {
        if (o->cc[pid] >= 0 && (p[3] & 15) != ((o->cc[pid] + 1) & 15)) o->cc_err++;
        o->cc[pid] = p[3] & 15;
    }
    if (pid == 0x640 && (p[1] & 0x40)) {
        const uint8_t* s = p + 5;
        int end = 3 + (((s[1] & 15) << 8) | s[2]) - 4;
        o->pcr_pid = (uint16_t)(((s[8] & 0x1F) << 8) | s[9]);
        o->np = 0; o->lang = 0;
        for (int i = 12 + (((s[10] & 15) << 8) | s[11]); i + 5 <= end && o->np < 12;) {
            int dl = ((s[i + 3] & 15) << 8) | s[i + 4];
            o->type[o->np] = s[i];
            o->pid[o->np] = (uint16_t)(((s[i + 1] & 0x1F) << 8) | s[i + 2]);
            if (o->pid[o->np] == 0x645 && dl >= 6 && s[i + 5] == 0x0A && !memcmp(s + i + 7, "eng", 3)) o->lang = 1;
            o->np++;
            i += 5 + dl;
        }
    }
    uint64_t pcr;
    if (pid == o->pcr_pid && mux_pcr_get(p, &pcr)) {
        if (o->have_pcr && t - o->pcr_t > o->pcr_gap) o->pcr_gap = t - o->pcr_t;
        if (p[5] & 0x80) { o->disc++; o->pts_n = 0; }
        o->pcr = pcr; o->pcr_t = t; o->have_pcr = 1;
    }
    if (pid == 0x645 && (p[3] & 0x10) && o->np) {
        for (int k = 0; k < o->np; ++k) if (o->pid[k] == 0x645) { if (o->type[k] == 0x03) out_audio(o, p, t); return; }
        o->bad++;                                             // not in the PMT
    }
}

// The PMT lists exactly these streams, besides the data PID 0x643
static int has(const Out* o, int n, const uint16_t* pids) {
    int found = 0;
    for (int i = 0; i < n; ++i) for (int k = 0; k < o->np; ++k) if (o->pid[k] == pids[i]) found++;
    return found == n && o->np == n + 1;
}
#define HAS(o, ...) has(o, (int)(sizeof((uint16_t[]){__VA_ARGS__}) / 2), (uint16_t[]){__VA_ARGS__})

typedef struct { Mux* m; Out* o; Src *in, *aux; int link, pps_in, pps_aux; int64_t t, slot_t, lead; int64_t next_f; uint32_t seq; } Run;

static void run(Run* r, int64_t dur) {
    int64_t step = 1504 * S / r->m->muxrate_bps;
    for (int64_t end = r->t + dur; r->t < end; r->t += MS) {
        if (r->in) src_ms(r->m, r->in, r->t, r->pps_in);
        if (r->aux) src_ms(r->m, r->aux, r->t, r->pps_aux);
        if (r->link && r->t >= r->next_f) {
            uint8_t f[FLEN];
            if (r->t - r->next_f > S) r->next_f = r->t;
            make_frame(f, r->seq++);
            CHECK(mux_link_push(r->m, f, FLEN, r->t + (r->seq % 5) * 300000) == 0, "a frame was refused");
            r->next_f += MUX_LINK_FRAME_NS;
        }
        while (r->slot_t < r->t + r->lead) {
            uint8_t p[188];
            mux_next(r->m, p, r->slot_t, 0);
            out_pkt(r->o, p, r->slot_t);
            r->slot_t += step;
        }
    }
}

// The audio of a phase: whole frames, in order, in time
static void check_audio(const Out* o, const char* nm, int secs, int maxlost) {
    CHECK(o->frames >= secs * 1000 / 24 - 6 && !o->bad && o->lost <= maxlost, "%s: %d frames, %d bad, %d gaps", nm, o->frames, o->bad, o->lost);
    CHECK(o->lead_min > 30 && o->lead_max < 700, "%s: PTS - PCR %.0f..%.0f ms", nm, o->lead_min, o->lead_max);
    CHECK(!o->cc_err, "%s: %llu continuity errors", nm, (unsigned long long)o->cc_err);
    CHECK(o->pcr_gap > 0 && o->pcr_gap <= 40 * MS, "%s: PCR gap %.1f ms", nm, o->pcr_gap / 1e6);
    CHECK(o->lang, "%s: no language on 0x645", nm);
    printf("%s: %d frames, PTS - PCR %.0f..%.0f ms, PCR gap %.1f ms\n", nm, o->frames, o->lead_min, o->lead_max, o->pcr_gap / 1e6);
}

// A narrow channel: `burst` packets at a time, `ahead` bursts before the air, as in tb_mux_narrow.c
static void narrow(int bps, int burst, double ahead, int with_input, int carried) {
    static Mux m;
    static Out o;
    char nm[80];
    snprintf(nm, sizeof(nm), "narrow, %d bit/s, %d packets at a time, %s", bps, burst, with_input ? "input + link" : "link only");
    memset(&o, 0, sizeof(o));
    mux_init(&m);
    m.enabled = 1; m.n_src = 1; m.src[0].enabled = 1; m.muxrate_bps = bps;
    int64_t step = 1504 * S / bps, wait = (int64_t)(ahead * burst * (double)step);
    int64_t hold = burst * step + wait + MUX_NB_SI_SLOTS * step;
    mux_set_hold(&m, hold);
    for (int i = 0; i < 8192; ++i) o.cc[i] = -1;
    Src in = {.si = 0, .clk = 5000 * S};
    int64_t t0 = 1000 * S, slot = t0 + 30 * MS, nf = t0;
    uint32_t seq = 0;
    phase(&o);
    for (int64_t t = t0; t < t0 + 60 * S; t += MS) {
        if (t == t0 + 20 * S) phase(&o);
        if (with_input) src_ms(&m, &in, t, 20);
        if (t >= nf) {
            uint8_t f[FLEN];
            make_frame(f, seq++);
            mux_link_push(&m, f, FLEN, t);
            nf += MUX_LINK_FRAME_NS;
        }
        if (slot - wait > t) continue;                        // the transmitter's queue is full
        for (int i = 0; i < burst; ++i, slot += step) {
            uint8_t p[188];
            mux_next(&m, p, slot, 0);
            out_pkt(&o, p, slot);
        }
    }
    if (!carried) { CHECK(!o.n[0x645] && !m.lay_link, "%s: %llu audio packets in a channel too small for it", nm, (unsigned long long)o.n[0x645]); return; }
    printf("%s: %d frames, PTS - PCR %.0f..%.0f ms, hold %.0f ms, %llu dropped\n", nm, o.frames, o.lead_min, o.lead_max, (double)hold / 1e6, (unsigned long long)m.link.drop_pkts);
    CHECK(o.frames >= 40 * 1000 / 24 - 60 && !o.bad && !o.lost, "%s: %d frames, %d bad, %d gaps", nm, o.frames, o.bad, o.lost);
    CHECK(o.lead_min > 30 && o.lead_max < 700 + (double)hold / 1e6, "%s: PTS - PCR %.0f..%.0f ms", nm, o.lead_min, o.lead_max);
    CHECK(!o.pts_step_bad && !o.cc_err, "%s: %lld steps in the PTS, %llu continuity errors", nm, (long long)o.pts_step_bad, (unsigned long long)o.cc_err);
    CHECK(o.pcr_pid == (with_input ? 0x641 : 0x64E), "%s: PCR on 0x%x", nm, o.pcr_pid);
}

static int file_mode(const char* in, const char* out) {
    static Mux m;
    static uint8_t b[4 << 20];
    FILE *fi = fopen(in, "rb"), *fo = fopen(out, "wb");
    if (!fi || !fo) return 2;
    int n = (int)fread(b, 1, sizeof(b), fi), pos = 0, sent = 0;
    mux_init(&m);
    m.enabled = 1; m.n_src = MUX_MAX_SRC; m.src[0].enabled = 1; m.muxrate_bps = 2000000;
    int64_t t = 1000 * S, slot = t, nf = t;
    for (; pos < n || t < nf + S; t += MS) {
        if (pos < n && t >= nf) {
            int l = pos + 4 <= n ? 3 * (int[]){0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0}[b[pos + 2] >> 4] : 0;
            if (!l || pos + l > n || mux_link_push(&m, b + pos, l, t)) { printf("not a frame at byte %d\n", pos); return 1; }
            pos += l; sent++; nf += MUX_LINK_FRAME_NS;
        }
        for (; slot < t; slot += 1504 * S / m.muxrate_bps) {
            uint8_t p[188];
            mux_next(&m, p, slot, 0);
            if (fwrite(p, 1, 188, fo) != 188) return 2;
        }
    }
    printf("%d frames\n", sent);
    return fclose(fo) ? 2 : 0;
}

int main(int argc, char** argv) {
    if (argc == 3) return file_mode(argv[1], argv[2]);
    static Mux m;
    static Out o;
    mux_init(&m);
    m.enabled = 1; m.n_src = MUX_MAX_SRC; m.src[0].enabled = 1; m.muxrate_bps = 4000000;
    m.aux.enabled = 1;
    mux_reserve_aux(&m);
    for (int i = 0; i < 8192; ++i) o.cc[i] = -1;
    Src in = {.si = 0, .clk = 5000 * S}, aux = {.si = -1, .clk = 90000 * S};
    Run r = {.m = &m, .o = &o, .in = &in, .aux = &aux, .link = 1, .pps_in = 900, .pps_aux = 300,
             .t = 1000 * S, .slot_t = 1000 * S, .lead = 30 * MS};

    uint8_t f[FLEN];
    make_frame(f, 0);
    CHECK(mux_link_push(&m, f, FLEN - 1, r.t) < 0, "a short frame is taken");
    f[1] = 0xFB; CHECK(mux_link_push(&m, f, FLEN, r.t) < 0, "a layer III frame is taken");
    make_frame(f, 0); f[2] = 0x60; CHECK(mux_link_push(&m, f, FLEN, r.t) < 0, "a 44.1 kHz frame is taken");
    CHECK(!mux_link_running(&m.link, r.t) && m.link.bad_frames == 3, "refused frames count as audio");

    phase(&o); r.link = 0; run(&r, 3 * S);
    CHECK(HAS(&o, 0x641, 0x642, 0x646, 0x647, 0x644, 0x645) && o.type[5] == 0x0F, "no link: %d streams", o.np);

    r.link = 1; run(&r, 2 * S); phase(&o); run(&r, 6 * S);
    CHECK(HAS(&o, 0x641, 0x642, 0x646, 0x647, 0x644, 0x645) && o.pcr_pid == 0x641, "input + aux + link: %d streams, PCR 0x%x", o.np, o.pcr_pid);
    CHECK(o.n[0x644] > 1000 && o.n[0x641] > 4000, "input + aux + link: video is missing");
    check_audio(&o, "input + aux + link", 6, 0);

    // the slot clock gains 900 ms on real time and loses them again: the PTS follow in a few steps
    phase(&o);
    for (int k = 0; k < 90; ++k) { r.lead += 10 * MS; run(&r, 100 * MS); }
    check_audio(&o, "slot clock running ahead", 9, 0);
    CHECK(o.pts_step_bad >= 1 && o.pts_step_bad <= 8, "slot clock running ahead: %lld steps in the PTS", (long long)o.pts_step_bad);
    phase(&o); run(&r, 4 * S);
    check_audio(&o, "slot clock 930 ms ahead", 4, 0);
    CHECK(!o.pts_step_bad, "slot clock 930 ms ahead: %lld steps in the PTS", (long long)o.pts_step_bad);
    r.lead = 30 * MS; run(&r, 3 * S);

    r.in = NULL; run(&r, 3 * S); phase(&o); run(&r, 4 * S);
    CHECK(HAS(&o, 0x641, 0x645) && o.pcr_pid == 0x641 && m.lay_owner_aux, "aux + link: %d streams, PCR 0x%x", o.np, o.pcr_pid);
    check_audio(&o, "aux + link", 4, 0);

    aux.pcr_on_audio = 1; mux_aux_restart(&m, "test"); run(&r, 3 * S); phase(&o); run(&r, 4 * S);
    CHECK(HAS(&o, 0x641, 0x645) && o.pcr_pid == 0x64E, "aux with its PCR on the audio + link: %d streams, PCR 0x%x", o.np, o.pcr_pid);
    check_audio(&o, "aux with its PCR on the audio + link", 4, 0);

    r.aux = NULL; phase(&o); run(&r, 3 * S);
    CHECK(o.disc == 1, "the link audio takes the clock with %d discontinuity flags", o.disc);
    phase(&o); run(&r, 6 * S);
    CHECK(HAS(&o, 0x645) && o.pcr_pid == 0x64E && m.lay_owner_link, "link only: %d streams, PCR 0x%x", o.np, o.pcr_pid);
    check_audio(&o, "link only", 6, 0);
    CHECK(!o.pts_step_bad, "link only: %lld steps in the PTS", (long long)o.pts_step_bad);

    pthread_mutex_lock(&m.lock); m.aux.enabled = 0; mux_reserve_aux(&m); pthread_mutex_unlock(&m.lock);
    r.in = &in; phase(&o); run(&r, 3 * S);
    CHECK(o.disc >= 1, "the input takes the clock back without a discontinuity flag");
    phase(&o); run(&r, 4 * S);
    CHECK(HAS(&o, 0x641, 0x642, 0x646, 0x647, 0x645) && o.pcr_pid == 0x641, "input + link, aux input off: %d streams, PCR 0x%x", o.np, o.pcr_pid);
    check_audio(&o, "input + link, aux input off", 4, 0);

    int64_t sim = m.link.last_rx_ns;
    m.link.last_rx_ns = mux_now_ns();            // the status asks the real clock, everything else here runs on a simulated one
    static char js[16384];
    int jn = mux_status_json(&m, js, sizeof(js));
    m.link.last_rx_ns = sim;
    CHECK(jn > 0 && jn < (int)sizeof(js) && strstr(js, "\"link_audio\":{\"running\":true,\"on_air\":true"), "status: %s", js);

    r.link = 0; run(&r, 4 * S); phase(&o); run(&r, 2 * S);
    CHECK(HAS(&o, 0x641, 0x642, 0x644, 0x645) && o.type[3] == 0x0F && !o.cc_err && !m.lay_link, "link stopped: %d streams", o.np);

    // more input than output: the input has priority and the output is still sound; then the audio is back
    r.link = 1; r.pps_in = 3000; run(&r, 6 * S);
    uint64_t in0 = m.link.drop_pkts;
    phase(&o); run(&r, 3 * S);
    CHECK(o.n[0x645] < 40 && !o.cc_err, "overload: %llu audio packets, %llu continuity errors", (unsigned long long)o.n[0x645], (unsigned long long)o.cc_err);
    r.pps_in = 900; run(&r, 5 * S); phase(&o); run(&r, 4 * S);
    check_audio(&o, "after an overload", 4, 0);
    CHECK(m.link.drop_pkts > in0, "overload: nothing was dropped");

    // the multiplexer off: nothing of it is carried
    pthread_mutex_lock(&m.lock); m.enabled = 0; pthread_mutex_unlock(&m.lock);
    run(&r, 1 * S); phase(&o); run(&r, 1 * S);
    CHECK(!o.n[0x645] || !m.lay_link, "carried with the multiplexer off");

    // 333, 500 and 667 kHz: DVB-T2 QPSK 1/2 (a frame at a time) and DVB-T (a DMA block); a long DVB-T2 frame
    for (int in2 = 0; in2 < 2; ++in2) {
        narrow(179294, 23, 0.58, in2, 1);
        narrow(251300, 16, 3.0, in2, 1);
        narrow(358587, 23, 0.58, in2, 1);
        narrow(358587, 180, 0.58, in2, 1);
    }
    narrow(71314, 23, 0.58, 1, 0);

    if (g_fail) printf("tb_mux_link: %d of %d checks FAILED\n", g_fail, g_checks);
    else printf("tb_mux_link: all checks passed (%d checks)\n", g_checks);
    return g_fail ? 1 : 0;
}
