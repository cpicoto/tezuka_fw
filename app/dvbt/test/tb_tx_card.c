// tb_tx_card.c - host test of the transmit test card (aux_card_slot(), aux_card_load_fit() in dvbt_aux.h)
// and of the signal watchdog (dvbt_tx_wd.h). No hardware.
//   ./tb_tx_card                        synthetic cards in /tmp
//   ./tb_tx_card CARD.ts BPS SEC OUT.ts plays a real card into a channel of BPS for SEC seconds, to OUT.ts
#include <math.h>
#include <unistd.h>
#include "../src/dvbt_aux.h"
#include "../src/dvbt_tx_wd.h"

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

// A constant-rate TS: video PID 0x641 with PCR (every 40 ms) and PES time stamps, payload_pct of the packets not null
static void make_card(const char* path, int bps, int payload_pct, double sec) {
    FILE* f = fopen(path, "wb");
    int n = (int)(sec * bps / 1504.0), cc = 0, acc = 0;
    double next_pcr = 0.0, next_pes = 0.0, fr = 1001.0 / 30000.0;
    for (int i = 0; f && i < n; ++i) {
        uint8_t p[188];
        double t = i * 1504.0 / bps;
        memset(p, 0xFF, sizeof(p));
        p[0] = 0x47;
        acc += payload_pct;
        if (acc < 100) { p[1] = 0x1F; p[2] = 0xFF; p[3] = 0x10; fwrite(p, 1, 188, f); continue; }
        acc -= 100;
        p[1] = 0x06; p[2] = 0x41; p[3] = (uint8_t)(0x10 | (cc++ & 15));
        if (t >= next_pcr) {
            p[3] |= 0x20; p[4] = 7; p[5] = 0x10;
            mux_pcr_set(p, (uint64_t)(t * 27e6 + 27e6));
            next_pcr = t + 0.04;
        } else if (t >= next_pes) {
            uint8_t* q = p + 4;
            p[1] |= 0x40;
            q[0] = 0; q[1] = 0; q[2] = 1; q[3] = 0xE0; q[4] = 0; q[5] = 0; q[6] = 0x80; q[7] = 0x80; q[8] = 5;
            uint64_t pts = (uint64_t)llround((next_pes + 1.7) * 90000.0);
            q[9] = (uint8_t)(0x21 | ((pts >> 29) & 0x0E)); q[10] = (uint8_t)(pts >> 22); q[11] = (uint8_t)(1 | ((pts >> 14) & 0xFE));
            q[12] = (uint8_t)(pts >> 7); q[13] = (uint8_t)(1 | ((pts << 1) & 0xFE));
            next_pes += fr;
        }
        fwrite(p, 1, 188, f);
    }
    if (f) fclose(f);
}

// Play the card into a channel of bps: PCR exact for its position, counters and time stamps run on over the loops
static void play(AuxCard* c, int bps, double sec, FILE* out) {
    int64_t slots = (int64_t)(sec * bps / 1504.0), sent = 0, pcrs = 0;
    int cc[8192];
    double ofs = 0.0, err = 0.0, late = 0.0;
    uint64_t pts0 = 0;
    int pes = 0, pts_bad = 0, cc_bad = 0, seen_pcr = 0, vpid = -1;
    double lead_min = 1e9, lead_max = -1e9;
    memset(cc, -1, sizeof(cc));
    for (int64_t k = 0; k < slots; ++k) {
        uint8_t p[188];
        double t27 = (double)k * 1504.0 * 27e6 / bps;
        double behind = t27 - (double)aux_card_next_t27(c);
        if (!aux_card_slot(c, k, bps, p)) {
            memset(p, 0xFF, sizeof(p)); p[0] = 0x47; p[1] = 0x1F; p[3] = 0x10;
        } else {
            sent++;
            if (behind > late) late = behind;
            int pid = ((p[1] & 0x1F) << 8) | p[2];
            if (p[3] & 0x10) {
                if (cc[pid] >= 0 && ((cc[pid] + 1) & 15) != (p[3] & 15)) cc_bad++;
                cc[pid] = p[3] & 15;
            }
            uint64_t pcr;
            if (mux_pcr_get(p, &pcr)) {
                if (!seen_pcr) { ofs = (double)pcr - t27; seen_pcr = 1; }
                double e = fabs((double)pcr - t27 - ofs);
                if (e > err) err = e;
                pcrs++;
            }
            int dts, off = mux_pes_ts_offsets(p, &dts);
            if (off && p[off - 9 + 3] >= 0xE0 && p[off - 9 + 3] <= 0xEF && (vpid < 0 || vpid == pid)) {
                uint64_t v = mux_pes_ts_get(&p[off]);
                vpid = pid;
                if (pes && (v <= pts0 || v - pts0 > 9000)) pts_bad++;     // at most 100 ms longer at the loop point
                double lead = (double)v / 90.0 - (t27 + ofs) / 27000.0;
                if (seen_pcr && lead < lead_min) lead_min = lead;
                if (seen_pcr && lead > lead_max) lead_max = lead;
                pts0 = v; pes++;
            }
        }
        if (out) fwrite(p, 1, 188, out);
    }
    printf("%7d bit/s: card %.0f kbit/s, %lld loops, %lld of %lld packets, PCR error <= %.0f ns, sent at most %.1f ms late, "
           "PTS ahead of PCR %.0f..%.0f ms\n", bps, c->kbps, (long long)c->loop, (long long)sent, (long long)slots, err * 1000.0 / 27.0,
           late / 27000.0, lead_min, lead_max);
    CHECK(c->loop >= 2, "only %lld loops", (long long)c->loop);
    CHECK(err <= 3.0, "PCR off by %.0f ticks", err);
    CHECK(pcrs > 10 && pes > 10, "%lld PCRs, %d PES", (long long)pcrs, pes);
    CHECK(cc_bad == 0, "%d continuity errors", cc_bad);
    CHECK(pts_bad == 0, "%d jumps in the PTS", pts_bad);
    CHECK(lead_min > 100.0, "PTS only %.0f ms after the PCR", lead_min);
}

int main(int argc, char** argv) {
    static AuxCard c;
    char used[540];
    if (argc == 5) {
        int rc = aux_card_load_fit(&c, argv[1], atoi(argv[2]), used, sizeof(used));
        printf("load %d, %s\n", rc, used);
        if (rc != 0) return rc == 1 ? 3 : 2;
        FILE* o = fopen(argv[4], "wb");
        if (!o) return 2;
        play(&c, atoi(argv[2]), atof(argv[3]), o);
        fclose(o);
        return g_fail ? 1 : 0;
    }
    char dir[] = "/tmp/tb_tx_card_XXXXXX", a[64], b[64], d[64];
    if (!mkdtemp(dir)) return 2;
    snprintf(a, sizeof(a), "%s/test_x.ts", dir);
    snprintf(b, sizeof(b), "%s/test_x_1000k.ts", dir);
    snprintf(d, sizeof(d), "%s/test_x_500k.ts", dir);
    make_card(a, 2010000, 80, 10.01);
    // the rates of real modes: DVB-T 2 MHz, 6 MHz and 8 MHz 64-QAM 7/8, DVB-T2 1.7 MHz 16-QAM 2/3
    const int rates[] = {1990588, 5971764, 31668449, 3025000};
    for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i) {
        CHECK(aux_card_load_fit(&c, a, rates[i], used, sizeof(used)) == 0 && strcmp(used, a) == 0, "%d: the card itself fits", rates[i]);
        play(&c, rates[i], 35.0, NULL);
    }
    // DVB-T2 1.7 MHz QPSK 2/3 carries 1509291: no smaller card, then the largest that fits
    CHECK(aux_card_load_fit(&c, a, 1509291, used, sizeof(used)) == 1 && c.kbps > 1500.0, "a card that does not fit is refused");
    make_card(b, 1000000, 85, 10.01);
    make_card(d, 500000, 85, 10.01);
    CHECK(aux_card_load_fit(&c, a, 1509291, used, sizeof(used)) == 0 && strcmp(used, b) == 0, "1.7 MHz: took %s", used);
    play(&c, 1509291, 35.0, NULL);
    CHECK(aux_card_load_fit(&c, a, 622058, used, sizeof(used)) == 0 && strcmp(used, d) == 0, "1 MHz: took %s", used);
    play(&c, 622058, 35.0, NULL);
    CHECK(aux_card_load_fit(&c, a, 300000, used, sizeof(used)) == 1, "300 kbit/s: nothing fits");
    CHECK(aux_card_load_fit(&c, "/nonexistent/x.ts", 2000000, used, sizeof(used)) < 0, "no such file");
    // the list for the pages: one entry per card, not its other versions; the codec comes from the PMT
    char js[1024], want[1024], e[64], txt[64];
    snprintf(e, sizeof(e), "%s/test_a_hevc.ts", dir);
    snprintf(txt, sizeof(txt), "%s/test_b.txt", dir);
    FILE *fi = fopen("assets/aux_testcard_hevc.ts", "rb"), *fo = fopen(e, "wb");
    if (fi && fo) for (int ch; (ch = fgetc(fi)) != EOF;) fputc(ch, fo);
    if (fi) fclose(fi);
    if (fo) fclose(fo);
    if ((fo = fopen(txt, "wb"))) fclose(fo);
    snprintf(want, sizeof(want), "[{\"name\":\"test_a_hevc\",\"source\":\"file:%s\",\"codec\":\"hevc\"},"
             "{\"name\":\"test_x\",\"source\":\"file:%s\",\"codec\":\"unknown\"}]", e, a);
    aux_cards_json(dir, js, sizeof(js));
    CHECK(strcmp(js, want) == 0, "card list %s", js);
    aux_cards_json(dir, js, 120);
    CHECK(js[0] == '[' && js[strlen(js) - 1] == ']' && !strstr(js, "test_x"), "card list in a short buffer: %s", js);
    aux_cards_json("/nonexistent", js, sizeof(js));
    CHECK(strcmp(js, "[]") == 0, "no directory: %s", js);
    CHECK(aux_card_version("test_x_1000k.ts") == 1000 && aux_card_version("test_2.ts") == 0 && aux_card_version("test_a_hevc.ts") == 0, "versions");
    const struct { const char* f; int vc; } as[] = {{"assets/aux_testcard.ts", VC_H264}, {"assets/aux_testcard_hevc.ts", VC_HEVC}};
    for (int i = 0; i < 2; ++i) {
        CHECK(aux_card_codec(as[i].f) == as[i].vc, "%s: codec %d", as[i].f, aux_card_codec(as[i].f));
        CHECK(aux_card_load(&c, as[i].f) == 0 && c.kbps < 200.0 && c.period27 == 120LL * 1001 * 900, "%s: %.0f kbit/s, loop %lld", as[i].f,
              c.kbps, (long long)c.period27);
        play(&c, 1990588, 20.0, NULL);
    }
    aux_card_free(&c);
    unlink(a); unlink(b); unlink(d); unlink(e); unlink(txt); rmdir(dir);

    // watchdog: counting, stopped, never started, counter back at 0 after a reset
    TxStallWd w = {0, 0.0, 0};
    double t = 100.0;
    uint32_t n = 0;
    int hit = 0;
    for (int i = 0; i < 1000; ++i, t += 0.01) { n += 9; hit += tx_stall_check(&w, n, t); }
    CHECK(hit == 0, "watchdog trips on a running modulator");
    double t_stop = t, t_hit = 0.0;
    for (int i = 0; i < 200 && t_hit == 0.0; ++i, t += 0.05) if (tx_stall_check(&w, n, t)) t_hit = t;
    CHECK(t_hit > t_stop + 0.3 && t_hit < t_stop + 0.7, "watchdog after %.2f s", t_hit - t_stop);
    memset(&w, 0, sizeof(w));
    t_hit = 0.0; t_stop = t;
    for (int i = 0; i < 200 && t_hit == 0.0; ++i, t += 0.05) if (tx_stall_check(&w, 0, t)) t_hit = t;
    CHECK(t_hit > t_stop + 2.9 && t_hit < t_stop + 3.2, "watchdog at the start after %.2f s", t_hit - t_stop);
    w.syms = 0xFFFFFFF0u; w.t = t; w.armed = 1;
    CHECK(tx_stall_check(&w, 5, t + 0.4) == 0 && tx_stall_check(&w, 14, t + 0.8) == 0, "counter wrap");

    printf(g_fail ? "tb_tx_card: %d FAILED\n" : "tb_tx_card: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
