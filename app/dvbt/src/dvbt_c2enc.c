// dvbt_c2enc.c - voice for the narrow channels: Codec 2 at 700 to 3200 bit/s (doc/dvbt_codec2_voice.md)
//
//   paired program --(UDP, 20 ms of u-law a packet, with a session)--> here --(UDP, TS)--> multiplexer of dvbt_tx_daemon
//
// The packets are those of asl_voice, the AllStarLink voice (doc/allstar_voice.md). dvbt_tx_daemon opens and
// closes the sessions, for paired programs that may transmit. It takes the stream on a port of its own (dvbt_c2voice.h)
// that never keys the transmitter: talking here does not put the board on the air.
// While a session is open the stream runs with its tables and clock, also when nobody talks: a receiver keeps
// the program, and the voice follows at once.
//
// Usage: dvbt_c2enc [-p port] [-o port] [-s dir] [-l seconds] [-u user]
//   -p  port for the programs, on every address (15651)
//   -o  port on 127.0.0.1 where dvbt_tx_daemon takes the stream (15652)
//   -s  directory for codec2.sock, where dvbt_tx_daemon opens and closes sessions (/run/dvbt_c2)
//   -l  longest time a program may talk, in seconds (175)      -u  run as this user
// or, from files to a file (8 kHz, one channel, 16 bits: WAV, or raw samples), each file one press of the key:
//        dvbt_c2enc -t out.ts [-m mode] [-c callsign] in.wav ...
//
// Links libcodec2 (LGPL-2.1, https://github.com/drowe67/codec2), as a shared library in the images.
#include <arpa/inet.h>
#include <errno.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <codec2/codec2.h>

#include "dvbt_c2ts.h"

#define FRAME      160                           // 20 ms at 8 kHz
#define HDR        28                            // of a packet to or from a program
#define MS         1000000LL
#define TICK_NS    (20 * MS)
#define SESSIONS   4
#define IDLE_NS    (10000 * MS)                  // a session without packets ends
#define RELEASE_NS (300 * MS)                    // a talk button without packets counts as released
#define QUIET_TICKS 25                           // a packet to the program every 500 ms, or when its flags change
#define QUEUE      16                            // frames, 320 ms
#define START      3                             // ... that wait before the first is taken
#define GAP        5                             // lost packets that silence stands in for
#define TABLE_TICKS 25                           // tables every 500 ms
#define PCR_TICKS  2                             // clock every 40 ms

enum { TALK = 1 };                               // flags from a program
enum { KEYED = 2, TAKEN = 4, LIMIT = 8, UNKNOWN = 0x80 };       // flags to a program

static int die(const char* what) {
    fprintf(stderr, "dvbt_c2enc: %s: %s\n", what, strerror(errno));
    return 1;
}

// ---- samples to units

typedef struct {
    C2Ts           ts;
    struct CODEC2* c2;
    int16_t        pcm[320];
    int            have;
} Enc;

static int enc_begin(Enc* e, const C2Mode* m, const char* call, uint64_t t90) {
    if (!(e->c2 = codec2_create(m->number))) return -1;
    if (codec2_bits_per_frame(e->c2) != m->bits || codec2_samples_per_frame(e->c2) != m->samples) {   // another library
        codec2_destroy(e->c2);
        e->c2 = NULL;
        return -1;
    }
    e->have = 0;
    c2_begin(&e->ts, m, call, t90);
    return 0;
}

static void enc_pcm(Enc* e, const int16_t* s) {  // 20 ms
    memcpy(e->pcm + e->have, s, FRAME * sizeof(*s));
    e->have += FRAME;
    if (e->have < e->ts.mode->samples) return;
    uint8_t bits[8] = {0};
    codec2_encode(e->c2, bits, e->pcm);
    c2_frame(&e->ts, bits);
    e->have = 0;
}

static void enc_end(Enc* e) {
    static const int16_t quiet[FRAME];
    if (!e->c2) return;
    if (e->have) enc_pcm(e, quiet);
    c2_end(&e->ts);
    codec2_destroy(e->c2);
    e->c2 = NULL;
}

// ---- files

static void to_file(void* f, const uint8_t* p) { (void)!fwrite(p, 188, 1, (FILE*)f); }

// Leaves f at the first sample; *left is the number of bytes of samples. -1: not a file for us.
static int open_samples(FILE* f, long* left) {
    uint8_t h[12], c[16];
    size_t n = fread(h, 1, 12, f);
    *left = 0x7FFFFFFF;
    if (n < 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { rewind(f); return 0; }
    for (int ok = 0; fread(c, 1, 8, f) == 8; ) {
        uint32_t len = (uint32_t)c[4] | (uint32_t)c[5] << 8 | (uint32_t)c[6] << 16 | (uint32_t)c[7] << 24;
        if (len > 0x7FFFFFFE) return -1;
        if (!memcmp(c, "data", 4)) { *left = (long)len; return ok ? 0 : -1; }
        if (!memcmp(c, "fmt ", 4) && len >= 16) {
            if (fread(c, 1, 16, f) != 16) return -1;
            ok = c[0] == 1 && !c[1] && c[2] == 1 && !c[3] && c[4] == 0x40 && c[5] == 0x1F && !c[6] && !c[7] && c[14] == 16;
            len -= 16;
        }
        if (fseek(f, (long)(len + (len & 1)), SEEK_CUR)) return -1;
    }
    return -1;
}

static int files(const char* out, const C2Mode* m, const char* call, char** in, int n_in) {
    static Enc e;
    FILE* o = fopen(out, "wb");
    if (!o) return die(out);
    c2_init(&e.ts, to_file, o);
    FILE* f = NULL;
    long left = 0;
    int k = 0, pause = 50, rc = 0;               // 20 ms steps of tables and clock only: a second around each file
    for (int64_t t = 0; ; t++) {
        uint64_t t27 = 2700000000ULL + (uint64_t)t * 540000;
        if (t % TABLE_TICKS == 0) c2_tables(&e.ts);
        if (t % PCR_TICKS == 0) c2_pcr(&e.ts, t27);
        if (pause && --pause) continue;
        if (!f) {
            if (k == n_in) break;
            if (!(f = fopen(in[k], "rb"))) { rc = die(in[k]); break; }
            if (open_samples(f, &left)) { fprintf(stderr, "dvbt_c2enc: %s: 8 kHz, one channel, 16 bits needed\n", in[k]); rc = 1; break; }
            if (enc_begin(&e, m, call, t27 / 300)) { fprintf(stderr, "dvbt_c2enc: this libcodec2 has no mode %s\n", m->name); rc = 1; break; }
            k++;
        }
        uint8_t b[2 * FRAME];
        int16_t s[FRAME] = {0};
        size_t n = fread(b, 1, left < (long)sizeof(b) ? (size_t)left : sizeof(b), f);
        left -= (long)n;
        for (size_t i = 0; i + 1 < n; i += 2) s[i / 2] = (int16_t)(b[i] | b[i + 1] << 8);
        if (n > 1) enc_pcm(&e, s);
        if (n < sizeof(b)) { enc_end(&e); fclose(f); f = NULL; pause = 50; }
    }
    if (f) fclose(f);
    if (ferror(o) | fclose(o)) rc = die(out);
    return rc;
}

// ---- programs

typedef struct {
    int used, heard, talk, over, flags, tick;
    const C2Mode* mode;
    char call[32];
    uint8_t id[16];
    struct sockaddr_in to;
    uint32_t in, out;                            // packet numbers
    int64_t last, last_talk, since;
} Session;

static Session ses[SESSIONS];
static int talker = -1;                          // the session whose voice is sent
static int net, ts_out;
static int64_t limit_ns = 175000 * MS;
static Enc enc;
static int16_t queue[QUEUE][FRAME];
static int q_head, q_count, q_playing;

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static uint64_t clock27(int64_t ns) { return (uint64_t)(ns / 1000 * 27); }

static uint32_t rd32(const uint8_t* b) { return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; }
static void wr32(uint8_t* b, uint32_t v) { b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16); b[2] = (uint8_t)(v >> 8); b[3] = (uint8_t)v; }

static int16_t ulaw_in(uint8_t u) {
    u = (uint8_t)~u;
    int v = ((((u & 15) << 3) + 132) << ((u >> 4) & 7)) - 132;
    return (int16_t)(u & 0x80 ? -v : v);
}

static void q_reset(void) { q_head = q_count = q_playing = 0; }

static void q_put(const uint8_t* ulaw) {         // NULL: silence
    if (q_count == QUEUE) { q_head = (q_head + QUEUE - START) % QUEUE; q_count = START; }   // the sender's clock is faster
    int16_t* d = queue[(q_head + q_count++) % QUEUE];
    for (int i = 0; i < FRAME; i++) d[i] = ulaw ? ulaw_in(ulaw[i]) : 0;
}

static void to_net(void* arg, const uint8_t* p) {
    (void)arg;
    (void)!send(ts_out, p, 188, MSG_DONTWAIT);   // nobody listens while dvbt_tx_daemon is off: not an error
}

static void stop_talk(void) { enc_end(&enc); talker = -1; q_reset(); }

static void end_session(int i) {
    if (talker == i) stop_talk();
    memset(&ses[i], 0, sizeof(ses[i]));
}

static void to_program(Session* s) {
    uint8_t b[HDR] = "ASV1";
    b[4] = 2; b[5] = (uint8_t)s->flags;
    wr32(b + 8, ++s->out);
    memcpy(b + 12, s->id, 16);
    (void)!sendto(net, b, HDR, MSG_DONTWAIT, (struct sockaddr*)&s->to, sizeof(s->to));
    s->tick = 0;
}

static void from_program(uint8_t* b, ssize_t len, const struct sockaddr_in* from, int64_t now) {
    if ((len != HDR && len != HDR + FRAME) || memcmp(b, "ASV1", 4) || b[4] != 1) return;
    int i = 0;
    while (i < SESSIONS && !(ses[i].used && !memcmp(ses[i].id, b + 12, 16))) i++;
    if (i == SESSIONS) {                         // no longer than what came, so of no use to flood somebody
        b[4] = 2; b[5] = UNKNOWN;
        (void)!sendto(net, b, HDR, MSG_DONTWAIT, (const struct sockaddr*)from, sizeof(*from));
        return;
    }
    Session* s = &ses[i];
    uint32_t n = rd32(b + 8), step = n - s->in;
    if (s->heard && (step == 0 || step > 0x80000000u)) return;      // late or twice
    if (!s->heard) step = 1;
    s->in = n; s->heard = 1; s->last = now; s->to = *from;
    if (!(b[5] & TALK)) { s->talk = s->over = 0; return; }          // what waits in the queue is still sent
    s->last_talk = now;
    if (s->over) return;
    if (!s->talk) { s->talk = 1; s->since = now; step = 1; }
    if (talker < 0) { talker = i; q_reset(); step = 1; }
    if (talker != i || len == HDR) return;
    for (uint32_t k = 1; k < step && step <= GAP + 1; k++) q_put(NULL);
    q_put(b + HDR);
}

// ---- dvbt_tx_daemon: "OPEN <32 hex digits> <mode> <callsign>", "CLOSE <32 hex digits>"

static int hex16(const char* s, uint8_t* out) {
    for (int i = 0; i < 16; i++) {
        unsigned v;
        if (strspn(s + 2 * i, "0123456789abcdef") < 2 || sscanf(s + 2 * i, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    return 0;
}

static void control(int lis, int port, int64_t now) {
    char b[128] = "", r[64] = "WRONG", hex[33], mode[8], call[32] = "";
    uint8_t id[16];
    struct timeval tv = {0, 50000};
    int c = accept4(lis, NULL, NULL, SOCK_CLOEXEC);
    if (c < 0) return;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ssize_t n = recv(c, b, sizeof(b) - 1, 0);
    if (n > 0) b[n] = '\0';
    if (sscanf(b, "OPEN %32s %7s %31s", hex, mode, call) >= 2 && strlen(hex) == 32 && !hex16(hex, id) &&
        c2_mode(mode)) {
        int i = 0;
        while (i < SESSIONS && ses[i].used) i++;
        if (i == SESSIONS) strcpy(r, "BUSY");
        else {
            Session* s = &ses[i];
            memset(s, 0, sizeof(*s));
            s->used = 1; s->last = now; s->mode = c2_mode(mode);
            memcpy(s->id, id, 16);
            strcpy(s->call, call);
            snprintf(r, sizeof(r), "OK %d %d", port, (int)(limit_ns / 1000000000));
        }
    } else if (sscanf(b, "CLOSE %32s", hex) == 1 && strlen(hex) == 32 && !hex16(hex, id)) {
        for (int i = 0; i < SESSIONS; i++) if (ses[i].used && !memcmp(ses[i].id, id, 16)) end_session(i);
        strcpy(r, "OK");
    }
    (void)!send(c, r, strlen(r), MSG_NOSIGNAL);
    close(c);
}

// ---- every 20 ms

static void tick(int64_t now, unsigned n) {
    int open = 0;
    for (int i = 0; i < SESSIONS; i++) {
        Session* s = &ses[i];
        if (!s->used) continue;
        if (now - s->last > IDLE_NS) { end_session(i); continue; }
        open = 1;
        if (s->talk && now - s->last_talk > RELEASE_NS) s->talk = 0;
        if (s->talk && now - s->since > limit_ns) {
            s->talk = 0; s->over = 1;
            if (talker == i) q_reset();
        }
        if (s->over && now - s->last_talk > RELEASE_NS) s->over = 0;
    }
    if (!open) return;
    if (n % TABLE_TICKS == 0) c2_tables(&enc.ts);
    if (n % PCR_TICKS == 0) c2_pcr(&enc.ts, clock27(now));
    if (talker >= 0) {
        // After the button is released the rest of the queue is sent. While it is held an empty queue is a gap.
        static const int16_t quiet[FRAME];
        Session* s = &ses[talker];
        if (q_count >= START || !s->talk) q_playing = 1;
        if (!q_count && !s->talk) stop_talk();
        else if (q_playing) {
            if (!enc.c2 && enc_begin(&enc, s->mode, s->call, clock27(now) / 300)) stop_talk();
            else if (q_count) { enc_pcm(&enc, queue[q_head]); q_head = (q_head + 1) % QUEUE; q_count--; }
            else enc_pcm(&enc, quiet);
        }
    }
    for (int i = 0; i < SESSIONS; i++) {
        Session* s = &ses[i];
        if (!s->used || !s->heard) continue;
        int fl = (i == talker ? KEYED : 0) | (s->over ? LIMIT : 0) | (talker >= 0 && i != talker ? TAKEN : 0);
        int changed = fl != s->flags;
        s->flags = fl;
        if (changed || ++s->tick >= QUIET_TICKS) to_program(s);
    }
}

static int serve(int port, int ts_port, const char* dir, const char* user) {
    if (user) {
        struct passwd* p = getpwnam(user);
        if (!p) { fprintf(stderr, "dvbt_c2enc: no user %s\n", user); return 1; }
        if (mkdir(dir, 0700) && errno != EEXIST) return die(dir);
        if (chown(dir, p->pw_uid, p->pw_gid)) return die(dir);
        if (setgroups(0, NULL) || setgid(p->pw_gid) || setuid(p->pw_uid)) return die("cannot change user");
    }
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    net = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ts_out = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (net < 0 || ts_out < 0 || bind(net, (struct sockaddr*)&a, sizeof(a))) return die("port");
    a.sin_port = htons((uint16_t)ts_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(ts_out, (struct sockaddr*)&a, sizeof(a))) return die("port");
    struct sockaddr_un u = {.sun_family = AF_UNIX};
    int lis = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (snprintf(u.sun_path, sizeof(u.sun_path), "%s/codec2.sock", dir) >= (int)sizeof(u.sun_path)) return 2;
    unlink(u.sun_path);
    umask(077);                                  // root and this user
    if (lis < 0 || bind(lis, (struct sockaddr*)&u, sizeof(u)) || listen(lis, 4)) return die("codec2.sock");
    c2_init(&enc.ts, to_net, NULL);

    int64_t next = now_ns() + TICK_NS;
    for (unsigned n = 0;;) {
        int64_t now = now_ns(), left = next - now;
        if (left <= 0) {
            next = left < -10 * TICK_NS ? now + TICK_NS : next + TICK_NS;
            tick(now, n++);
            continue;
        }
        struct pollfd p[2] = {{.fd = net, .events = POLLIN}, {.fd = lis, .events = POLLIN}};
        if (poll(p, 2, (int)(left / MS) + 1) <= 0) continue;
        if (p[0].revents) {
            uint8_t b[2048];
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            ssize_t len = recvfrom(net, b, sizeof(b), MSG_DONTWAIT, (struct sockaddr*)&from, &fl);
            if (len > 0) from_program(b, len, &from, now);
        }
        if (p[1].revents) control(lis, port, now);
    }
}

int main(int argc, char** argv) {
    int port = 15651, ts_port = 15652, o;
    const char *user = NULL, *dir = "/run/dvbt_c2", *out = NULL, *call = "";
    const C2Mode* mode = c2_mode("3200");
    while ((o = getopt(argc, argv, "p:o:s:l:u:t:m:c:")) != -1) {
        if (o == 'p') port = atoi(optarg);
        else if (o == 'o') ts_port = atoi(optarg);
        else if (o == 's') dir = optarg;
        else if (o == 'l') limit_ns = atoi(optarg) * 1000000000LL;
        else if (o == 'u') user = optarg;
        else if (o == 't') out = optarg;
        else if (o == 'm') mode = c2_mode(optarg);
        else if (o == 'c') call = optarg;
        else return 2;
    }
    if (!mode) { fprintf(stderr, "dvbt_c2enc: modes are 3200 2400 1600 1400 1300 1200 700C\n"); return 2; }
    if (out) return optind < argc ? files(out, mode, call, argv + optind, argc - optind) : 2;
    return serve(port, ts_port, dir, user);
}
