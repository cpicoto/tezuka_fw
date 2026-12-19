// tb_rtmp_front.c - where the front end stops passing ffmpeg's answers to the RTMP publisher (dvbt_rtmp_front.h):
// after the "publish started" message, for every length of the stream name and every way the bytes are cut.
// The connection itself is tested by test/tx_keying.sh. Build and run: make -C app/dvbt test
#define _GNU_SOURCE
#include "../src/dvbt_rtmp_front.h"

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
    printf(bad ? "tb_rtmp_front: %d of %d checks FAILED\n" : "tb_rtmp_front: all checks passed (%d checks)\n", bad ? bad : checks, checks);
    return bad != 0;
}
