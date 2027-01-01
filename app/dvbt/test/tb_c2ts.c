// tb_c2ts.c - host check of the Codec 2 stream (dvbt_c2ts.h) and of its way through the multiplexer at 12.5 kHz.
//
// The codec frames are made up (numbered bits), so this needs no libcodec2; test/codec2.sh checks the program with it.
// 1. Every mode: each byte of the units against doc/dvbt_codec2_voice.md, read back here with code of its own.
// 2. The multiplexer at the rate of the slowest 12.5 kHz mode that carries 3200 bit/s (DVB-T2 QPSK 1/2, GI 1/8),
//    taking the packets of a T2 frame at once, 5 s apart: every unit must come out, unchanged and in order, in a service
//    whose PMT names Codec 2, and with its PTS ahead of the PCR.
// Build and run: make -C app/dvbt test
//
// tb_c2ts <in.ts> <out.ts> [bit/s] [packets at a time] sends a file of dvbt_c2enc through that multiplexer instead.
#include "../src/dvbt_mux.h"
#include "../src/dvbt_c2ts.h"

#define RATE_12K5  5582.0                // bit/s, and packets in a T2 frame (18.5)
#define BURST_12K5 19

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define MAXP 60000
static uint8_t g_in[MAXP][188], g_out[MAXP][188];
static int g_n;
static void keep(void* arg, const uint8_t* p) { (void)arg; if (g_n < MAXP) memcpy(g_in[g_n++], p, 188); }

static int pid_of(const uint8_t* p) { return ((p[1] & 0x1F) << 8) | p[2]; }

static int bit_of(uint32_t frame, int i) { return (int)(((frame * 2654435761u) >> ((unsigned)i % 32)) ^ (frame >> ((unsigned)i % 7)) ^ (unsigned)i) & 1; }

static void made_up(C2Ts* c, uint32_t n) {
    uint8_t b[8] = {0};
    for (int i = 0; i < c->mode->bits; i++) if (bit_of(n, i)) b[i / 8] |= (uint8_t)(128 >> i % 8);
    c2_frame(c, b);
}

// One unit, as a receiver reads it. Returns its number of frames, or -1.
static int read_unit(const uint8_t* p, const C2Mode* m, uint64_t call, int flags, uint32_t first) {
    static const uint8_t pes[9] = {0, 0, 1, 0xBD, 0, 178, 0x84, 0x80, 5};
    const uint8_t* u = p + 18;
    if (p[0] != 0x47 || !(p[1] & 0x40) || (p[3] & 0x30) != 0x10 || memcmp(p + 4, pes, 9)) return -1;
    if (u[0] != (0x10 | flags) || u[1] != m->number || u[3] || !u[2] || u[2] > m->frames) return -1;
    if (((uint32_t)u[4] << 24 | (uint32_t)u[5] << 16 | (uint32_t)u[6] << 8 | u[7]) != first) return -1;
    uint64_t v = 0;
    for (int i = 8; i < 14; i++) v = v << 8 | u[i];
    if (v != call) return -1;
    int k = 0;
    for (int f = 0; f < u[2]; f++) for (int i = 0; i < m->bits; i++, k++)
        if (((u[14 + k / 8] >> (7 - k % 8)) & 1) != bit_of(first + (uint32_t)f, i)) return -1;
    for (; k < 156 * 8; k++) if ((u[14 + k / 8] >> (7 - k % 8)) & 1) return -1;
    return u[2];
}

static void format(void) {
    static const char* const names[] = {"3200", "2400", "1600", "1400", "1300", "1200", "700C"};
    int test;
    CHECK(c2_call("W1AW", &test) == 1474743 && !test, "W1AW is %llu", (unsigned long long)c2_call("W1AW", &test));
    CHECK(c2_call("w1aw_TEST", &test) == 1474743 && test, "W1AW_TEST");
    CHECK(c2_call("A", &test) == 1 && c2_call("0", &test) == 27 && c2_call("-", &test) == 37 && c2_call("/", &test) == 38 &&
          c2_call(".", &test) == 39 && c2_call(" A", &test) == 40 && c2_call("", &test) == 0, "the characters");
    CHECK(c2_call(".........", &test) == 262143999999999ULL && c2_call("ABCDEFGHIJ", &test) == 0 && c2_call("A_B", &test) == 0, "the limits");
    for (int i = 0; i < 7; i++) {
        const C2Mode* m = c2_mode(names[i]);
        CHECK(m && m->frames == 156 * 8 / m->bits, "%s: %d frames", names[i], m->frames);
        for (int total = m->frames - 1; total <= 2 * m->frames + 1; total++) {        // also a last unit that is just full
            static C2Ts c;
            g_n = 0;
            c2_init(&c, keep, NULL);
            c2_begin(&c, m, "W1AW_TEST", 0x1FFFFF000ULL);                            // the PTS runs over 33 bits
            for (int n = 0; n < total; n++) made_up(&c, (uint32_t)n);
            c2_end(&c);
            c2_end(&c);                                                              // once more changes nothing
            int got = 0;
            for (int k = 0; k < g_n; k++) {
                int r = read_unit(g_in[k], m, 1474743, 5 | (k == g_n - 1 ? 2 : 0), (uint32_t)got), dts;
                uint64_t want = (0x1FFFFF000ULL + c2_lead_90k(m) + (uint64_t)got * (uint64_t)m->samples * 45 / 4) & 0x1FFFFFFFFULL;
                CHECK(r > 0, "%s: unit %d of %d frames is wrong", m->name, k, total);
                CHECK(mux_pes_ts_offsets(g_in[k], &dts) == 13 && mux_pes_ts_get(g_in[k] + 13) == want, "%s: PTS of unit %d", m->name, k);
                CHECK((g_in[k][3] & 15) == k % 16, "%s: counter", m->name);
                got += r;
            }
            CHECK(got == total && g_n == (total + m->frames - 1) / m->frames, "%s: %d of %d frames in %d units", m->name, got, total, g_n);
        }
    }
}

// g_in through the multiplexer as the input of service 1, at the times its own PCR gives, into g_out. Returns the packets.
static int mux_run(double rate, int burst, int services, double* lead_min, int* psi, uint64_t* drops) {
    static Mux m;
    mux_init(&m);
    m.enabled = 1; m.n_src = services; m.src[0].enabled = 1; m.src[1].enabled = services > 1;
    snprintf(m.src[0].kind, sizeof(m.src[0].kind), "main");
    snprintf(m.callsign, sizeof(m.callsign), "W1AW");
    m.muxrate_bps = (int)rate;
    const double pps = rate / 1504.0, burst_s = burst / pps, ahead = 0.58;      // as tb_mux_narrow.c
    mux_set_hold(&m, (int64_t)(1e9 * (burst_s * (1.0 + ahead) + MUX_NB_SI_SLOTS / pps)));
    const int64_t t0 = mux_now_ns();
    uint64_t first = 0, pcr;
    double at = 0, pcr_v = 0, pcr_t = -1;
    int64_t slot = 0;
    int n = 0, k = 0;
    *lead_min = 1e9; *psi = 0;
    for (double now = 0.5, end = 1e9; now < end; ) {
        for (; k < g_n; k++) {
            if (pid_of(g_in[k]) == C2_PID_PCR && mux_pcr_get(g_in[k], &pcr)) {
                if (!first) first = pcr;
                at = (double)(pcr - first) / 27e6;
            }
            if (at > now) break;
            mux_source_push(&m, 0, g_in[k], 1, t0 + (int64_t)(at * 1e9));
        }
        if (k == g_n && end > 1e8) end = now + 4 * burst_s + 20 / pps;
        for (int i = 0; i < burst && n < MAXP; i++) {
            uint8_t* p = g_out[n++];
            double ts = 0.53 + (double)slot++ / pps;
            int dts, po;
            mux_next(&m, p, t0 + (int64_t)(ts * 1e9), (time_t)1800000000);
            if (pid_of(p) != 0x1FFF && pid_of(p) != 0x642) ++*psi;
            if (mux_pcr_get(p, &pcr)) { pcr_t = ts; pcr_v = (double)pcr / 27e6; }
            if (pid_of(p) == 0x642 && pcr_t >= 0 && (po = mux_pes_ts_offsets(p, &dts)) > 0) {
                double lead = (double)mux_pes_ts_get(p + po) / 90000.0 - (pcr_v + ts - pcr_t);
                if (lead < *lead_min) *lead_min = lead;
            }
        }
        double t_next = 0.53 + (double)slot / pps - ahead * burst_s;
        if (t_next > now) now = t_next;
    }
    *drops = m.src[0].drop_pkts + (uint64_t)m.src[0].q_count;
    return n;
}

static int pmt_names_it(const uint8_t* p) {       // Codec 2 on 0x642, in the PMT of service 1 on 0x640
    static const uint8_t es[11] = {0x06, 0xE6, 0x42, 0xF0, 6, 5, 4, 'W', 'C', '2', 'A'};
    if (pid_of(p) != 0x640 || !(p[1] & 0x40)) return 0;
    for (int i = 5; i + 11 <= 188; i++) if (!memcmp(p + i, es, 11)) return 1;
    return 0;
}

static void through_mux(int services, int over_s, int overs) {
    static C2Ts c;
    const C2Mode* m = c2_mode("3200");
    double lead;
    const int talk = over_s * 50, per = talk + 500;
    int psi, pmt = 0, units = 0, next = 0, over = 0;
    uint64_t drops;
    g_n = 0;
    c2_init(&c, keep, NULL);
    for (int t = 0, f = 0; t < overs * per; t++) {                            // overs, with pauses of 10 s
        uint64_t t27 = 2700000000ULL + (uint64_t)t * 540000;
        if (t % 25 == 0) c2_tables(&c);
        if (t % 2 == 0) c2_pcr(&c, t27);
        if (t % per == 0) { c2_begin(&c, m, "W1AW", t27 / 300); f = 0; }
        if (t % per < talk) made_up(&c, (uint32_t)f++);
        if (t % per == talk) c2_end(&c);
    }
    int n = mux_run(RATE_12K5, BURST_12K5, services, &lead, &psi, &drops);
    for (int i = 0; i < n; i++) {
        pmt += pmt_names_it(g_out[i]);
        if (pid_of(g_out[i]) != 0x642) continue;
        int last = next + 19 >= talk, r = read_unit(g_out[i], m, 1474743, last ? 3 : 1, (uint32_t)next);
        CHECK(r > 0, "unit %d is missing or changed", units);
        units++;
        next += r;
        if (last) { CHECK(next == talk, "the over ends at %d", next); next = 0; over++; }
    }
    printf("12.5 kHz, DVB-T2 QPSK 1/2 GI 1/8, 3200 bit/s, %d services: %d units of %d overs of %d s, tables and PCR %.0f %%, PTS %.2f s ahead at least, PMT %d times\n",
           services, units, overs, over_s, 100.0 * psi / n, lead, pmt);
    CHECK(units == overs * ((talk + 18) / 19) && over == overs && !drops, "%d units, %d overs, %llu dropped", units, over, (unsigned long long)drops);
    CHECK(pmt > 5, "the PMT names Codec 2 %d times", pmt);
    CHECK(lead > 0.2, "PTS %.2f s ahead of the PCR", lead);
}

int main(int argc, char** argv) {
    if (argc > 2) {
        double lead;
        int psi;
        uint64_t drops;
        FILE *i = fopen(argv[1], "rb"), *o = fopen(argv[2], "wb");
        if (!i || !o) { perror("tb_c2ts"); return 2; }
        while (g_n < MAXP && fread(g_in[g_n], 188, 1, i) == 1) g_n++;
        int n = mux_run(argc > 3 ? atof(argv[3]) : RATE_12K5, argc > 4 ? atoi(argv[4]) : BURST_12K5, 1, &lead, &psi, &drops);
        size_t w = fwrite(g_out, 188, (size_t)n, o);
        printf("%d packets in, %d out, %llu dropped, PTS %.2f s ahead at least\n", g_n, n, (unsigned long long)drops, lead);
        return fclose(o) || (int)w != n || drops ? 1 : 0;
    }
    format();
    through_mux(1, 50, 2);
    through_mux(1, 174, 3);                                // as long as a program may talk
    through_mux(2, 174, 3);                                // with the tables of a second service, on by default
    printf(g_fail ? "tb_c2ts: %d FAILED\n" : "tb_c2ts: all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
