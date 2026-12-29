// tb_feed.c - host check of the TS feed link login (dvbt_feed.h): HMAC-SHA256 against the RFC 4231
// vectors, key -> verifier -> proof, the failed-login limiter, and the whole handshake over a socket pair
// against a small stand-in for the repeater side (the same steps dvbt_tx_daemon takes).
// Build and run: make -C app/dvbt test
#include <pthread.h>
#include "../src/dvbt_auth.h"
#include "../src/dvbt_feed.h"

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { int fd; int slot; char verifier[65]; int answer_404; int accepted; uint8_t first_pkt[188]; int got_pkt; } Srv;

// the repeater side of the handshake, as in feed_handle_push() + feed_ingest_thread()
static void* srv_thread(void* arg) {
    Srv* s = (Srv*)arg;
    char line[256], nonce[FEED_NONCE_HEX + 1], hdr[200];
    int slot = -1, upgrade = 0;
    for (int first = 1;; first = 0) {
        int ln = feed_recv_line(s->fd, line, sizeof(line), 2000);
        if (ln < 0) return NULL;
        if (first) { const char* q = strstr(line, "slot="); if (q) slot = atoi(q + 5); continue; }
        if (ln == 0) break;
        if (strncasecmp(line, "Upgrade:", 8) == 0 && strstr(line, "dvbt-feed")) upgrade = 1;
    }
    if (s->answer_404 || !upgrade || slot != s->slot) {
        const char* r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        (void)feed_send_all(s->fd, r, strlen(r));
        return NULL;
    }
    (void)dvbt_rand_hex(FEED_NONCE_HEX / 2, nonce);
    int hl = snprintf(hdr, sizeof(hdr), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: dvbt-feed\r\nConnection: Upgrade\r\n"
                                        "X-Feed-Nonce: %s\r\n\r\n", nonce);
    (void)feed_send_all(s->fd, hdr, (size_t)hl);
    int ln = feed_recv_line(s->fd, line, sizeof(line), 2000);
    if (ln == FEED_PROOF_HEX && feed_proof_ok(s->verifier, nonce, slot, line)) {
        s->accepted = 1;
        (void)feed_send_all(s->fd, "OK\n", 3);
        size_t have = 0;
        while (have < 188) {
            ssize_t n = recv(s->fd, s->first_pkt + have, 188 - have, 0);
            if (n <= 0) break;
            have += (size_t)n;
        }
        s->got_pkt = have == 188;
    } else {
        (void)feed_send_all(s->fd, "NO\n", 3);
    }
    return NULL;
}

// one handshake: the client holds client_key, the repeater the verifier of server_key
static int run_handshake(const char* client_key, const char* server_key, int client_slot, int server_slot, int answer_404,
                         char* err, size_t err_sz, Srv* out) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) { snprintf(err, err_sz, "socketpair"); return -2; }
    Srv s;
    memset(&s, 0, sizeof(s));
    s.fd = sv[1]; s.slot = server_slot; s.answer_404 = answer_404;
    (void)feed_verifier_from_key(server_key, s.verifier);
    pthread_t t;
    pthread_create(&t, NULL, srv_thread, &s);
    int rc = feed_client_handshake(sv[0], "repeater.test", client_slot, client_key, err, err_sz);
    if (rc == 0) {
        uint8_t pkt[188];
        memset(pkt, 0x55, sizeof(pkt));
        pkt[0] = 0x47; pkt[1] = 0x01; pkt[2] = 0x00; pkt[3] = 0x10;
        (void)feed_send_all(sv[0], pkt, sizeof(pkt));
    }
    shutdown(sv[0], SHUT_WR);
    pthread_join(t, NULL);
    close(sv[0]); close(sv[1]);
    if (out) *out = s;
    return rc;
}

// sends one byte every 300 ms, 20 of them, no newline: a line that never ends
static void* drip_thread(void* arg) {
    int fd = *(int*)arg;
    for (int i = 0; i < 20; ++i) {
        if (send(fd, "a", 1, MSG_NOSIGNAL) != 1) break;
        usleep(300000);
    }
    return NULL;
}

int main(void) {
    // ---- the time limit of a line is for the whole line, not for each byte ----
    {
        int sv[2];
        char line[128];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
        pthread_t t;
        pthread_create(&t, NULL, drip_thread, &sv[1]);
        long long t0 = feed_mono_ms();
        int ln = feed_recv_line(sv[0], line, sizeof(line), 1000);
        long long took = feed_mono_ms() - t0;
        CHECK(ln == -1 && took >= 900 && took < 2000, "a slow sender kept the line open: rc %d after %lld ms", ln, took);
        close(sv[0]);
        pthread_join(t, NULL);
        close(sv[1]);
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
        (void)!send(sv[1], "OK\r\nrest", 8, MSG_NOSIGNAL);
        ln = feed_recv_line(sv[0], line, sizeof(line), 1000);
        CHECK(ln == 2 && strcmp(line, "OK") == 0, "a whole line: rc %d '%s'", ln, line);
        close(sv[0]); close(sv[1]);
    }

    // ---- HMAC-SHA256, RFC 4231 test cases 1 and 2 ----
    {
        uint8_t k1[20], d[32];
        char hex[65];
        memset(k1, 0x0b, sizeof(k1));
        feed_hmac_sha256(k1, sizeof(k1), (const uint8_t*)"Hi There", 8, d);
        dvbt_bytes_to_hex(d, 32, hex);
        CHECK(strcmp(hex, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7") == 0, "RFC 4231 case 1: %s", hex);
        feed_hmac_sha256((const uint8_t*)"Jefe", 4, (const uint8_t*)"what do ya want for nothing?", 28, d);
        dvbt_bytes_to_hex(d, 32, hex);
        CHECK(strcmp(hex, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843") == 0, "RFC 4231 case 2: %s", hex);
        uint8_t big[200];
        memset(big, 0, sizeof(big));
        CHECK(feed_hmac_sha256(k1, sizeof(k1), big, sizeof(big), d) == -1, "an oversized message was accepted");
    }

    // ---- key -> verifier -> proof ----
    char key_a[65], key_b[65], key_up[65], ver_a[65], ver_b[65], ver_up[65], nonce[33], nonce2[33], proof[65];
    CHECK(dvbt_rand_hex(32, key_a) == 0 && dvbt_rand_hex(32, key_b) == 0, "no random key");
    CHECK(dvbt_rand_hex(16, nonce) == 0 && dvbt_rand_hex(16, nonce2) == 0, "no random nonce");
    for (int i = 0; i < 65; ++i) key_up[i] = (key_a[i] >= 'a' && key_a[i] <= 'f') ? (char)(key_a[i] - 32) : key_a[i];
    CHECK(feed_verifier_from_key(key_a, ver_a) == 0 && feed_verifier_from_key(key_b, ver_b) == 0, "verifier failed");
    CHECK(feed_verifier_from_key(key_up, ver_up) == 0 && strcmp(ver_a, ver_up) == 0, "the key's letter case changes the verifier");
    CHECK(strcmp(ver_a, ver_b) != 0 && strcmp(ver_a, key_a) != 0, "verifier not derived");
    CHECK(feed_verifier_from_key("abc", proof) == -1 && feed_verifier_from_key("", proof) == -1, "short key accepted");
    {
        char bad[65];
        memcpy(bad, key_a, 65);
        bad[10] = 'g';
        CHECK(feed_verifier_from_key(bad, proof) == -1, "non-hex key accepted");
    }
    CHECK(feed_proof(ver_a, nonce, 1, proof) == 0, "proof failed");
    CHECK(feed_proof_ok(ver_a, nonce, 1, proof), "the right proof was refused");
    CHECK(!feed_proof_ok(ver_b, nonce, 1, proof), "a proof made with another key was accepted");
    CHECK(!feed_proof_ok(ver_a, nonce, 2, proof), "a proof for slot 1 was accepted on slot 2");
    CHECK(!feed_proof_ok(ver_a, nonce2, 1, proof), "a replayed proof was accepted for a new nonce");
    CHECK(!feed_proof_ok(ver_a, nonce, 1, "") && !feed_proof_ok(ver_a, nonce, 1, NULL) &&
          !feed_proof_ok(ver_a, nonce, 1, key_a), "a malformed proof was accepted");
    {
        char p2[65];
        memcpy(p2, proof, 65);
        p2[63] = (p2[63] == '0') ? '1' : '0';
        CHECK(!feed_proof_ok(ver_a, nonce, 1, p2), "a proof with one digit changed was accepted");
        CHECK(feed_proof_ok(ver_a, nonce, 1, proof) && strstr(proof, key_a) == NULL && strstr(proof, ver_a) == NULL,
              "the proof leaks the key or the verifier");
    }

    // ---- failed-login limiter ----
    {
        FeedRl rl;
        memset(&rl, 0, sizeof(rl));
        double now = 1000.0;
        CHECK(feed_rl_wait(&rl, "10.0.0.5", now) == 0.0, "limiter: an unknown address must not wait");
        feed_rl_fail(&rl, "10.0.0.5", now);
        CHECK(feed_rl_wait(&rl, "10.0.0.5", now) == 2.0, "limiter: first failure waits %.0f s", feed_rl_wait(&rl, "10.0.0.5", now));
        CHECK(feed_rl_wait(&rl, "10.0.0.6", now) == 0.0, "limiter: another address is held back too");
        for (int i = 0; i < 10; ++i) feed_rl_fail(&rl, "10.0.0.5", now);
        CHECK(feed_rl_wait(&rl, "10.0.0.5", now) == 60.0, "limiter: cap is %.0f s", feed_rl_wait(&rl, "10.0.0.5", now));
        CHECK(feed_rl_wait(&rl, "10.0.0.5", now + 61.0) == 0.0, "limiter: still waiting after the cap");
        feed_rl_ok(&rl, "10.0.0.5", now);
        CHECK(feed_rl_wait(&rl, "10.0.0.5", now) == 0.0, "limiter: a good login does not clear the wait");
        for (int i = 0; i < 40; ++i) {                 // more addresses than table entries: no overflow, newest kept
            char ip[32];
            snprintf(ip, sizeof(ip), "10.1.0.%d", i);
            feed_rl_fail(&rl, ip, now + i);
        }
        CHECK(feed_rl_wait(&rl, "10.1.0.39", now + 39) > 0.0, "limiter: newest address lost");
    }

    // ---- the handshake end to end ----
    {
        char err[96] = "";
        Srv s;
        int rc = run_handshake(key_a, key_a, 2, 2, 0, err, sizeof(err), &s);
        CHECK(rc == 0 && s.accepted && s.got_pkt && s.first_pkt[0] == 0x47 && s.first_pkt[187] == 0x55,
              "good key: rc %d accepted %d packet %d (%s)", rc, s.accepted, s.got_pkt, err);
        rc = run_handshake(key_b, key_a, 2, 2, 0, err, sizeof(err), &s);
        CHECK(rc == -1 && !s.accepted && !s.got_pkt && strstr(err, "rejected"), "wrong key: rc %d accepted %d (%s)", rc, s.accepted, err);
        rc = run_handshake(key_a, key_a, 1, 2, 0, err, sizeof(err), &s);
        CHECK(rc == -1 && !s.accepted && strstr(err, "404"), "wrong slot: rc %d (%s)", rc, err);
        rc = run_handshake(key_a, key_a, 2, 2, 1, err, sizeof(err), &s);
        CHECK(rc == -1 && strstr(err, "404"), "no feed on the slot: rc %d (%s)", rc, err);
        rc = run_handshake("not-a-key", key_a, 2, 2, 0, err, sizeof(err), &s);
        CHECK(rc == -1 && strstr(err, "bad feed key"), "malformed key: rc %d (%s)", rc, err);
    }

    printf(g_fail ? "tb_feed: %d FAILED\n" : "tb_feed: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
