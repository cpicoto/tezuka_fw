// asl_voice: paired programs as the microphone and loudspeaker of the AllStarLink node (doc/allstar_voice.md).
//
//   program <--(UDP, 20 ms of u-law a packet, with a session)--> here <--(chan_usrp: UDP, 8 kHz PCM)--> app_rpt
//
// Every packet sent to chan_usrp keys the node and goes out to all linked nodes. So there is one place that
// sends (say), and it is reached only
//   - for a session that dvbt_tx_daemon opened for a paired program that may transmit, while that program sends
//     packets with the talk flag: it ends when the flag goes, 300 ms after the last packet, and at the time limit;
//   - for sound of asl_dvbt_rx, which has a gate of its own, while no program talks.
// The sound of one program goes to the others here; the node does not send it back.
//
// Usage: asl_voice [-p port] [-i port] [-o port] [-b port] [-r port] [-s dir] [-l seconds] [-u user]
//   -p  port for the programs, on every address (15650)
//   -i  port chan_usrp sends to (15647)      -o  port chan_usrp listens on (15646)     these four on 127.0.0.1
//   -b  pass the node's sound on to asl_dvbt_bridge at this port (0: no)
//   -r  port asl_dvbt_rx sends to (0: none)
//   -s  directory for voice.sock, where dvbt_tx_daemon opens and closes sessions, and voice.status
//   -l  longest time a program may talk, in seconds (175)      -u  run as this user
#include <arpa/inet.h>
#include <errno.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define FRAME      160                           // 20 ms at 8 kHz
#define USRP_HDR   32                            // "USRP", then 32-bit big-endian: sequence, memory, keyup, talkgroup, type, ...
#define USRP_LEN   (USRP_HDR + 2 * FRAME)
#define HDR        28                            // of a packet to or from a program
#define TICK_NS    20000000LL
#define MS         1000000LL
#define SESSIONS   4
#define IDLE_NS    (10000 * MS)                  // a session without packets ends
#define RELEASE_NS (300 * MS)                    // a talk button without packets counts as released
#define QUIET_TICKS 25                           // without sound: a packet every 500 ms
#define QUEUE      16                            // frames, 320 ms
#define GAP        5                             // lost packets that silence stands in for

enum { TALK = 1 };                               // flags from a program
enum { SOUND = 1, KEYED = 2, TAKEN = 4, LIMIT = 8, UNKNOWN = 0x80 };    // flags to a program

typedef struct { int16_t f[QUEUE][FRAME]; int head, count, playing, start; } Queue;

static void q_reset(Queue* q) { q->head = q->count = q->playing = 0; }

static void q_put(Queue* q, const int16_t* s) {  // NULL: silence
    if (q->count == QUEUE) {                     // the sender's clock is faster, or packets came in a heap
        int drop = QUEUE - q->start;
        q->head = (q->head + drop) % QUEUE; q->count -= drop;
    }
    int16_t* d = q->f[(q->head + q->count++) % QUEUE];
    if (s) memcpy(d, s, sizeof(q->f[0])); else memset(d, 0, sizeof(q->f[0]));
}

// The next frame. NULL: there is none yet, or not enough to play without gaps.
static const int16_t* q_take(Queue* q) {
    if (q->count >= q->start) q->playing = 1;
    if (!q->count) q->playing = 0;
    if (!q->playing) return NULL;
    const int16_t* s = q->f[q->head];
    q->head = (q->head + 1) % QUEUE; q->count--;
    return s;
}

typedef struct {
    int used, heard, talk, over, flags, tick;
    uint8_t id[16];
    char name[32];
    struct sockaddr_in to;
    uint32_t in, out;                            // packet numbers
    int64_t last, last_talk, since;
} Session;

static Session ses[SESSIONS];
static int talker = -1;                          // the session whose voice is the node's
static Queue voice = {.start = 3}, node = {.start = 2};
static int net, usrp_out, bridge_out = -1;
static int64_t limit_ns = 175000 * MS;

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int die(const char* what) {
    fprintf(stderr, "asl_voice: %s: %s\n", what, strerror(errno));
    return 1;
}

static uint32_t rd32(const uint8_t* b) { return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; }
static void wr32(uint8_t* b, uint32_t v) { b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16); b[2] = (uint8_t)(v >> 8); b[3] = (uint8_t)v; }

// ---- G.711 u-law

static int16_t ulaw_in(uint8_t u) {
    u = (uint8_t)~u;
    int v = ((((u & 15) << 3) + 132) << ((u >> 4) & 7)) - 132;
    return (int16_t)(u & 0x80 ? -v : v);
}

static uint8_t ulaw_out(int v) {
    int sign = v < 0 ? 0x80 : 0, e = 7;
    if (v < 0) v = -v;
    if (v > 32635) v = 32635;
    v += 132;
    for (int m = 0x4000; e > 0 && !(v & m); m >>= 1) e--;
    return (uint8_t)~(sign | e << 4 | ((v >> (e + 3)) & 15));
}

// ---- to the node: the only place that sends

static void say(const int16_t* s) {              // NULL: silence, with the key down
    static uint32_t seq;
    uint8_t b[USRP_LEN] = "USRP";
    wr32(b + 4, ++seq);
    b[15] = 1;                                   // key down; type 0, voice
    for (int i = 0; s && i < FRAME; i++) { b[USRP_HDR + 2 * i] = (uint8_t)s[i]; b[USRP_HDR + 1 + 2 * i] = (uint8_t)((uint16_t)s[i] >> 8); }
    (void)!send(usrp_out, b, sizeof(b), 0);
}

static int is_voice(const uint8_t* b, ssize_t len) {
    return len == USRP_LEN && !memcmp(b, "USRP", 4) && rd32(b + 12) == 1 && rd32(b + 20) == 0;
}

static void pcm_of(const uint8_t* b, int16_t* s) {
    for (int i = 0; i < FRAME; i++) s[i] = (int16_t)(b[USRP_HDR + 2 * i] | b[USRP_HDR + 1 + 2 * i] << 8);
}

// Asterisk opens the port with the node's sound channel: before that nobody would hear a program.
static int node_ready(int port) {
    char line[256];
    unsigned p;
    int found = 0;
    FILE* f = fopen("/proc/net/udp", "r");
    if (!f) return 0;
    while (!found && fgets(line, sizeof(line), f))
        found = sscanf(line, " %*d: %*8x:%x", &p) == 1 && (int)p == port;
    fclose(f);
    return found;
}

// ---- programs

static void to_program(Session* s, const int16_t* pcm) {
    uint8_t b[HDR + FRAME] = "ASV1";
    b[4] = 2; b[5] = (uint8_t)s->flags;
    wr32(b + 8, ++s->out);
    memcpy(b + 12, s->id, 16);
    for (int i = 0; pcm && i < FRAME; i++) b[HDR + i] = ulaw_out(pcm[i]);
    (void)!sendto(net, b, pcm ? sizeof(b) : HDR, MSG_DONTWAIT, (struct sockaddr*)&s->to, sizeof(s->to));
    s->tick = 0;
}

static void end_session(int i) {
    if (talker == i) { talker = -1; q_reset(&voice); }
    memset(&ses[i], 0, sizeof(ses[i]));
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
    int talk = b[5] & TALK;
    if (!talk) { s->talk = s->over = 0; return; }                   // what waits in the queue is still played
    s->last_talk = now;
    if (s->over) return;
    if (!s->talk) { s->talk = 1; s->since = now; step = 1; }
    if (talker < 0) { talker = i; q_reset(&voice); step = 1; }
    if (talker != i || len == HDR) return;
    int16_t pcm[FRAME];
    for (uint32_t k = 1; k < step && step <= GAP + 1; k++) q_put(&voice, NULL);
    for (int k = 0; k < FRAME; k++) pcm[k] = ulaw_in(b[HDR + k]);
    q_put(&voice, pcm);
}

// ---- dvbt_tx_daemon: "OPEN <32 hex digits> <name>" and "CLOSE <32 hex digits>"

static int hex16(const char* s, uint8_t* out) {
    for (int i = 0; i < 16; i++) {
        unsigned v;
        if (strspn(s + 2 * i, "0123456789abcdef") < 2 || sscanf(s + 2 * i, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    return 0;
}

static void control(int lis, int port, int ready, int64_t now) {
    char b[128] = "", r[64] = "WRONG";
    uint8_t id[16];
    struct timeval tv = {0, 50000};
    int c = accept4(lis, NULL, NULL, SOCK_CLOEXEC);
    if (c < 0) return;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ssize_t n = recv(c, b, sizeof(b) - 1, 0);
    if (n > 0) b[n] = '\0';
    if (n > 38 && !strncmp(b, "OPEN ", 5) && !hex16(b + 5, id) && b[37] == ' ') {
        int i = 0;
        while (i < SESSIONS && ses[i].used) i++;
        if (!ready) strcpy(r, "STARTING");
        else if (i == SESSIONS) strcpy(r, "BUSY");
        else {
            Session* s = &ses[i];
            memset(s, 0, sizeof(*s));
            s->used = 1; s->last = now;
            memcpy(s->id, id, 16);
            snprintf(s->name, sizeof(s->name), "%.31s", b + 38);
            for (char* p = s->name; *p; p++) if (*p < ' ' || *p > '~') *p = ' ';
            snprintf(r, sizeof(r), "OK %d %d", port, (int)(limit_ns / 1000000000));
        }
    } else if (n == 38 && !strncmp(b, "CLOSE ", 6) && !hex16(b + 6, id)) {
        for (int i = 0; i < SESSIONS; i++) if (ses[i].used && !memcmp(ses[i].id, id, 16)) end_session(i);
        strcpy(r, "OK");
    }
    (void)!send(c, r, strlen(r), MSG_NOSIGNAL);
    close(c);
}

static void status(const char* dir) {
    static char last[128];
    char s[128], path[256], tmp[264];
    int n = 0;
    for (int i = 0; i < SESSIONS; i++) n += ses[i].used;
    snprintf(s, sizeof(s), "OPEN %d\nTALKER %s\n", n, talker >= 0 ? ses[talker].name : "");
    if (!strcmp(s, last)) return;
    snprintf(path, sizeof(path), "%s/voice.status", dir);
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    int ok = fputs(s, f) >= 0;
    if (fclose(f) == 0 && ok && rename(tmp, path) == 0) strcpy(last, s);
}

// ---- every 20 ms

static void tick(int ready, int64_t now, int other) {
    static int16_t own[FRAME], heard[FRAME], mix[FRAME];
    for (int i = 0; i < SESSIONS; i++) {
        Session* s = &ses[i];
        if (!s->used) continue;
        if (now - s->last > IDLE_NS) { end_session(i); continue; }
        if (s->talk && now - s->last_talk > RELEASE_NS) s->talk = 0;
        if (s->talk && now - s->since > limit_ns) {
            s->talk = 0; s->over = 1;
            if (talker == i) q_reset(&voice);
        }
        if (s->over && now - s->last_talk > RELEASE_NS) s->over = 0;
    }
    const int16_t *v = NULL, *h = NULL;
    if (talker >= 0) {
        // After the button is released the rest of the queue is played. While it is held an empty queue is a gap.
        if (!ses[talker].talk) voice.playing = 1;
        const int16_t* f = q_take(&voice);
        if (f) memcpy(own, f, sizeof(own));
        else if (ses[talker].talk) memset(own, 0, sizeof(own));
        else { talker = -1; q_reset(&voice); }
        if (talker >= 0) { v = own; say(v); }
    }
    const int16_t* f = q_take(&node);
    if (f) { memcpy(heard, f, sizeof(heard)); h = heard; }
    for (int i = 0; i < SESSIONS; i++) {
        Session* s = &ses[i];
        if (!s->used || !s->heard) continue;
        const int16_t* out = h;
        if (v && i != talker) {
            for (int k = 0; k < FRAME; k++) {
                int x = v[k] + (h ? h[k] : 0);
                mix[k] = (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
            }
            out = mix;
        }
        int fl = (out ? SOUND : 0) | (i == talker && ready ? KEYED : 0) | (s->over ? LIMIT : 0) |
                 ((talker >= 0 && i != talker) || (talker < 0 && other) ? TAKEN : 0);
        int changed = fl != s->flags;
        s->flags = fl;
        if (out || changed || ++s->tick >= QUIET_TICKS) to_program(s, out);
    }
}

static int udp(uint32_t addr, int port, int to) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(addr)};
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof(a))) return -1;
    a.sin_port = htons((uint16_t)to);
    if (to && connect(fd, (struct sockaddr*)&a, sizeof(a))) return -1;
    return fd;
}

int main(int argc, char** argv) {
    int port = 15650, in_port = 15647, out_port = 15646, bridge = 0, rx = 0, o;
    const char *user = NULL, *dir = "/run/asl3/run";
    pid_t parent = getppid();
    while ((o = getopt(argc, argv, "p:i:o:b:r:s:l:u:")) != -1) {
        if (o == 'p') port = atoi(optarg);
        else if (o == 'i') in_port = atoi(optarg);
        else if (o == 'o') out_port = atoi(optarg);
        else if (o == 'b') bridge = atoi(optarg);
        else if (o == 'r') rx = atoi(optarg);
        else if (o == 's') dir = optarg;
        else if (o == 'l') limit_ns = atoi(optarg) * 1000000000LL;
        else if (o == 'u') user = optarg;
        else return 2;
    }
    if (user) {
        struct passwd* p = getpwnam(user);
        if (!p) { fprintf(stderr, "asl_voice: no user %s\n", user); return 1; }
        if (setgroups(0, NULL) || setgid(p->pw_gid) || setuid(p->pw_uid)) return die("cannot change user");
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM);            // it ends with asl_node, which starts it again if it ends early
    if (getppid() != parent) return 0;

    int in = udp(INADDR_LOOPBACK, in_port, 0), rx_in = rx ? udp(INADDR_LOOPBACK, rx, 0) : -1;
    net = udp(INADDR_ANY, port, 0);
    usrp_out = udp(INADDR_LOOPBACK, 0, out_port);
    if (bridge) bridge_out = udp(INADDR_LOOPBACK, 0, bridge);
    if (in < 0 || net < 0 || usrp_out < 0 || (rx && rx_in < 0) || (bridge && bridge_out < 0)) return die("port");

    struct sockaddr_un u = {.sun_family = AF_UNIX};
    int lis = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (snprintf(u.sun_path, sizeof(u.sun_path), "%s/voice.sock", dir) >= (int)sizeof(u.sun_path)) return 2;
    unlink(u.sun_path);
    umask(077);                                  // root and this user
    if (lis < 0 || bind(lis, (struct sockaddr*)&u, sizeof(u)) || listen(lis, 4)) return die("voice.sock");

    int64_t next = now_ns() + TICK_NS, other = -RELEASE_NS;
    int ready = node_ready(out_port), n = 0;
    status(dir);
    for (;;) {
        int64_t now = now_ns(), left = next - now;
        if (left <= 0) {
            next = left < -10 * TICK_NS ? now + TICK_NS : next + TICK_NS;
            if (++n % 50 == 0) ready = node_ready(out_port);
            tick(ready, now, now - other < RELEASE_NS);
            if (n % 10 == 0) status(dir);
            continue;
        }
        struct pollfd p[4] = {{.fd = net, .events = POLLIN}, {.fd = in, .events = POLLIN}, {.fd = lis, .events = POLLIN}, {.fd = rx_in, .events = POLLIN}};
        if (poll(p, 4, (int)(left / MS) + 1) <= 0) continue;
        uint8_t b[2048];
        ssize_t len;
        if (p[0].revents) {
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            len = recvfrom(net, b, sizeof(b), MSG_DONTWAIT, (struct sockaddr*)&from, &fl);
            if (len > 0) from_program(b, len, &from, now);
        }
        if (p[1].revents && (len = recv(in, b, sizeof(b), MSG_DONTWAIT)) > 0) {
            if (bridge_out >= 0) (void)!send(bridge_out, b, (size_t)len, 0);
            if (is_voice(b, len)) { int16_t s[FRAME]; pcm_of(b, s); q_put(&node, s); }
        }
        if (p[2].revents) control(lis, port, ready, now);
        if (p[3].revents && is_voice(b, len = recv(rx_in, b, sizeof(b), MSG_DONTWAIT))) {
            other = now;
            if (talker < 0) { int16_t s[FRAME]; pcm_of(b, s); say(s); }
        }
    }
}
