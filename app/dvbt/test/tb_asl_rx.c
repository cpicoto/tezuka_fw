// tb_asl_rx.c - host check of dvbt_asl_rx.h: which sound of a received signal is offered to the AllStarLink node,
// and that the station's name that goes with it is never one from before the signal changed.
//
// tb_asl_rx <in.ts> <port> [<from byte>] instead plays a TS file at the speed of its sound's clock into 127.0.0.1:<port>,
// as dvbt_rx_daemon does, for tools/asl3/test_rx_audio.sh.
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "../src/dvbt_asl_rx.h"

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static char got_name[ASL_RX_NAME];               // of the last datagram
static int got_n, got_pkts, got_codec, got_fresh, named_pkts, sent;
static void take(void* ctx, const uint8_t* d, int len) {
    (void)ctx;
    CHECK(len >= ASL_RX_HDR && (len - ASL_RX_HDR) % 188 == 0 && !memcmp(d, "ASLR", 4), "datagram of %d bytes", len);
    strcpy(got_name, (const char*)d + 8);
    got_codec = d[4]; got_fresh = d[5]; got_pkts = (len - ASL_RX_HDR) / 188; got_n++;
    if (got_name[0]) named_pkts += got_pkts;
    sent += got_pkts;
}

static AslRxTap t;
static uint8_t cc_pat, cc_pmt, cc_sdt, cc_aud;

static void table(const uint8_t* s, size_t n, int pid, uint8_t* cc) {
    uint8_t p[8][188];
    int k = si_section_to_ts(s, n, (uint16_t)pid, cc, p, 8);
    CHECK(n && k, "table");
    for (int i = 0; i < k; i++) asl_rx_push(&t, p[i]);
}
static void pat(int sid) {
    uint8_t s[SI_MAX_SECTION];
    uint16_t sids[2] = {(uint16_t)sid, 900}, pids[2] = {0x100, 0x200};
    table(s, si_build_pat(s, sizeof(s), 1, 0, 0x10, 2, sids, pids), 0, &cc_pat);
}
static void pmt(int sid, int t1, int p1, int t2, int p2) {
    uint8_t s[SI_MAX_SECTION];
    SiEs es[3] = {{.stream_type = 0x1B, .pid = 0x101}, {.stream_type = (uint8_t)t1, .pid = (uint16_t)p1}, {.stream_type = (uint8_t)t2, .pid = (uint16_t)p2}};
    if (t1 == 6) { es[1].desc[0] = 0x0A; es[1].desc[1] = 4; es[1].desc[6] = 0x6A; es[1].desc[7] = 1; es[1].desc_len = 9; }
    table(s, si_build_pmt(s, sizeof(s), (unsigned)sid, 0, 0x101, es, 3), 0x100, &cc_pmt);
}
static size_t sdt_make(uint8_t* s, int sid, const char* name) {
    SiService v[6];
    memset(v, 0, sizeof(v));
    for (int i = 0; i < 6; i++) { v[i].sid = (uint16_t)(700 + i); strcpy(v[i].provider, "TEZUKA"); strcpy(v[i].name, "SOMEBODY ELSE"); }
    v[5].sid = (uint16_t)sid; snprintf(v[5].name, sizeof(v[5].name), "%s", name);     // in the third packet of three
    return si_build_sdt(s, SI_MAX_SECTION, 1, 1, 0, v, 6);
}
static void sdt(int sid, const char* name) {
    uint8_t s[SI_MAX_SECTION];
    table(s, sdt_make(s, sid, name), 0x11, &cc_sdt);
}
static int64_t clock90 = 1000;
static void sound(int pid, int n) {              // n packets, one PES packet every 4
    for (int i = 0; i < n; i++) {
        uint8_t p[188];
        memset(p, 0x55, sizeof(p));
        p[0] = 0x47; p[1] = (uint8_t)((i % 4 ? 0 : 0x40) | pid >> 8); p[2] = (uint8_t)pid; p[3] = (uint8_t)(0x10 | (cc_aud++ & 15));
        if (i % 4 == 0) {
            uint8_t h[14] = {0, 0, 1, 0xC0, 0, 0, 0x80, 0x80, 5, (uint8_t)(0x21 | (clock90 >> 30 & 7) << 1), (uint8_t)(clock90 >> 22),
                             (uint8_t)(1 | (clock90 >> 15 & 0x7F) << 1), (uint8_t)(clock90 >> 7), (uint8_t)(1 | (clock90 & 0x7F) << 1)};
            memcpy(p + 4, h, sizeof(h));
            clock90 += 2160;
        }
        asl_rx_push(&t, p);
    }
}
static void start(const char* name) {            // a station with sound on 0x102, and its name heard
    asl_rx_init(&t, take, NULL);
    pat(1); pmt(1, 3, 0x102, 0x0F, 0x103); sdt(1, name);
    sound(0x102, 13);
    named_pkts = 0;
}

static int play(const char* file, int port, long from) {
    FILE* f = fopen(file, "rb");
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (!f || fd < 0 || connect(fd, (struct sockaddr*)&a, sizeof(a)) || fseek(f, from, SEEK_SET)) return 2;
    extern void to_socket(void*, const uint8_t*, int);
    asl_rx_init(&t, to_socket, &fd);
    uint8_t p[188];
    int64_t first = -1;
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (fread(p, 188, 1, f) == 1) {
        int64_t before = t.pts;
        asl_rx_push(&t, p);
        if (t.pts < 0 || t.pts == before) continue;
        if (first < 0) first = t.pts;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t us = (t.pts - first) * 100 / 9 - ((now.tv_sec - t0.tv_sec) * 1000000LL + (now.tv_nsec - t0.tv_nsec) / 1000);
        if (us > 0) usleep((useconds_t)us);
    }
    return 0;
}
void to_socket(void* ctx, const uint8_t* d, int len);
void to_socket(void* ctx, const uint8_t* d, int len) { (void)!send(*(int*)ctx, d, (size_t)len, 0); }

int main(int argc, char** argv) {
    if (argc > 2) return play(argv[1], atoi(argv[2]), argc > 3 ? atol(argv[3]) / 188 * 188 : 0);

    // which sound
    asl_rx_init(&t, take, NULL);
    sound(0x102, 8);
    CHECK(!sent, "sound without tables");
    pat(1); pmt(1, 3, 0x102, 0x0F, 0x103);
    sound(0x103, 9); sound(0x101, 9);
    CHECK(!sent, "packets of other streams sent: %d", sent);
    cc_aud = 0; sound(0x102, 9);
    CHECK(sent == 8 && got_codec == ASL_RX_MPEG && !got_name[0], "%d packets, codec %d, name '%s'", sent, got_codec, got_name);
    sdt(1, "AD7NP LibreSDR-3A7F"); sound(0x102, 5);
    CHECK(!strcmp(got_name, "AD7NP LibreSDR-3A7F"), "name '%s'", got_name);
    static const struct { int type, pid, type2, want, codec; } S[] = {
        {0x0F, 0x102, 3, 0x102, ASL_RX_AAC}, {0x11, 0x102, 3, 0x102, ASL_RX_LATM}, {6, 0x102, 3, 0x102, ASL_RX_AC3}, {0x81, 0x102, 3, 0x102, ASL_RX_AC3},
        {3, 0x645, 4, 0x103, ASL_RX_MPEG},       // a repeater's AllStar sound is passed over
        {0x1B, 0x102, 5, -1, ASL_RX_NONE}};
    for (unsigned i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
        asl_rx_init(&t, take, NULL);
        pat(1); pmt(1, S[i].type, S[i].pid, S[i].type2, 0x103);
        CHECK(t.pid == S[i].want && t.codec == S[i].codec, "case %u: pid %x codec %d", i, t.pid, t.codec);
    }
    got_n = 0; pat(1);
    CHECK(got_n == 1 && got_codec == 0 && got_pkts == 0, "a signal without sound is reported");
    asl_rx_init(&t, take, NULL);
    pat(1); pmt(1, 3, 0x645, 0x1B, 0x103); sent = 0; sound(0x645, 20);
    CHECK(!sent, "PID 0x645 as the only sound: %d packets sent", sent);

    // whose name: every sign of another signal clears it until the next SDT
    start("AD7NP_SDR"); sound(0x102, 12); asl_rx_flush(&t, 0);
    CHECK(named_pkts >= 12 && !strcmp(got_name, "AD7NP_SDR") && !got_fresh, "steady: %d packets, '%s'", named_pkts, got_name);
    start("AD7NP"); asl_rx_flush(&t, 0); named_pkts = 0; cc_aud += 3; sound(0x102, 40);
    CHECK(!named_pkts, "packets missing: %d with the old name", named_pkts);
    sdt(1, "AD7NP"); sound(0x102, 8);
    CHECK(named_pkts && !strcmp(got_name, "AD7NP"), "and again after an SDT");
    for (int back = 0; back < 2; back++) {
        start("AD7NP"); while (cc_aud % 4) sound(0x102, 1);
        asl_rx_flush(&t, 0); named_pkts = 0; clock90 += back ? -90000 : 5 * 90000; sound(0x102, 40);
        CHECK(!named_pkts, "clock jump %d: %d with the old name", back, named_pkts);
    }
    start("AD7NP"); asl_rx_lost(&t); named_pkts = 0; pat(1); pmt(1, 3, 0x102, 0x0F, 0x103); sound(0x102, 40);
    CHECK(!named_pkts, "lock lost: %d with the old name", named_pkts);
    start("AD7NP"); pat(2); asl_rx_flush(&t, 0); named_pkts = 0; pmt(2, 3, 0x102, 0x0F, 0x103); sound(0x102, 40);
    CHECK(!named_pkts, "other program: %d with the old name", named_pkts);
    start("AD7NP"); pmt(1, 0x0F, 0x102, 3, 0x103); named_pkts = 0; sound(0x102, 40);
    CHECK(!named_pkts, "other codec: %d with the old name", named_pkts);
    start("AD7NP"); sdt(1, "K7XYZ"); named_pkts = 0; got_name[0] = 0; sound(0x102, 8);
    CHECK(!strcmp(got_name, "K7XYZ"), "new name at once: '%s'", got_name);
    start("AD7NP"); sdt(1, ""); sound(0x102, 8);
    CHECK(!got_name[0], "a name that became empty: '%s'", got_name);
    start("AD7NP"); sdt(5, "K7XYZ"); sound(0x102, 8);
    CHECK(!strcmp(got_name, "AD7NP"), "another program's name: '%s'", got_name);
    start(""); sound(0x102, 8);
    CHECK(!got_name[0], "no name");
    start("A\"B\\C"); sound(0x102, 8);
    CHECK(!strcmp(got_name, "ABC"), "characters that would need escaping: '%s'", got_name);

    // an SDT that is damaged, or of which a packet is missing, or that began before the change, names nobody
    for (int how = 0; how < 3; how++) {
        uint8_t s[SI_MAX_SECTION], p[8][188];
        start("");
        int k = si_section_to_ts(s, sdt_make(s, 1, "AD7NP"), 0x11, &cc_sdt, p, 8);
        CHECK(k == 3, "%d packets", k);
        if (how == 0) p[1][100] ^= 1;
        for (int i = 0; i < k; i++) {
            if (how == 1 && i == 1) continue;
            if (how == 2 && i == 1) { cc_aud += 5; sound(0x102, 1); }
            asl_rx_push(&t, p[i]);
        }
        sound(0x102, 12);
        CHECK(!got_name[0], "bad SDT %d gives '%s'", how, got_name);
    }

    // noise: whatever arrives, no crash and no name out of nothing
    srand(1);
    start("");
    named_pkts = 0;
    for (int i = 0; i < 300000; i++) {
        uint8_t p[188];
        static const int pids[] = {0, 0x11, 0x100, 0x102};
        for (int k = 0; k < 188; k++) p[k] = (uint8_t)rand();
        int pid = pids[rand() % 4];
        p[0] = 0x47; p[1] = (uint8_t)((rand() & 0x40) | pid >> 8); p[2] = (uint8_t)pid;
        if (i % 3) p[5] = (uint8_t)(rand() % 3);
        asl_rx_push(&t, p);
    }
    CHECK(!named_pkts, "noise gave a name");
    if (g_fail) printf("tb_asl_rx: %d of %d checks FAILED\n", g_fail, g_checks);
    else printf("tb_asl_rx: all checks passed (%d checks)\n", g_checks);
    return g_fail != 0;
}
