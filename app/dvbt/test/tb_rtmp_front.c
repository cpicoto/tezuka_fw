// tb_rtmp_front.c - where the front end stops passing ffmpeg's answers to the RTMP publisher (dvbt_rtmp_front.h):
// after the "publish started" message, for every length of the stream name and every way the bytes are cut.
// And the acknowledgements after it, with a thread in place of ffmpeg. The rest of the connection is tested by
// test/tx_keying.sh. Build and run: make -C app/dvbt test
#define _GNU_SOURCE
#include "../src/dvbt_rtmp_front.h"
#include <pthread.h>

static const uint8_t START[] = "NetStream.Publish.Start\0\0\x09";   // sizeof - 1 bytes
static void* upstream(void* arg) {                                  // answers, then talks on as ffmpeg does
    int l = *(int*)arg, fd = accept(l, NULL, NULL), told = 0;
    static uint8_t b[65536];
    while (fd >= 0 && recv(fd, b, sizeof(b), 0) > 0) {
        if (!told) { told = 1; (void)!send(fd, START, sizeof(START) - 1, MSG_NOSIGNAL); }
        else (void)!send(fd, "junk", 4, MSG_NOSIGNAL | MSG_DONTWAIT);
    }
    if (fd >= 0) close(fd);
    return NULL;
}

// 3 MB through the front end: a publisher that waits for an acknowledgement each 512 kB must get to the end
static int acks(void) {
    static volatile int stop;
    static uint8_t out[16384];
    RtmpFront f = { .port = 21945, .up_port = 21946, .output_open = 1, .stop = &stop };
    int l = rtmp_front_listen(f.up_port), c = socket(AF_INET, SOCK_STREAM, 0), ok = 0;
    pthread_t a, b;
    if (l < 0) return 0;
    (void)fcntl(l, F_SETFL, fcntl(l, F_GETFL) & ~O_NONBLOCK);
    pthread_create(&a, NULL, upstream, &l);
    pthread_create(&b, NULL, rtmp_front_thread, &f);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(21945), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    for (int i = 0; i < 100 && connect(c, (struct sockaddr*)&sa, sizeof(sa)) != 0; ++i) usleep(20000);
    struct timeval tv = { 3, 0 };
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t in[16];
    uint32_t sent = 0, known = 0;
    if (send(c, out, sizeof(out), MSG_NOSIGNAL) == (ssize_t)sizeof(out)) sent = sizeof(out);
    if (recv(c, in, 16, MSG_WAITALL) == 16 && recv(c, in, sizeof(START) - 1 - 16, MSG_WAITALL) == (ssize_t)sizeof(START) - 1 - 16) ok = 1;
    while (ok && sent < (3u << 20)) {
        while (sent - known < (512u << 10)) {
            ssize_t w = send(c, out, sizeof(out), MSG_NOSIGNAL);
            if (w <= 0) { ok = 0; break; }
            sent += (uint32_t)w;
        }
        if (recv(c, in, 16, MSG_WAITALL) != 16 || memcmp(in, "\x02\0\0\0\0\0\x04\x03\0\0\0\0", 12) != 0) { ok = 0; break; }
        uint32_t k = (uint32_t)in[12] << 24 | (uint32_t)in[13] << 16 | (uint32_t)in[14] << 8 | in[15];
        if (k <= known || k > sent) ok = 0;
        known = k;
    }
    close(c);
    pthread_join(a, NULL);
    stop = 1;
    pthread_join(b, NULL);
    close(l);
    return ok;
}

static size_t str(uint8_t* o, const char* s, int marker) {
    size_t n = 0, l = strlen(s);
    if (marker) o[n++] = 2;
    o[n++] = 0; o[n++] = (uint8_t)l;
    memcpy(o + n, s, l);
    return n + l;
}

int main(void) {
    int bad = 0, checks = 0;
    for (int kl = 1; kl <= 32; ++kl) {
        char key[40], desc[80];
        uint8_t m[512], w[1024];
        size_t n = 0, wn = 0;
        memset(key, 'N', sizeof(key)); key[kl] = 0;
        snprintf(desc, sizeof(desc), "%s is now published", key);
        n += str(m + n, "onStatus", 1); memset(m + n, 0, 9); n += 9; m[n++] = 5; m[n++] = 3;
        n += str(m + n, "level", 0); n += str(m + n, "status", 1);
        n += str(m + n, "code", 0); n += str(m + n, "NetStream.Publish.Start", 1);
        n += str(m + n, "description", 0); n += str(m + n, desc, 1);
        n += str(m + n, "details", 0); n += str(m + n, key, 1);
        m[n++] = 0; m[n++] = 0; m[n++] = 9;
        static const uint8_t hdr[12] = { 3, 0, 0, 0, 0, 0, 0x9e, 0x14, 1, 0, 0, 0 };
        static const uint8_t early[] = "_result NetStream NetConnection.Connect.Success\0\0\x09";   // not this one
        memcpy(w, early, sizeof(early)); wn = sizeof(early);
        memcpy(w + wn, hdr, 12); wn += 12;
        for (size_t i = 0; i < n; ++i) { if (i && i % 128 == 0) w[wn++] = 0xC3; w[wn++] = m[i]; }
        size_t want = wn;
        memcpy(w + wn, "\x03\0\0\0\0\0\x22\x14\0\0\0\0", 12); wn += 12;      // what an ending ffmpeg adds
        for (size_t step = 1; step <= wn; ++step) {
            RtmpAnswerScan s = { 0, 0 };
            int done = 0;
            size_t passed = 0;
            for (size_t i = 0; i < wn && !done; i += step) passed += rtmp_answer_scan(&s, w + i, wn - i < step ? wn - i : step, &done);
            checks++;
            if (!done || passed != want) { bad++; if (bad < 5) printf("FAIL: name of %d, pieces of %zu: %zu of %zu bytes\n", kl, step, passed, want); }
        }
    }
    checks++;
    if (!acks()) { bad++; printf("FAIL: acknowledgements after the publish\n"); }
    printf(bad ? "tb_rtmp_front: %d of %d checks FAILED\n" : "tb_rtmp_front: all checks passed (%d checks)\n", bad ? bad : checks, checks);
    return bad != 0;
}
