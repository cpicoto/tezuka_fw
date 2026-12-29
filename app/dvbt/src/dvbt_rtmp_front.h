// dvbt_rtmp_front.h - the RTMP port of the transmit daemon, in front of the ffmpeg remuxer.
//
// ffmpeg wants its bitstream filters before it has seen the stream, so it is started for the codec of the
// last publisher and started again when another codec arrives (rtmp_remux_thread). When ffmpeg itself
// held the publisher's connection, that restart cut it, and publishers that do not connect again were never
// transmitted. Here the daemon holds the connection: it passes the bytes on to ffmpeg on a local port and
// keeps them until ffmpeg has opened its output. If ffmpeg ends before that, the next one gets the same
// bytes from the start, and the part of its answers that the publisher already has is dropped (the same
// input makes ffmpeg answer with the same messages). After "publish started" the publisher needs no more answers and
// gets none: an ffmpeg that ends sends the start of one more message, and the publisher would wait for its rest.
// Only the acknowledgements go on, written here: some publishers stop sending when they get none.
//
// One publisher at a time, as before: another connection is closed while one is served.
#ifndef DVBT_RTMP_FRONT_H
#define DVBT_RTMP_FRONT_H

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define RTMP_FRONT_BUF      (4u << 20)   // more than 2 s at 12 Mbit/s; ffmpeg needs well under 1 s
#define RTMP_FRONT_PENDING  65536u       // not yet taken by ffmpeg: above this the publisher has to wait
#define RTMP_FRONT_REPLAYS  3            // the codec, and the two steps of codec_rtmp_bsf_level()
#define RTMP_FRONT_ACK      (256u << 10) // acknowledge every so many bytes; publishers ask for 2.5 MB or so
#define RTMP_FRONT_WAIT_S   10.0         // for the first byte of a publisher, and for ffmpeg to listen
#ifndef RTMP_FRONT_IDLE_S                // (a test sets shorter ones)
#define RTMP_FRONT_IDLE_S   15.0         // nothing from the publisher for this long before "publish started": closed
#define RTMP_FRONT_IDLE_PUB_S 30.0       // the same once it is publishing (a stream sends many times a second)
#endif

typedef struct {
    int   port;                  // where publishers connect
    int   up_port;               // ffmpeg, on 127.0.0.1
    int   output_open;           // atomic, set by the remuxer thread: ffmpeg has opened its output; 0 before each start
    int   (*enabled)(void* arg); // 0 = no RTMP input now (SDR disarmed): the port is closed
    void* arg;
    const volatile int* stop;    // not 0 = end the thread. Written by a signal handler in the daemon
} RtmpFront;

static inline double rtmp_front_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static inline int rtmp_front_run(const RtmpFront* f) { return !*f->stop && (!f->enabled || f->enabled(f->arg)); }

static inline void rtmp_front_sock(int fd) {
    int one = 1, idle = 10, intvl = 5, cnt = 3;
    (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));   // a publisher that vanished frees the port
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
}

static inline int rtmp_front_listen(int port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)port);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(fd, 4) != 0) { close(fd); return -1; }
    (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

// close a second publisher while the first one is served
static inline void rtmp_front_refuse(int lfd) {
    int x = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    if (x >= 0) close(x);
}

static inline int rtmp_front_gone(int fd) {
    char c;
    ssize_t r = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
}

// connect to ffmpeg; it may just be starting
static inline int rtmp_front_connect(const RtmpFront* f, int cfd, int lfd) {
    double t0 = rtmp_front_now();
    while (rtmp_front_run(f) && rtmp_front_now() - t0 < RTMP_FRONT_WAIT_S && !rtmp_front_gone(cfd)) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons((uint16_t)f->up_port);
        if (connect(fd, (struct sockaddr*)&a, sizeof(a)) == 0) { rtmp_front_sock(fd); return fd; }
        close(fd);
        rtmp_front_refuse(lfd);
        struct timespec slp = {0, 20000000L};
        nanosleep(&slp, NULL);
    }
    return -1;
}

// Finds the end of ffmpeg's "publish started" answer, in pieces of any size. 0xC3 is the mark between the 128-byte
// chunks of a message and can be anywhere in it; it is no part of the text.
typedef struct { int text, end; } RtmpAnswerScan;
static inline size_t rtmp_answer_scan(RtmpAnswerScan* s, const uint8_t* b, size_t n, int* done) {
    static const char start[] = "NetStream.Publish.Start";
    static const uint8_t end[3] = { 0, 0, 9 };                     // end of the AMF object
    for (size_t i = 0; i < n; ++i) {
        if (b[i] == 0xC3) continue;
        if (start[s->text]) {
            s->text = b[i] == (uint8_t)start[s->text] ? s->text + 1 : b[i] == 'N' ? 1 : 0;
        } else {
            s->end = b[i] == end[s->end] ? s->end + 1 : b[i] == 0 ? (s->end == 2 ? 2 : 1) : 0;
            if (s->end == 3) { *done = 1; return i + 1; }
        }
    }
    return n;
}

// An RTMP acknowledgement: a whole message on the control channel, with the number of bytes received so far
static inline size_t rtmp_front_ack(uint8_t* o, uint64_t total) {
    static const uint8_t hdr[12] = { 2, 0, 0, 0, 0, 0, 4, 3, 0, 0, 0, 0 };
    memcpy(o, hdr, 12);
    for (int i = 0; i < 4; ++i) o[12 + i] = (uint8_t)(total >> (24 - 8 * i));
    return 16;
}

static inline void rtmp_front_serve(RtmpFront* f, int cfd, int lfd, uint8_t* buf) {
    size_t n = 0, pos = 0;                       // buf[0..n) from the publisher, buf[pos..n) not yet with ffmpeg
    int keep = 1;                                // buf still starts with the publisher's first byte
    uint64_t answered = 0;                       // bytes of ffmpeg's answers the publisher has (or will get from ans)
    uint8_t ans[8192];
    size_t an = 0, apos = 0;
    RtmpAnswerScan scan = { 0, 0 };
    int published = 0;                           // the publisher has all the answers it needs
    uint64_t total = 0, acked = 0;               // bytes from the publisher, and how many of them it knows arrived

    struct pollfd first = {.fd = cfd, .events = POLLIN};
    double t0 = rtmp_front_now();
    while (poll(&first, 1, 100) <= 0) {
        rtmp_front_refuse(lfd);
        if (!rtmp_front_run(f) || rtmp_front_now() - t0 > RTMP_FRONT_WAIT_S) return;
    }
    double t_in = rtmp_front_now();              // the last byte from the publisher
    for (int run = 0; run <= RTMP_FRONT_REPLAYS; ++run) {
        int ufd = rtmp_front_connect(f, cfd, lfd);
        if (ufd < 0) return;
        if (run > 0) fprintf(stderr, "[rtmp] publisher kept: %u kB sent again to the new remuxer\n", (unsigned)(n / 1024));
        uint64_t skip = answered;
        double t_eof = 0.0;                      // the publisher has closed; ffmpeg still gets the rest
        int up_end = 0;
        pos = 0;
        while (!up_end) {
            if (!rtmp_front_run(f)) { close(ufd); return; }
            if (keep && __atomic_load_n(&f->output_open, __ATOMIC_ACQUIRE)) keep = 0;
            if (!keep && pos == n) pos = n = 0;
            if (t_eof > 0.0 && (pos == n || rtmp_front_now() - t_eof > 2.0)) { close(ufd); return; }
            // One publisher at a time: one that is connected and silent must not keep the others out. Not
            // counted while it is made to wait (no room), which is this side's doing.
            if (!(t_eof > 0.0) && rtmp_front_now() - t_in > (published ? RTMP_FRONT_IDLE_PUB_S : RTMP_FRONT_IDLE_S)) {
                fprintf(stderr, "[rtmp] publisher closed: nothing received for %.0f s\n", rtmp_front_now() - t_in);
                close(ufd);
                return;
            }
            if (published && apos == an && !(t_eof > 0.0) && total - acked >= RTMP_FRONT_ACK) {
                apos = 0;
                an = rtmp_front_ack(ans, total);
                acked = total;
            }
            int room = !(t_eof > 0.0) && n - pos < RTMP_FRONT_PENDING && n < RTMP_FRONT_BUF;
            if (!room) t_in = rtmp_front_now();
            struct pollfd p[3] = {
                {.fd = cfd, .events = (short)((room ? POLLIN : 0) | (apos < an ? POLLOUT : 0))},
                {.fd = ufd, .events = (short)((apos == an ? POLLIN : 0) | (pos < n ? POLLOUT : 0))},
                {.fd = lfd, .events = POLLIN},
            };
            if (t_eof > 0.0) p[0].fd = -1;
            if (poll(p, 3, 100) < 0 && errno != EINTR) { close(ufd); return; }
            if (p[2].revents & POLLIN) rtmp_front_refuse(lfd);
            if (room && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
                size_t want = RTMP_FRONT_BUF - n < 32768u ? RTMP_FRONT_BUF - n : 32768u;
                ssize_t r = recv(cfd, buf + n, want, 0);
                if (r > 0) {
                    t_in = rtmp_front_now();
                    n += (size_t)r;
                    total += (uint64_t)r;
                    if (n == RTMP_FRONT_BUF) keep = 0;             // too much to start over
                } else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
                    t_eof = rtmp_front_now();
                    apos = an = 0;
                }
            }
            if (apos < an && (p[0].revents & (POLLOUT | POLLHUP | POLLERR))) {
                ssize_t w = send(cfd, ans + apos, an - apos, MSG_NOSIGNAL);
                if (w > 0) apos += (size_t)w;
                else if (w < 0 && errno != EAGAIN && errno != EINTR) { t_eof = rtmp_front_now(); apos = an = 0; }
            }
            if (p[1].revents & (POLLIN | POLLHUP | POLLERR) && apos == an) {
                ssize_t r = recv(ufd, ans, sizeof(ans), 0);
                if (r > 0) {
                    size_t drop = skip < (uint64_t)r ? (size_t)skip : (size_t)r;
                    skip -= drop;
                    apos = an = 0;
                    if (!published && !(t_eof > 0.0)) {
                        apos = drop;
                        an = drop + rtmp_answer_scan(&scan, ans + drop, (size_t)r - drop, &published);
                        answered += (uint64_t)(an - apos);
                    }
                } else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
                    up_end = 1;
                }
            }
            if (!up_end && pos < n && (p[1].revents & POLLOUT)) {
                ssize_t w = send(ufd, buf + pos, n - pos, MSG_NOSIGNAL);
                if (w > 0) pos += (size_t)w;
                else if (w < 0 && errno != EAGAIN && errno != EINTR) up_end = 1;
            }
        }
        close(ufd);
        if (t_eof > 0.0 || !keep) return;        // ended in the normal way, or too late to start over
    }
}

static inline void* rtmp_front_thread(void* arg) {
    RtmpFront* f = (RtmpFront*)arg;
    uint8_t* buf = (uint8_t*)malloc(RTMP_FRONT_BUF);   // pages are only used as far as a publisher fills them
    int lfd = -1, told = 0;
    if (!buf) { fprintf(stderr, "[rtmp] no memory for the RTMP input\n"); return NULL; }
    while (!*f->stop) {
        if (!rtmp_front_run(f)) {
            if (lfd >= 0) { close(lfd); lfd = -1; }
        } else if (lfd < 0 && (lfd = rtmp_front_listen(f->port)) < 0 && !told) {
            fprintf(stderr, "[rtmp] cannot listen on port %d (%s), trying again\n", f->port, strerror(errno));
            told = 1;
        }
        struct pollfd p = {.fd = lfd, .events = POLLIN};
        if (poll(&p, 1, 100) <= 0) continue;             // fd -1: just the wait
        int cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) continue;
        rtmp_front_sock(cfd);
        rtmp_front_serve(f, cfd, lfd, buf);
        close(cfd);
    }
    if (lfd >= 0) close(lfd);
    free(buf);
    return NULL;
}
#endif
