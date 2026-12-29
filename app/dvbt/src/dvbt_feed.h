// dvbt_feed.h - TS feed link between two boards: a receiver (dvbt_rx_daemon) sends the transport stream
// it decodes to a repeater (dvbt_tx_daemon) on another board, which carries it as one more service of its
// multiplex (doc/dvbt_repeater_dev.md, "Remote receivers").
//
// Transport: one TCP connection from the receiver to the repeater's HTTP port (8089).
//
//   receiver -> repeater   GET /api/feed/push?slot=<1..3> HTTP/1.1
//                          Upgrade: dvbt-feed
//   repeater -> receiver   HTTP/1.1 101 Switching Protocols
//                          X-Feed-Nonce: <32 hex digits, new for every connection>
//   receiver -> repeater   <64 hex digits>\n      proof = HMAC-SHA256(verifier, "dvbt-feed-v1|<nonce>|<slot>")
//   repeater -> receiver   OK\n                   (or "NO <reason>\n" and the connection is closed)
//   receiver -> repeater   188-byte TS packets, back to back, until either side closes
//
// Feed key: 32 random bytes (64 hex digits), made by the repeater for ONE mux slot and typed into the
// receiver once. The key never crosses the network: both sides derive
//   verifier = SHA-256("dvbt-feed-v1:" + key)
// and only the proof above is sent. The repeater stores the verifier, not the key. A feed key is not a
// pairing token: it opens nothing but the TS input of its own slot.
//
// While it has nothing to send (no TS lock) the receiver sends one null packet every FEED_KEEPALIVE_MS;
// the repeater drops null packets, and closes a connection that stays silent for FEED_IDLE_TIMEOUT_S.
//
// Needs dvbt_auth.h (dvbt_sha256, dvbt_bytes_to_hex, dvbt_rand_hex) included first.
#ifndef DVBT_FEED_H
#define DVBT_FEED_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>

#define FEED_PROTO            "dvbt-feed-v1"
#define FEED_PATH             "/api/feed/push"
#define FEED_KEY_HEX          64
#define FEED_NONCE_HEX        32
#define FEED_PROOF_HEX        64
#define FEED_KEEPALIVE_MS     2000
#define FEED_IDLE_TIMEOUT_S   15
#define FEED_HANDSHAKE_S      5

#define FEED_FN static __attribute__((unused))

FEED_FN int feed_is_hex(const char* s, size_t n) {
    if (!s) return 0;
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return s[n] == '\0';
}

FEED_FN int feed_hex_to_bytes(const char* hex, uint8_t* out, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        int v = 0;
        for (int k = 0; k < 2; ++k) {
            char c = hex[2 * i + k];
            int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                    (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (d < 0) return -1;
            v = (v << 4) | d;
        }
        out[i] = (uint8_t)v;
    }
    return 0;
}

// HMAC-SHA256 (RFC 2104) for short messages (the handshake string): msg_len <= 192
FEED_FN int feed_hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len, uint8_t out[32]) {
    uint8_t k[64], buf[64 + 192], inner[32];
    if (msg_len > 192) return -1;
    memset(k, 0, sizeof(k));
    if (key_len > 64) dvbt_sha256(key, key_len, k);
    else memcpy(k, key, key_len);
    for (int i = 0; i < 64; ++i) buf[i] = (uint8_t)(k[i] ^ 0x36);
    memcpy(buf + 64, msg, msg_len);
    dvbt_sha256(buf, 64 + msg_len, inner);
    for (int i = 0; i < 64; ++i) buf[i] = (uint8_t)(k[i] ^ 0x5c);
    memcpy(buf + 64, inner, 32);
    dvbt_sha256(buf, 64 + 32, out);
    memset(k, 0, sizeof(k));
    return 0;
}

// verifier (64 hex + NUL) from the feed key (64 hex digits, either case). -1 if the key is malformed.
FEED_FN int feed_verifier_from_key(const char* key_hex, char out_hex[65]) {
    char m[32 + FEED_KEY_HEX + 1];
    uint8_t d[32];
    if (!feed_is_hex(key_hex, FEED_KEY_HEX)) { out_hex[0] = '\0'; return -1; }
    int n = snprintf(m, sizeof(m), FEED_PROTO ":");
    for (int i = 0; i < FEED_KEY_HEX; ++i) {
        char c = key_hex[i];
        m[n++] = (c >= 'A' && c <= 'F') ? (char)(c - 'A' + 'a') : c;
    }
    dvbt_sha256((const uint8_t*)m, (size_t)n, d);
    dvbt_bytes_to_hex(d, 32, out_hex);
    memset(m, 0, sizeof(m));
    return 0;
}

// proof (64 hex + NUL) for a nonce and slot. -1 on a malformed verifier or nonce.
FEED_FN int feed_proof(const char* verifier_hex, const char* nonce_hex, int slot, char out_hex[65]) {
    uint8_t v[32], d[32];
    char m[96];
    out_hex[0] = '\0';
    if (!feed_is_hex(verifier_hex, 64) || !feed_is_hex(nonce_hex, FEED_NONCE_HEX)) return -1;
    if (feed_hex_to_bytes(verifier_hex, v, 32) != 0) return -1;
    int n = snprintf(m, sizeof(m), FEED_PROTO "|%s|%d", nonce_hex, slot);
    if (n <= 0 || (size_t)n >= sizeof(m)) return -1;
    if (feed_hmac_sha256(v, 32, (const uint8_t*)m, (size_t)n, d) != 0) return -1;
    dvbt_bytes_to_hex(d, 32, out_hex);
    memset(v, 0, sizeof(v));
    return 0;
}

// constant-time comparison of two 64-digit hex strings, case-insensitive. 1 = equal.
FEED_FN int feed_hex64_eq(const char* a, const char* b) {
    unsigned diff = 0;
    for (int i = 0; i < 64; ++i) {
        unsigned ca = (unsigned char)a[i], cb = (unsigned char)b[i];
        if (!ca || !cb) return 0;
        if (ca >= 'A' && ca <= 'F') ca += 32;
        if (cb >= 'A' && cb <= 'F') cb += 32;
        diff |= ca ^ cb;
    }
    return diff == 0;
}

// Repeater side: does this proof answer the nonce for this slot? 1 = yes.
FEED_FN int feed_proof_ok(const char* verifier_hex, const char* nonce_hex, int slot, const char* proof_hex) {
    char want[65];
    if (!proof_hex || !feed_is_hex(proof_hex, FEED_PROOF_HEX)) return 0;
    if (feed_proof(verifier_hex, nonce_hex, slot, want) != 0) return 0;
    return feed_hex64_eq(want, proof_hex);
}

// ---- failed-login limiter, per client address (repeater side; the caller holds its own lock) ----------
// After a wrong proof an address must wait 2, 4, 8 ... 60 s before its next attempt is looked at. A table
// per address (not per slot) so that somebody guessing cannot lock the real receiver out.
#define FEED_RL_SLOTS 16
typedef struct { char ip[48]; int fails; double until; double last; } FeedRlEnt;
typedef struct { FeedRlEnt e[FEED_RL_SLOTS]; } FeedRl;

FEED_FN FeedRlEnt* feed_rl_find(FeedRl* rl, const char* ip, int create, double now) {
    FeedRlEnt* oldest = &rl->e[0];
    for (int i = 0; i < FEED_RL_SLOTS; ++i) {
        if (rl->e[i].ip[0] && strcmp(rl->e[i].ip, ip) == 0) return &rl->e[i];
        if (rl->e[i].last < oldest->last) oldest = &rl->e[i];
    }
    if (!create) return NULL;
    memset(oldest, 0, sizeof(*oldest));
    snprintf(oldest->ip, sizeof(oldest->ip), "%s", ip);
    oldest->last = now;
    return oldest;
}

// seconds this address still has to wait (0 = may try now)
FEED_FN double feed_rl_wait(FeedRl* rl, const char* ip, double now) {
    FeedRlEnt* e = feed_rl_find(rl, ip, 0, now);
    return (e && e->until > now) ? e->until - now : 0.0;
}

FEED_FN void feed_rl_fail(FeedRl* rl, const char* ip, double now) {
    FeedRlEnt* e = feed_rl_find(rl, ip, 1, now);
    if (e->fails < 6) e->fails++;
    double w = (double)(1 << e->fails);          // 2, 4, 8, 16, 32, 64 -> capped at 60
    e->until = now + (w > 60.0 ? 60.0 : w);
    e->last = now;
}

FEED_FN void feed_rl_ok(FeedRl* rl, const char* ip, double now) {
    FeedRlEnt* e = feed_rl_find(rl, ip, 0, now);
    if (e) memset(e, 0, sizeof(*e));
}

// ---- small socket helpers shared by both ends ---------------------------------------------------------
#include <sys/types.h>
#include <sys/socket.h>
#include <poll.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>

// write everything or fail (-1); honours the socket's send timeout
FEED_FN int feed_send_all(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

static inline long long feed_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

// read one '\n'-terminated line (NUL-terminated, without the newline; '\r' stripped), byte by byte so
// nothing after it is consumed. Returns its length, or -1 on timeout / close / overflow. timeout_ms is
// for the whole line: a sender of one byte now and then does not get more time with each of them.
FEED_FN int feed_recv_line(int fd, char* out, size_t cap, int timeout_ms) {
    size_t n = 0;
    const long long end = feed_mono_ms() + timeout_ms;
    while (n + 1 < cap) {
        struct pollfd pf = {.fd = fd, .events = POLLIN, .revents = 0};
        const long long left = end - feed_mono_ms();
        if (left <= 0) return -1;
        int pr = poll(&pf, 1, (int)left);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) return -1;
        char c;
        ssize_t r = recv(fd, &c, 1, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        if (c == '\n') { out[n] = '\0'; return (int)n; }
        if (c != '\r') out[n++] = c;
    }
    return -1;
}

// Receiver side of the handshake on a connected socket. 0 = accepted and the socket is ready for TS;
// otherwise -1 with a short reason in err.
FEED_FN int feed_client_handshake(int fd, const char* host, int slot, const char* key_hex, char* err, size_t err_sz) {
    char line[256], nonce[FEED_NONCE_HEX + 1] = "", verifier[65], proof[65 + 1];
    if (feed_verifier_from_key(key_hex, verifier) != 0) { snprintf(err, err_sz, "bad feed key"); return -1; }
    int n = snprintf(line, sizeof(line),
                     "GET " FEED_PATH "?slot=%d HTTP/1.1\r\nHost: %.80s\r\nUpgrade: dvbt-feed\r\nConnection: Upgrade\r\n\r\n",
                     slot, host ? host : "repeater");
    if (feed_send_all(fd, line, (size_t)n) != 0) { snprintf(err, err_sz, "send failed"); return -1; }
    int status = 0, first = 1;
    const long long hdr_end = feed_mono_ms() + FEED_HANDSHAKE_S * 1000;   // for the whole header
    for (;;) {                                           // response header, line by line
        const long long left = hdr_end - feed_mono_ms();
        int ln = left > 0 ? feed_recv_line(fd, line, sizeof(line), (int)left) : -1;
        if (ln < 0) { snprintf(err, err_sz, "no answer from the repeater"); return -1; }
        if (first) { (void)sscanf(line, "HTTP/%*s %d", &status); first = 0; continue; }
        if (ln == 0) break;
        if (strncasecmp(line, "X-Feed-Nonce:", 13) == 0) {
            const char* v = line + 13;
            while (*v == ' ') v++;
            snprintf(nonce, sizeof(nonce), "%.32s", v);
        }
    }
    if (status != 101) {
        if (status == 404) snprintf(err, err_sz, "the repeater has no feed on slot %d (HTTP 404)", slot);
        else if (status == 429) snprintf(err, err_sz, "too many failed attempts, wait (HTTP 429)");
        else if (status == 503) snprintf(err, err_sz, "the repeater is busy (HTTP 503)");
        else snprintf(err, err_sz, "the repeater refused (HTTP %d)", status);
        return -1;
    }
    if (feed_proof(verifier, nonce, slot, proof) != 0) { snprintf(err, err_sz, "bad nonce from the repeater"); return -1; }
    proof[64] = '\n';
    if (feed_send_all(fd, proof, 65) != 0) { snprintf(err, err_sz, "send failed"); return -1; }
    int ln = feed_recv_line(fd, line, sizeof(line), FEED_HANDSHAKE_S * 1000);
    if (ln < 0) { snprintf(err, err_sz, "no answer to the proof"); return -1; }
    if (strcmp(line, "OK") != 0) { snprintf(err, err_sz, "feed key rejected"); return -1; }
    err[0] = '\0';
    return 0;
}

#endif
