// AllStarLink in the browser: /ws/asl, a WebSocket that makes a paired browser a microphone and loudspeaker
// of the node. A browser cannot send UDP, so this passes its sound on to asl_voice on 127.0.0.1, with a
// session of its own (doc/allstar_voice.md). All rules about who talks and for how long are asl_voice's.
//
//   board, first:   text, {"ok":true,"talk_limit_s":175} or {"ok":false,"error":"...","reason":"..."} and the end
//   browser:        binary, 1 byte of flags (0x01: the talk button is held), then 160 bytes of u-law or nothing
//   board:          binary, 1 byte of flags as in the UDP packets, then 160 bytes of u-law or nothing
//
// A browser that stops sending while the button is held is released by asl_voice after 300 ms.
#ifndef DVBT_ASL_WS_H
#define DVBT_ASL_WS_H

#include <netinet/tcp.h>

#define ASL_WS_MAX   8                           // asl_voice has four sessions and says so to the others
#define ASL_WS_FRAME 160

typedef struct { int cfd; char ip[48], user[32], role[16]; } AslWs;
static int g_asl_ws;                             // under g_asl_lock

// 0: sent, or the browser does not keep up and this one is left out. -1: the connection is broken.
static int asl_ws_send(int fd, int op, const void* data, size_t n) {
    uint8_t b[1024];
    size_t h = 2;
    if (n > sizeof(b) - 4) return -1;
    b[0] = (uint8_t)(0x80 | op);
    if (n < 126) b[1] = (uint8_t)n;
    else { b[1] = 126; b[2] = (uint8_t)(n >> 8); b[3] = (uint8_t)n; h = 4; }
    if (n) memcpy(b + h, data, n);
    ssize_t w = send(fd, b, h + n, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (w < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    return (size_t)w == h + n ? 0 : -1;
}

static void asl_ws_udp(int udp, const uint8_t id[16], uint32_t* seq, int flags, const uint8_t* sound) {
    uint8_t p[28 + ASL_WS_FRAME] = "ASV1";
    uint32_t n = htonl(++*seq);
    p[4] = 1; p[5] = (uint8_t)(flags & 1);
    memcpy(p + 8, &n, 4);
    memcpy(p + 12, id, 16);
    if (sound) memcpy(p + 28, sound, ASL_WS_FRAME);
    (void)!send(udp, p, sound ? sizeof(p) : 28, MSG_DONTWAIT);
}

// One whole frame at the start of b, unmasked in place. Returns its length, 0 when it is not complete, -1 when
// it is not one that the page sends.
static int asl_ws_frame(uint8_t* b, size_t have, int* op, uint8_t** data, size_t* n) {
    if (have < 2) return 0;
    size_t h = 6, len = b[1] & 0x7F;
    if (!(b[0] & 0x80) || !(b[1] & 0x80) || len == 127) return -1;      // in pieces, not masked, or too long
    if (len == 126) {
        if (have < 4) return 0;
        len = (size_t)b[2] << 8 | b[3];
        h = 8;
    }
    if (len > 1024) return -1;
    if (have < h + len) return 0;
    for (size_t i = 0; i < len; i++) b[h + i] ^= b[h - 4 + (i & 3)];
    *op = b[0] & 0x0F; *data = b + h; *n = len;
    return (int)(h + len);
}

static void* asl_ws_thread(void* arg) {
    AslWs* w = (AslWs*)arg;
    AslReq* a = (AslReq*)calloc(1, sizeof(*a));
    char* out = (char*)malloc(ASL_OUT_MAX);
    char id_hex[40] = "";
    int udp = -1, on = 1, port = 0, limit = 0;
    struct timeval tv = {0, 0};
    setsockopt(w->cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(w->cfd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    if (!a || !out) goto end;
    out[0] = '\0';                                // asl_voice may fail without a word
    strcpy(a->a2, "open");
    snprintf(a->user, sizeof(a->user), "%s", w->user);
    if (asl_voice(a, out) != 0 || json_get_str_dec(out, "session", id_hex, sizeof(id_hex)) != 0 || strlen(id_hex) != 32) {
        const char* no = out[0] == '{' ? out : "{\"ok\":false,\"error\":\"The node did not answer\"}";
        id_hex[0] = '\0';
        asl_ws_send(w->cfd, 1, no, strlen(no) < 900 ? strlen(no) : 0);
        goto end;
    }
    double v = 0;
    if (json_get_double(out, "udp_port", &v) == 0) port = (int)v;
    if (json_get_double(out, "talk_limit_s", &v) == 0) limit = (int)v;
    uint8_t id[16];
    for (int i = 0; i < 16; i++) { unsigned x = 0; sscanf(id_hex + 2 * i, "%2x", &x); id[i] = (uint8_t)x; }
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (udp < 0 || connect(udp, (struct sockaddr*)&to, sizeof(to)) != 0) goto end;
    dvbt_access_log(w->ip, w->user, w->role, "ASL_VOICE", "AllStarLink voice opened in a browser");
    char hi[64];
    snprintf(hi, sizeof(hi), "{\"ok\":true,\"talk_limit_s\":%d}", limit);
    if (asl_ws_send(w->cfd, 1, hi, strlen(hi)) != 0) goto end;

    uint8_t in[4096], p[512];
    size_t have = 0;
    uint32_t seq = 0;
    double beat = 0, ping = now_sec(), alive = ping;
    while (!g_stop) {
        double now = now_sec();
        if (now - alive > 20) break;             // the browser is gone without a word
        if (now - ping >= 5) { ping = now; if (asl_ws_send(w->cfd, 9, NULL, 0) != 0) break; }
        if (now - beat >= 1) { beat = now; asl_ws_udp(udp, id, &seq, 0, NULL); }     // the session goes on, nobody talks
        struct pollfd pf[2] = {{.fd = w->cfd, .events = POLLIN}, {.fd = udp, .events = POLLIN}};
        if (poll(pf, 2, 250) < 0 && errno != EINTR) break;
        if (pf[1].revents) {
            ssize_t n = recv(udp, p, sizeof(p), MSG_DONTWAIT);
            if ((n == 28 || n == 28 + ASL_WS_FRAME) && !memcmp(p, "ASV1\2", 5) && !memcmp(p + 12, id, 16)) {
                if (p[5] & 0x80) {
                    static const char gone[] = "{\"ok\":false,\"error\":\"The node has ended the voice\",\"reason\":\"ended\"}";
                    asl_ws_send(w->cfd, 1, gone, sizeof(gone) - 1);
                    break;
                }
                p[27] = p[5];                    // the flags, right in front of the sound
                if (asl_ws_send(w->cfd, 2, p + 27, (size_t)n - 27) != 0) break;
            } else if (n < 0 && errno == ECONNREFUSED) {     // asl_voice ended: the page opens a new session
                break;
            }
        }
        if (!pf[0].revents) continue;
        ssize_t r = recv(w->cfd, in + have, sizeof(in) - have, MSG_DONTWAIT);
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) break;
        if (r < 0) continue;
        have += (size_t)r;
        alive = now;
        size_t off = 0, n = 0;
        int len, op = 0;
        uint8_t* d = NULL;
        while ((len = asl_ws_frame(in + off, have - off, &op, &d, &n)) > 0) {
            if (op == 8) { len = -1; break; }
            if (op == 9) asl_ws_send(w->cfd, 10, d, n < 126 ? n : 0);
            if (op == 2 && (n == 1 || n == 1 + ASL_WS_FRAME)) {
                asl_ws_udp(udp, id, &seq, d[0], n > 1 ? d + 1 : NULL);
                beat = now;
            }
            off += (size_t)len;
        }
        if (len < 0) break;
        memmove(in, in + off, have - off);
        have -= off;
    }
end:
    if (id_hex[0] && a && out) {
        strcpy(a->a2, "close");
        snprintf(a->input, sizeof(a->input), "%s", id_hex);
        asl_voice(a, out);
    }
    asl_ws_send(w->cfd, 8, NULL, 0);
    if (udp >= 0) close(udp);
    close(w->cfd);
    free(out); free(a); free(w);
    pthread_mutex_lock(&g_asl_lock);
    g_asl_ws--;
    pthread_mutex_unlock(&g_asl_lock);
    return NULL;
}

// The host in a header, without http:// and the port
static void asl_ws_host(const char* req, const char* name, char* out, size_t sz) {
    const char* h = strcasestr(req, name);
    size_t i = 0;
    out[0] = '\0';
    if (!h) return;
    h += strlen(name);
    while (*h == ' ') h++;
    const char* s = strstr(h, "://");
    const char* e = strpbrk(h, "\r\n");
    if (s && e && s < e) h = s + 3;
    while (h[i] && h[i] != '\r' && h[i] != '\n' && h[i] != '/' && i + 1 < sz) { out[i] = h[i]; i++; }
    out[i] = '\0';
    char* c = strrchr(out, ':');
    if (c && !strchr(c, ']')) *c = '\0';
}

// GET /ws/asl of a paired device. Returns 1 when a thread now owns cfd, 0 when the caller closes it.
static int asl_ws_open(int cfd, const char* req, const char* ip, const char* user, int role) {
    char from[128], host[128];
    asl_ws_host(req, "\r\nOrigin:", from, sizeof(from));
    asl_ws_host(req, "\r\nHost:", host, sizeof(host));
    if (!dvbt_role_can_tx(role)) {
        send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
        return 0;
    }
    if (from[0] && strcasecmp(from, host) != 0) {        // the cookie comes along from a page of anybody
        dvbt_access_log(ip, user, dvbt_role_to_str(role), "FORBIDDEN", "/ws/asl from another site");
        send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Not from this site\"}");
        return 0;
    }
    if (access(asl_bin(), X_OK) != 0) {
        send_json_ex(cfd, 404, "Not Found", NULL, "{\"ok\":false,\"error\":\"This image has no AllStarLink node\"}");
        return 0;
    }
    AslWs* w = (AslWs*)calloc(1, sizeof(*w));
    pthread_mutex_lock(&g_asl_lock);
    int full = !w || g_asl_ws >= ASL_WS_MAX;
    if (!full) g_asl_ws++;
    pthread_mutex_unlock(&g_asl_lock);
    if (full) {
        free(w);
        send_json_ex(cfd, 503, "Service Unavailable", NULL, "{\"ok\":false,\"error\":\"Too many browsers use the node's voice\"}");
        return 0;
    }
    w->cfd = cfd;
    snprintf(w->ip, sizeof(w->ip), "%s", ip);
    snprintf(w->user, sizeof(w->user), "%s", user);
    snprintf(w->role, sizeof(w->role), "%s", dvbt_role_to_str(role));
    pthread_t tid;
    int hand = ws_handshake(cfd, req);
    if (hand && pthread_create(&tid, NULL, asl_ws_thread, w) == 0) { pthread_detach(tid); return 1; }
    if (!hand) send_json_ex(cfd, 400, "Bad Request", NULL, "{\"ok\":false,\"error\":\"This is a WebSocket\"}");
    free(w);
    pthread_mutex_lock(&g_asl_lock);
    g_asl_ws--;
    pthread_mutex_unlock(&g_asl_lock);
    return 0;
}

#endif
