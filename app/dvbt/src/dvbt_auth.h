#ifndef DVBT_AUTH_H
#define DVBT_AUTH_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <errno.h>
#include <pthread.h>

// ============================================================================
// Access control shared by dvbt_tx_daemon (:8089) and dvbt_rx_daemon (:8088):
// device pairing. A client pairs once and keeps a permanent 256-bit token; a
// paired device is the admin. There are no user accounts.
//
// Files:
//   /boot/dvbt/auth.json        — {"pairing":false} turns pairing off (everybody is admin)
//   /boot/dvbt/paired.json      (mode 0600) — paired devices (SHA-256 of each token)
//   /tmp/dvbt_pair_code.txt     (mode 0600) — current 6-digit pairing code
//   /boot/dvbt/access.log       — last security events
//   /boot/dvbt/net_lock.json    — net-time RX frequency lock
// ============================================================================

#define DVBT_AUTH_RL_SLOTS     32

// A paired device is DVBT_ROLE_ADMIN and an unpaired one DVBT_ROLE_NONE; the
// roles in between are what the endpoints ask for (viewer: watch, operator:
// transmit) and no client holds one today.
#define DVBT_ROLE_NONE     0
#define DVBT_ROLE_VIEWER   1
#define DVBT_ROLE_MAIA     2
#define DVBT_ROLE_OPERATOR 3
#define DVBT_ROLE_OP_MAIA  4
#define DVBT_ROLE_ADMIN    5

#define DVBT_AUTH_FN static __attribute__((unused))

static inline const char* dvbt_auth_file_path(void) {
    const char* p = getenv("DVBT_AUTH_FILE");
    return (p && p[0]) ? p : "/boot/dvbt/auth.json";
}

static inline const char* dvbt_net_lock_file_path(void) {
    const char* p = getenv("DVBT_NET_LOCK_FILE");
    return (p && p[0]) ? p : "/boot/dvbt/net_lock.json";
}

static inline const char* dvbt_access_log_file_path(void) {
    const char* p = getenv("DVBT_ACCESS_LOG_FILE");
    return (p && p[0]) ? p : "/boot/dvbt/access.log";
}

static inline const char* dvbt_ntp_file_path(void) {
    const char* p = getenv("DVBT_NTP_FILE");
    return (p && p[0]) ? p : "/boot/dvbt/ntp.json";
}

// Power-loss-safe atomic file writer (temp file + fsync + atomic rename + dir fsync).
// Refuses to write under /boot/ unless /boot is an actual mounted SD partition (st_dev != /).
DVBT_AUTH_FN int dvbt_boot_sd_mounted(void) {
    struct stat sb_boot, sb_root;
    if (stat("/boot", &sb_boot) != 0 || stat("/", &sb_root) != 0) return 0;
    return (sb_boot.st_dev != sb_root.st_dev) ? 1 : 0;
}

DVBT_AUTH_FN int dvbt_atomic_write_file(const char* path, mode_t mode, const char* data, size_t len) {
    if (!path || !data) return -1;
    if (strncmp(path, "/boot/", 6) == 0 && !dvbt_boot_sd_mounted()) return -1;
    char tmp[320];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w <= 0) {
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (size_t)w;
    }
    (void)fsync(fd);
    if (close(fd) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    const char* slash = strrchr(path, '/');
    if (slash && slash > path) {
        char dir[320];
        size_t dlen = (size_t)(slash - path);
        if (dlen < sizeof(dir)) {
            memcpy(dir, path, dlen);
            dir[dlen] = '\0';
            int dfd = open(dir, O_RDONLY);
            if (dfd >= 0) {
                (void)fsync(dfd);
                close(dfd);
            }
        }
    }
    return 0;
}

static inline const char* dvbt_role_to_str(int r) {
    if (r >= DVBT_ROLE_ADMIN)    return "admin";
    if (r == DVBT_ROLE_OP_MAIA)  return "operator_maia";
    if (r == DVBT_ROLE_OPERATOR) return "operator";
    if (r == DVBT_ROLE_MAIA)     return "maia";
    if (r >= DVBT_ROLE_VIEWER)   return "viewer";
    return "none";
}

static inline int dvbt_role_can_tx(int r) {
    return (r >= DVBT_ROLE_OPERATOR);
}

static inline int dvbt_role_can_maia(int r) {
    return (r == DVBT_ROLE_MAIA || r == DVBT_ROLE_OP_MAIA || r >= DVBT_ROLE_ADMIN);
}

static inline int dvbt_role_is_admin(int r) {
    return (r >= DVBT_ROLE_ADMIN);
}

// ---- Minimal FIPS 180-4 SHA-256 -------------------------------------------
static inline uint32_t dvbt_rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

DVBT_AUTH_FN void dvbt_sha256(const uint8_t* msg, size_t len, uint8_t out[32]) {
    static const uint32_t K[64] = {
        0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
        0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
        0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
        0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
        0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
        0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
        0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
        0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
    };
    uint32_t h[8] = {
        0x6a09e667U,0xbb67ae85U,0x3c6ef372U,0xa54ff53aU,
        0x510e527fU,0x9b05688cU,0x1f83d9abU,0x5be0cd19U
    };
    size_t padded = ((len + 9 + 63) / 64) * 64;
    uint8_t stack_buf[256];
    uint8_t* buf = (padded <= sizeof(stack_buf)) ? stack_buf : (uint8_t*)malloc(padded);
    if (!buf) return;
    memset(buf, 0, padded);
    if (len > 0) memcpy(buf, msg, len);
    buf[len] = 0x80;
    uint64_t bit_len = (uint64_t)len * 8ULL;
    for (int i = 0; i < 8; ++i) buf[padded - 1 - i] = (uint8_t)((bit_len >> (i * 8)) & 0xFFU);

    for (size_t off = 0; off < padded; off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = ((uint32_t)buf[off + 4*i] << 24) | ((uint32_t)buf[off + 4*i + 1] << 16) |
                   ((uint32_t)buf[off + 4*i + 2] << 8) | (uint32_t)buf[off + 4*i + 3];
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = dvbt_rotr32(w[i-15], 7) ^ dvbt_rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
            uint32_t s1 = dvbt_rotr32(w[i-2], 17) ^ dvbt_rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = dvbt_rotr32(e, 6) ^ dvbt_rotr32(e, 11) ^ dvbt_rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = dvbt_rotr32(a, 2) ^ dvbt_rotr32(a, 13) ^ dvbt_rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    if (buf != stack_buf) free(buf);
    for (int i = 0; i < 8; ++i) {
        out[4*i]     = (uint8_t)(h[i] >> 24);
        out[4*i + 1] = (uint8_t)(h[i] >> 16);
        out[4*i + 2] = (uint8_t)(h[i] >> 8);
        out[4*i + 3] = (uint8_t)(h[i] & 0xFFU);
    }
}

DVBT_AUTH_FN void dvbt_bytes_to_hex(const uint8_t* in, size_t n, char* out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        out[2*i]     = hx[(in[i] >> 4) & 0xFU];
        out[2*i + 1] = hx[in[i] & 0xFU];
    }
    out[2*n] = '\0';
}

static int dvbt_ct_eq(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb) return 0;
    unsigned char diff = 0;
    for (size_t i = 0; i < la; ++i) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

DVBT_AUTH_FN int dvbt_rand_hex(size_t nbytes, char* out_hex) {
    uint8_t buf[64];
    if (nbytes > 32) nbytes = 32;
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd >= 0) {
        while (got < nbytes) {
            size_t want = nbytes - got;
            if (want > 32) want = 32;
            ssize_t r = read(fd, buf + got, want);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
#ifdef SYS_getrandom
    // /dev/urandom unavailable (e.g. no free file descriptor): the getrandom
    // syscall needs no fd and reads the same kernel pool.
    while (got < nbytes) {
        long r = syscall(SYS_getrandom, buf + got, nbytes - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
#endif
    if (got < nbytes) {
        // No kernel randomness: fail rather than hand out a guessable value.
        // The empty string is never a valid token.
        out_hex[0] = '\0';
        return -1;
    }
    dvbt_bytes_to_hex(buf, nbytes, out_hex);
    return 0;
}

static int dvbt_auth_jstr(const char* b, const char* k, char* out, size_t sz) {
    if (!b || !k || !out || sz == 0) return -1;
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", k);
    const char* p = strstr(b, pat);
    if (!p) return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p) return -1;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return -1;
    p++;
    size_t j = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            char c = *p;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            if (j + 1 < sz) out[j++] = c;
            p++;
        } else {
            if (j + 1 < sz) out[j++] = *p;
            p++;
        }
    }
    if (*p != '"') return -1;
    out[j] = '\0';
    return 0;
}

static int dvbt_auth_jbool(const char* b, const char* k, int* out) {
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", k);
    const char* p = strstr(b, pat);
    if (!p) return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p) return -1;
    while (*p == ':' || *p == ' ' || *p == '\t') p++;
    if (strncmp(p, "true", 4) == 0 || *p == '1') { *out = 1; return 0; }
    if (strncmp(p, "false", 5) == 0 || *p == '0') { *out = 0; return 0; }
    return -1;
}

static int dvbt_auth_jll(const char* b, const char* k, long long* out) {
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", k);
    const char* p = strstr(b, pat);
    if (!p) return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p) return -1;
    *out = strtoll(p + 1, NULL, 10);
    return 0;
}

DVBT_AUTH_FN void dvbt_auth_sanitize_text(const char* in, char* out, size_t sz) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < sz; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (c >= 0x20 && c <= 0x7E && c != '"' && c != '\\' && c != '<' && c != '>' && c != '\n' && c != '\r') {
            out[j++] = (char)c;
        }
    }
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = '\0';
}

// ---- Config (/boot/dvbt/auth.json) ------------------------------------------
typedef struct {
    int pairing;   // device pairing is on (the default)
} DvbtAuthConfig;

static void dvbt_auth_load(DvbtAuthConfig* cfg) {
    cfg->pairing = 1;    // on unless auth.json says "pairing":false
    FILE* f = fopen(dvbt_auth_file_path(), "r");
    if (!f) return;
    char buf[512] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    int pr = 1;
    if (dvbt_auth_jbool(buf, "pairing", &pr) == 0) cfg->pairing = pr ? 1 : 0;
}

static int dvbt_auth_is_hex64(const char* s) {
    if (!s || strlen(s) != 64) return 0;
    for (int i = 0; i < 64; ++i) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    }
    return 1;
}

static int dvbt_auth_extract_token(const char* req, const char* raw_path, char out_tok[65]) {
    out_tok[0] = '\0';
    const char* hdr_end = strstr(req, "\r\n\r\n");
    // 1. Authorization: Bearer <64-hex>
    const char* a = strcasestr(req, "\r\nAuthorization:");
    if (a && (!hdr_end || a < hdr_end)) {
        a += 16;
        while (*a == ' ' || *a == '\t') a++;
        if (strncasecmp(a, "Bearer ", 7) == 0) {
            a += 7;
            while (*a == ' ') a++;
            size_t i = 0;
            while (i < 64 && a[i] && a[i] != '\r' && a[i] != '\n' && a[i] != ' ') {
                out_tok[i] = a[i]; i++;
            }
            out_tok[i] = '\0';
            if (dvbt_auth_is_hex64(out_tok)) return 1;
            out_tok[0] = '\0';
        }
    }
    // 2. Cookie: ... dvbt_auth=<64-hex> (scans ALL Cookie headers for HTTP/2 reverse proxies)
    const char* scan = req;
    while (scan && (!hdr_end || scan < hdr_end)) {
        const char* ck = strcasestr(scan, "\r\nCookie:");
        if (!ck || (hdr_end && ck >= hdr_end)) break;
        const char* line_end = strstr(ck + 2, "\r\n");
        const char* p = strstr(ck, "dvbt_auth=");
        if (p && (!line_end || p < line_end)) {
            p += 10;
            size_t i = 0;
            while (i < 64 && p[i] && p[i] != ';' && p[i] != '\r' && p[i] != '\n' && p[i] != ' ') {
                out_tok[i] = p[i]; i++;
            }
            out_tok[i] = '\0';
            if (dvbt_auth_is_hex64(out_tok)) return 1;
            out_tok[0] = '\0';
        }
        scan = line_end ? line_end : NULL;
    }
    // 3. Query string: ?token=<64-hex> or &token=<64-hex>. A token in a URL ends up
    //    in browser history, Referer headers and proxy logs, so it is accepted only
    //    where the browser cannot send a header: the MPEG-TS player (.../stream.ts)
    //    and the WebSockets (/ws/tx, /ws/asl).
    if (raw_path) {
        const char* q = strchr(raw_path, '?');
        size_t plen = q ? (size_t)(q - raw_path) : 0;
        int url_tok_ok = (plen >= 10 && strncmp(q - 10, "/stream.ts", 10) == 0) ||
                         (plen >= 6 && strncmp(q - 6, "/ws/tx", 6) == 0) ||
                         (plen >= 7 && strncmp(q - 7, "/ws/asl", 7) == 0);
        if (q && url_tok_ok) {
            const char* p = strstr(q, "token=");
            if (p && (p == q + 1 || *(p - 1) == '&')) {
                p += 6;
                size_t i = 0;
                while (i < 64 && p[i] && p[i] != '&' && p[i] != ' ' && p[i] != '\r' && p[i] != '\n') {
                    out_tok[i] = p[i]; i++;
                }
                out_tok[i] = '\0';
                if (dvbt_auth_is_hex64(out_tok)) return 1;
                out_tok[0] = '\0';
            }
        }
    }
    return 0;
}

// ---- Device pairing --------------------------------------------------------
// A client (the web pages, the WW7ATS app) pairs once and keeps a permanent
// 256-bit token, like a paired Bluetooth device. While no device is paired the
// first one to ask is accepted; later ones must give the 6-digit code that the
// board shows on its /pair page. The board stores a SHA-256 of each token, not
// the token. A paired device has the admin role.
#define DVBT_PAIR_MAX      16
#define DVBT_PAIR_CODE_TTL 600

typedef struct {
    char      id[12];
    char      name[40];
    char      hash[68];
    long long created;
} DvbtPairDev;

static inline const char* dvbt_pair_file_path(void) {
    const char* p = getenv("DVBT_PAIR_FILE");
    if (p && p[0]) return p;
    // Without the SD card the pairings live in RAM and are gone after a reboot.
    return dvbt_boot_sd_mounted() ? "/boot/dvbt/paired.json" : "/tmp/dvbt_paired.json";
}

static inline const char* dvbt_pair_code_file_path(void) {
    const char* p = getenv("DVBT_PAIR_CODE_FILE");
    return (p && p[0]) ? p : "/tmp/dvbt_pair_code.txt";
}

static void dvbt_pair_token_hash(const char* tok, char out_hex[65]) {
    uint8_t d[32];
    dvbt_sha256((const uint8_t*)tok, strlen(tok), d);
    dvbt_bytes_to_hex(d, 32, out_hex);
}

// One device per line. "name" is last: it is the only free text, and the keys
// before it are found first whatever it holds.
static int dvbt_pair_load(DvbtPairDev devs[DVBT_PAIR_MAX]) {
    FILE* f = fopen(dvbt_pair_file_path(), "r");
    if (!f) return 0;
    char line[320];
    int cnt = 0;
    while (cnt < DVBT_PAIR_MAX && fgets(line, sizeof(line), f)) {
        DvbtPairDev* d = &devs[cnt];
        memset(d, 0, sizeof(*d));
        if (dvbt_auth_jstr(line, "id", d->id, sizeof(d->id)) != 0 || !d->id[0]) continue;
        if (dvbt_auth_jstr(line, "hash", d->hash, sizeof(d->hash)) != 0 || !dvbt_auth_is_hex64(d->hash)) continue;
        (void)dvbt_auth_jll(line, "created", &d->created);
        const char* nm = strstr(line, "\"name\":");
        if (nm) (void)dvbt_auth_jstr(nm, "name", d->name, sizeof(d->name));
        cnt++;
    }
    fclose(f);
    return cnt;
}

static int dvbt_pair_save(const DvbtPairDev* devs, int cnt) {
    char buf[DVBT_PAIR_MAX * 224 + 8];
    size_t off = 0;
    for (int i = 0; i < cnt; ++i) {
        int n = snprintf(buf + off, sizeof(buf) - off,
                         "{\"id\":\"%s\",\"hash\":\"%s\",\"created\":%lld,\"name\":\"%s\"}\n",
                         devs[i].id, devs[i].hash, devs[i].created, devs[i].name);
        if (n <= 0 || (size_t)n >= sizeof(buf) - off) return -1;
        off += (size_t)n;
    }
    return dvbt_atomic_write_file(dvbt_pair_file_path(), 0600, buf, off);
}

DVBT_AUTH_FN int dvbt_pair_count(void) {
    DvbtPairDev devs[DVBT_PAIR_MAX];
    return dvbt_pair_load(devs);
}

// 1 when tok is the token of a paired device (its name and id are copied out).
static int dvbt_pair_token_valid(const char* tok, char* out_name, size_t name_sz, char* out_id, size_t id_sz) {
    if (!dvbt_auth_is_hex64(tok)) return 0;
    DvbtPairDev devs[DVBT_PAIR_MAX];
    int cnt = dvbt_pair_load(devs);
    if (cnt <= 0) return 0;
    char h[65];
    dvbt_pair_token_hash(tok, h);
    int hit = -1;
    for (int i = 0; i < cnt; ++i) {
        if (dvbt_ct_eq(devs[i].hash, h)) hit = i;
    }
    if (hit < 0) return 0;
    if (out_name && name_sz > 0) snprintf(out_name, name_sz, "%s", devs[hit].name);
    if (out_id && id_sz > 0) snprintf(out_id, id_sz, "%s", devs[hit].id);
    return 1;
}

// Pairs a new device: 0 = done (token and id copied out), -1 = no randomness or
// the list could not be stored, -2 = the list is full.
DVBT_AUTH_FN int dvbt_pair_add(const char* name, char out_tok[65], char out_id[12]) {
    DvbtPairDev devs[DVBT_PAIR_MAX];
    int cnt = dvbt_pair_load(devs);
    out_tok[0] = '\0';
    out_id[0] = '\0';
    if (cnt >= DVBT_PAIR_MAX) return -2;
    char id_hex[9];
    if (dvbt_rand_hex(32, out_tok) != 0 || dvbt_rand_hex(4, id_hex) != 0) { out_tok[0] = '\0'; return -1; }
    DvbtPairDev* d = &devs[cnt];
    memset(d, 0, sizeof(*d));
    snprintf(d->id, sizeof(d->id), "%s", id_hex);
    dvbt_auth_sanitize_text(name ? name : "", d->name, sizeof(d->name));
    if (!d->name[0]) snprintf(d->name, sizeof(d->name), "Device %s", id_hex);
    dvbt_pair_token_hash(out_tok, d->hash);
    d->created = (long long)time(NULL);
    if (dvbt_pair_save(devs, cnt + 1) != 0) { out_tok[0] = '\0'; return -1; }
    snprintf(out_id, 12, "%s", d->id);
    return 0;
}

// 1 = removed, 0 = no such device, -1 = the list could not be stored.
DVBT_AUTH_FN int dvbt_pair_remove(const char* id) {
    DvbtPairDev devs[DVBT_PAIR_MAX];
    int cnt = dvbt_pair_load(devs);
    int hit = -1;
    for (int i = 0; i < cnt; ++i) {
        if (id && id[0] && strcmp(devs[i].id, id) == 0) hit = i;
    }
    if (hit < 0) return 0;
    if (hit < cnt - 1) memmove(&devs[hit], &devs[hit + 1], (size_t)(cnt - 1 - hit) * sizeof(DvbtPairDev));
    return dvbt_pair_save(devs, cnt - 1) == 0 ? 1 : -1;
}

// The current pairing code; a new one is drawn when there is none or it has
// expired. 0 = ok.
DVBT_AUTH_FN int dvbt_pair_code_get(char out[8], long* out_ttl) {
    time_t now = time(NULL);
    FILE* f = fopen(dvbt_pair_code_file_path(), "r");
    if (f) {
        char c[8] = {0};
        long long exp = 0;
        int nf = fscanf(f, "%6s %lld", c, &exp);
        fclose(f);
        // exp further away than one lifetime: the clock was set back, start over
        if (nf == 2 && strlen(c) == 6 && exp > (long long)now && exp <= (long long)now + DVBT_PAIR_CODE_TTL) {
            snprintf(out, 8, "%s", c);
            if (out_ttl) *out_ttl = (long)(exp - (long long)now);
            return 0;
        }
    }
    char hx[9];
    if (dvbt_rand_hex(4, hx) != 0) { out[0] = '\0'; return -1; }
    snprintf(out, 8, "%06lu", strtoul(hx, NULL, 16) % 1000000UL);
    char buf[48];
    int n = snprintf(buf, sizeof(buf), "%s %lld\n", out, (long long)now + DVBT_PAIR_CODE_TTL);
    if (n <= 0 || dvbt_atomic_write_file(dvbt_pair_code_file_path(), 0600, buf, (size_t)n) != 0) { out[0] = '\0'; return -1; }
    if (out_ttl) *out_ttl = DVBT_PAIR_CODE_TTL;
    return 0;
}

// 1 when code is the current pairing code. A code works once: the next device
// gets a new one.
DVBT_AUTH_FN int dvbt_pair_code_check(const char* code) {
    char cur[8];
    if (!code || strlen(code) != 6) return 0;
    if (dvbt_pair_code_get(cur, NULL) != 0) return 0;
    if (!dvbt_ct_eq(cur, code)) return 0;
    (void)unlink(dvbt_pair_code_file_path());
    return 1;
}

// 1 when ip is on a private (home) network or is this board itself. The TLS
// front end connects from 127.0.0.2, which is neither: its client is unknown.
DVBT_AUTH_FN int dvbt_peer_is_lan(const char* ip) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!ip || sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
    if (a == 10) return 1;
    if (a == 172 && b >= 16 && b <= 31) return 1;
    if (a == 192 && b == 168) return 1;
    if (a == 169 && b == 254) return 1;
    if (a == 127 && b == 0 && c == 0 && d == 1) return 1;
    return 0;
}

// Returns 1 if the request is authorized: it carries the token of a paired
// device (the admin), or pairing is turned off (everybody is the admin).
static int dvbt_auth_check_request_role(const char* req, const char* raw_path,
                                        char* out_user, size_t user_sz, int* out_role) {
    DvbtAuthConfig cfg;
    dvbt_auth_load(&cfg);
    if (out_user && user_sz > 0) out_user[0] = '\0';
    if (!cfg.pairing) {
        if (out_role) *out_role = DVBT_ROLE_ADMIN;
        return 1;
    }
    if (out_role) *out_role = DVBT_ROLE_NONE;
    char tok[65];
    if (!dvbt_auth_extract_token(req, raw_path, tok)) return 0;
    if (!dvbt_pair_token_valid(tok, out_user, user_sz, NULL, 0)) return 0;
    if (out_role) *out_role = DVBT_ROLE_ADMIN;
    return 1;
}

DVBT_AUTH_FN int dvbt_auth_check_request(const char* req, const char* raw_path) {
    return dvbt_auth_check_request_role(req, raw_path, NULL, 0, NULL);
}

// ---- Per-IP Exponential Rate Limiter ---------------------------------------
typedef struct {
    char   ip[48];
    int    fails;
    time_t lock_until;
    time_t last_seen;
} DvbtRateSlot;

typedef struct {
    DvbtRateSlot slots[DVBT_AUTH_RL_SLOTS];
} DvbtRateTable;

// The TX daemon forwards /rx/* requests to the RX daemon over loopback and names
// the real client in an X-DVBT-Client-IP header. That header is believed only
// from 127.0.0.1: any other peer could put what it likes there, to dodge the
// pairing-code backoff or to lock somebody else out. (S99dvbt makes its TLS socat
// connect from 127.0.0.2, so those clients are not believed either.)
DVBT_AUTH_FN void dvbt_auth_client_ip(const char* req, const char* peer_ip, char out[48]) {
    const char* hdr_end = strstr(req, "\r\n\r\n");
    const char* h = (peer_ip && strcmp(peer_ip, "127.0.0.1") == 0) ? strcasestr(req, "\r\nX-DVBT-Client-IP:") : NULL;
    if (h && (!hdr_end || h < hdr_end)) {
        h += 19;
        while (*h == ' ' || *h == '\t') h++;
        size_t i = 0;
        while (i < 47 && h[i] && h[i] != '\r' && h[i] != '\n' && h[i] != ',' && h[i] != ' ') {
            out[i] = h[i]; i++;
        }
        out[i] = '\0';
        if (i >= 3) return;
    }
    snprintf(out, 48, "%.47s", (peer_ip && peer_ip[0]) ? peer_ip : "unknown");
}

DVBT_AUTH_FN int dvbt_rl_check(DvbtRateTable* rt, const char* ip, long* out_wait) {
    time_t now = time(NULL);
    for (int i = 0; i < DVBT_AUTH_RL_SLOTS; ++i) {
        if (rt->slots[i].ip[0] && strcmp(rt->slots[i].ip, ip) == 0) {
            if (rt->slots[i].lock_until > now) {
                if (out_wait) *out_wait = (long)(rt->slots[i].lock_until - now);
                return 0;
            }
            return 1;
        }
    }
    return 1;
}

DVBT_AUTH_FN void dvbt_rl_record_fail(DvbtRateTable* rt, const char* ip, int thresh, long base_lock_sec) {
    time_t now = time(NULL);
    int idx = -1, oldest = 0;
    for (int i = 0; i < DVBT_AUTH_RL_SLOTS; ++i) {
        if (rt->slots[i].ip[0] && strcmp(rt->slots[i].ip, ip) == 0) { idx = i; break; }
        if (!rt->slots[i].ip[0]) { idx = i; break; }
        if (rt->slots[i].last_seen < rt->slots[oldest].last_seen) oldest = i;
    }
    if (idx < 0) idx = oldest;
    if (strcmp(rt->slots[idx].ip, ip) != 0) {
        snprintf(rt->slots[idx].ip, sizeof(rt->slots[idx].ip), "%s", ip);
        rt->slots[idx].fails = 0;
        rt->slots[idx].lock_until = 0;
    }
    rt->slots[idx].fails++;
    rt->slots[idx].last_seen = now;
    if (rt->slots[idx].fails >= thresh) {
        // 1x, 2x, 4x, 8x, then 16x for good: cap the exponent, not the result,
        // so a long run of failures cannot shift past the width of long.
        int doublings = (rt->slots[idx].fails / thresh) - 1;
        if (doublings > 4) doublings = 4;
        long mult = 1L << doublings;
        rt->slots[idx].lock_until = now + base_lock_sec * mult;
    }
}

DVBT_AUTH_FN void dvbt_rl_clear(DvbtRateTable* rt, const char* ip) {
    for (int i = 0; i < DVBT_AUTH_RL_SLOTS; ++i) {
        if (rt->slots[i].ip[0] && strcmp(rt->slots[i].ip, ip) == 0) {
            rt->slots[i].fails = 0;
            rt->slots[i].lock_until = 0;
            return;
        }
    }
}

DVBT_AUTH_FN int dvbt_req_is_https(const char* req) {
    const char* hdr_end = strstr(req, "\r\n\r\n");
    const char* h = strcasestr(req, "\r\nX-Forwarded-Proto:");
    if (h && (!hdr_end || h < hdr_end)) {
        h += 20;
        while (*h == ' ' || *h == '\t') h++;
        if (strncasecmp(h, "https", 5) == 0) return 1;
    }
    return 0;
}

// ---- Net-Time RX Frequency Lock (/boot/dvbt/net_lock.json) -----------------
typedef struct {
    int manual;        // 1 = RX locked for non-admins right now
    int sched_enabled; // 1 = automatic schedule active
    int day;           // -1 = every day, 0 = Sun .. 6 = Sat
    int start_min;     // 0..1439 (local minutes from midnight)
    int end_min;       // 0..1439 (local minutes from midnight)
    int tz_offset_min; // offset from UTC in minutes (e.g. -480 for PST, -420 for PDT)
} DvbtNetLock;

DVBT_AUTH_FN void dvbt_net_lock_load(DvbtNetLock* nl) {
    nl->manual = 0;
    nl->sched_enabled = 0;
    nl->day = -1;
    nl->start_min = 1140; // 19:00
    nl->end_min = 1260;   // 21:00
    nl->tz_offset_min = -480;
    FILE* f = fopen(dvbt_net_lock_file_path(), "r");
    if (!f) return;
    char buf[512] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    int b = 0;
    long long v = 0;
    if (dvbt_auth_jbool(buf, "manual", &b) == 0) nl->manual = b ? 1 : 0;
    if (dvbt_auth_jbool(buf, "sched_enabled", &b) == 0) nl->sched_enabled = b ? 1 : 0;
    if (dvbt_auth_jll(buf, "day", &v) == 0 && v >= -1 && v <= 6) nl->day = (int)v;
    if (dvbt_auth_jll(buf, "start_min", &v) == 0 && v >= 0 && v < 1440) nl->start_min = (int)v;
    if (dvbt_auth_jll(buf, "end_min", &v) == 0 && v >= 0 && v < 1440) nl->end_min = (int)v;
    if (dvbt_auth_jll(buf, "tz_offset_min", &v) == 0 && v >= -720 && v <= 840) nl->tz_offset_min = (int)v;
}

DVBT_AUTH_FN int dvbt_net_lock_save(const DvbtNetLock* nl) {
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "{\"manual\":%s,\"sched_enabled\":%s,\"day\":%d,\"start_min\":%d,\"end_min\":%d,\"tz_offset_min\":%d}\n",
                     nl->manual ? "true" : "false",
                     nl->sched_enabled ? "true" : "false",
                     nl->day, nl->start_min, nl->end_min, nl->tz_offset_min);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return -1;
    return dvbt_atomic_write_file(dvbt_net_lock_file_path(), 0644, buf, (size_t)n);
}

DVBT_AUTH_FN int dvbt_net_lock_is_active(const DvbtNetLock* nl) {
    if (!nl) return 0;
    if (nl->manual) return 1;
    if (!nl->sched_enabled) return 0;
    time_t adj = time(NULL) + (time_t)nl->tz_offset_min * 60;
    struct tm tm_loc;
    if (!gmtime_r(&adj, &tm_loc)) return 0;
    int cur_min = tm_loc.tm_hour * 60 + tm_loc.tm_min;
    int wday = tm_loc.tm_wday;
    if (nl->start_min <= nl->end_min) {
        if (nl->day >= 0 && wday != nl->day) return 0;
        return (cur_min >= nl->start_min && cur_min < nl->end_min) ? 1 : 0;
    } else {
        // Overnight window (e.g. 23:00 -> 01:00)
        if (cur_min >= nl->start_min) {
            return (nl->day < 0 || wday == nl->day) ? 1 : 0;
        }
        if (cur_min < nl->end_min) {
            int prev_day = (wday + 6) % 7;
            return (nl->day < 0 || prev_day == nl->day) ? 1 : 0;
        }
        return 0;
    }
}

// ---- Ring-Capped Access Log (/boot/dvbt/access.log, mode 0600) -------------
#define DVBT_ACCESS_LOG_MAX 200

DVBT_AUTH_FN void dvbt_access_log(const char* ip, const char* user, const char* role,
                                  const char* event, const char* detail) {
    char ip_c[48] = "", u_c[32] = "", r_c[24] = "", ev_c[32] = "", dt_c[128] = "";
    dvbt_auth_sanitize_text(ip ? ip : "", ip_c, sizeof(ip_c));
    dvbt_auth_sanitize_text(user ? user : "", u_c, sizeof(u_c));
    dvbt_auth_sanitize_text(role ? role : "", r_c, sizeof(r_c));
    dvbt_auth_sanitize_text(event ? event : "", ev_c, sizeof(ev_c));
    dvbt_auth_sanitize_text(detail ? detail : "", dt_c, sizeof(dt_c));

    const char* path = dvbt_access_log_file_path();
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return;
    FILE* f = fdopen(fd, "a");
    if (!f) { close(fd); return; }
    fprintf(f, "{\"ts\":%lld,\"ip\":\"%s\",\"user\":\"%s\",\"role\":\"%s\",\"event\":\"%s\",\"detail\":\"%s\"}\n",
            (long long)time(NULL), ip_c, u_c, r_c, ev_c, dt_c);
    fclose(f);

    // Compact to newest DVBT_ACCESS_LOG_MAX entries if file grows past ~48 KB
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 48 * 1024) {
        FILE* fr = fopen(path, "r");
        if (!fr) return;
        char* ring[DVBT_ACCESS_LOG_MAX];
        memset(ring, 0, sizeof(ring));
        size_t total = 0;
        char line[384];
        while (fgets(line, sizeof(line), fr)) {
            size_t slot = total % DVBT_ACCESS_LOG_MAX;
            free(ring[slot]);
            ring[slot] = strdup(line);
            total++;
        }
        fclose(fr);
        int fd2 = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd2 >= 0) {
            FILE* fw = fdopen(fd2, "w");
            if (fw) {
                size_t keep = (total < DVBT_ACCESS_LOG_MAX) ? total : DVBT_ACCESS_LOG_MAX;
                size_t start = total - keep;
                for (size_t i = 0; i < keep; ++i) {
                    const char* s = ring[(start + i) % DVBT_ACCESS_LOG_MAX];
                    if (s) fputs(s, fw);
                }
                fclose(fw);
            } else {
                close(fd2);
            }
        }
        for (int i = 0; i < DVBT_ACCESS_LOG_MAX; ++i) free(ring[i]);
    }
}

// ---- Last control change (issue 16) -----------------------------------------
// Several controllers (web pages, the phone apps) share a board and only poll its status. The daemon
// keeps who last changed its configuration and what, and puts it in its status JSON as "last_change",
// so every controller can tell its user that someone else retuned or keyed the board. Notice only:
// nothing is refused. Per process (the RX and TX daemons each have their own).
static pthread_mutex_t g_dvbt_chg_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct { unsigned seq; time_t ts; char ip[48], by[40], event[32], detail[128]; } g_dvbt_chg;

DVBT_AUTH_FN void dvbt_control_change(const char* ip, const char* user, const char* event, const char* detail) {
    pthread_mutex_lock(&g_dvbt_chg_mtx);
    g_dvbt_chg.seq++;
    g_dvbt_chg.ts = time(NULL);
    dvbt_auth_sanitize_text(ip ? ip : "", g_dvbt_chg.ip, sizeof(g_dvbt_chg.ip));
    dvbt_auth_sanitize_text(user ? user : "", g_dvbt_chg.by, sizeof(g_dvbt_chg.by));
    dvbt_auth_sanitize_text(event ? event : "", g_dvbt_chg.event, sizeof(g_dvbt_chg.event));
    dvbt_auth_sanitize_text(detail ? detail : "", g_dvbt_chg.detail, sizeof(g_dvbt_chg.detail));
    pthread_mutex_unlock(&g_dvbt_chg_mtx);
}

// {"seq":N,"age_s":S,"by":"device name","ip":"..","event":"RX_TUNE","detail":".."}; seq 0 = none since start
DVBT_AUTH_FN int dvbt_control_change_json(char* out, size_t sz) {
    pthread_mutex_lock(&g_dvbt_chg_mtx);
    int n;
    if (!g_dvbt_chg.seq) n = snprintf(out, sz, "{\"seq\":0}");
    else n = snprintf(out, sz, "{\"seq\":%u,\"age_s\":%lld,\"by\":\"%s\",\"ip\":\"%s\",\"event\":\"%s\",\"detail\":\"%s\"}",
                      g_dvbt_chg.seq, (long long)(time(NULL) - g_dvbt_chg.ts), g_dvbt_chg.by, g_dvbt_chg.ip,
                      g_dvbt_chg.event, g_dvbt_chg.detail);
    pthread_mutex_unlock(&g_dvbt_chg_mtx);
    return n;
}

// A control action: the access log entry and the last-change record
DVBT_AUTH_FN void dvbt_access_log_ctl(const char* ip, const char* user, const char* role,
                                      const char* event, const char* detail) {
    dvbt_access_log(ip, user, role, event, detail);
    dvbt_control_change(ip, user, event, detail);
}

// ---- Control claim (issue 16) ------------------------------------------------
// A soft lock on the board's live configuration, shared by the RX and TX daemons through one file in
// /tmp (gone at reboot). A controller claims the board with a purpose and a time to live and renews it
// while it works. While a claim is held, requests from any other controller that retune the receiver
// or configure / key the transmitter are refused with 423 and the owner's name. Another controller can
// (in enforcing mode; the default is warn-only, see dvbt_claim_warn_only) take the claim over, but only with an explicit {"override":true}: its user is asked first, the
// take-over is logged, and the previous owner sees it as the board's last change. Nothing a remote
// party does moves the board without that deliberate step.
// Stopping or inhibiting the transmitter is never refused: anybody may take a station off the air.
// Owner identity: the paired device id ("dev:<id>"), or the client address when pairing is off.
// Besides explicit claims, the TX daemon holds an automatic one for whoever started the transmitter,
// for as long as it is on the air (short time to live, renewed by the daemon, dropped at TX stop).
#define DVBT_CLAIM_TTL_DEFAULT 120
#define DVBT_CLAIM_TTL_MIN     10
#define DVBT_CLAIM_TTL_MAX     43200          // 12 h (a long unattended test)

typedef struct {
    int       active;                         // a claim is held and has not expired
    int       autohold;                       // held by the TX daemon while its owner's transmission runs
    char      key[64], name[40], ip[48], purpose[64];
    long long since, expires;                 // CLOCK_MONOTONIC seconds (wall time jumps at NTP sync)
} DvbtClaim;

static inline const char* dvbt_claim_file_path(void) {
    const char* e = getenv("DVBT_CLAIM_FILE");
    return (e && e[0]) ? e : "/tmp/dvbt_control_claim.json";
}

// Warn-only mode, the default: claims are kept and shown, but another controller's request is let
// through and only logged (and the owner sees it as the board's last change). Clients without a
// take-over dialog (the phone and Windows apps) keep working.
// Enforcing: the file /boot/dvbt/control_claim_mode holding the word enforce (or DVBT_CLAIM_MODE=enforce):
// another controller's request is refused (423) until it takes the claim over.
static inline int dvbt_claim_warn_only(void) {
    const char* e = getenv("DVBT_CLAIM_MODE");
    if (e && e[0]) return strncmp(e, "enforce", 7) != 0;
    char b[12] = {0};
    FILE* f = fopen("/boot/dvbt/control_claim_mode", "r");
    if (!f) return 1;
    size_t n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    return !(n >= 7 && strncmp(b, "enforce", 7) == 0);
}

static inline long long dvbt_claim_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec;
}

// The requester's identity for the claim: "dev:<paired id>" or "ip:<address>"
DVBT_AUTH_FN void dvbt_claim_request_key(const char* req, const char* raw_path, const char* client_ip,
                                         char* out, size_t sz) {
    char tok[65], id[16] = "";
    if (dvbt_auth_extract_token(req, raw_path, tok) && dvbt_pair_token_valid(tok, NULL, 0, id, sizeof(id)) && id[0])
        snprintf(out, sz, "dev:%s", id);
    else
        snprintf(out, sz, "ip:%s", client_ip ? client_ip : "");
}

DVBT_AUTH_FN int dvbt_claim_load(DvbtClaim* c) {
    memset(c, 0, sizeof(*c));
    FILE* f = fopen(dvbt_claim_file_path(), "r");
    if (!f) return 0;
    char buf[640] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    long long v = 0;
    int ab = 0;
    if (dvbt_auth_jstr(buf, "key", c->key, sizeof(c->key)) != 0 || !c->key[0]) return 0;
    if (dvbt_auth_jbool(buf, "auto", &ab) == 0) c->autohold = ab ? 1 : 0;
    (void)dvbt_auth_jstr(buf, "name", c->name, sizeof(c->name));
    (void)dvbt_auth_jstr(buf, "ip", c->ip, sizeof(c->ip));
    (void)dvbt_auth_jstr(buf, "purpose", c->purpose, sizeof(c->purpose));
    if (dvbt_auth_jll(buf, "since", &v) == 0) c->since = v;
    if (dvbt_auth_jll(buf, "expires", &v) == 0) c->expires = v;
    long long now = dvbt_claim_now();
    // a file from before a reboot cannot exist (/tmp), but never trust times from the future
    c->active = (c->expires > now && c->since <= now && c->expires - now <= DVBT_CLAIM_TTL_MAX) ? 1 : 0;
    return c->active;
}

DVBT_AUTH_FN int dvbt_claim_save(const DvbtClaim* c) {
    char buf[640];
    int n = snprintf(buf, sizeof(buf), "{\"key\":\"%s\",\"name\":\"%s\",\"ip\":\"%s\",\"purpose\":\"%s\",\"auto\":%s,\"since\":%lld,\"expires\":%lld}\n",
                     c->key, c->name, c->ip, c->purpose, c->autohold ? "true" : "false", c->since, c->expires);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return -1;
    return dvbt_atomic_write_file(dvbt_claim_file_path(), 0600, buf, (size_t)n);
}

// The two daemons and the TX daemon's renewal thread all change the file: one at a time
static inline int dvbt_claim_lock(void) {
    char p[160];
    snprintf(p, sizeof(p), "%.150s.lock", dvbt_claim_file_path());
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) flock(fd, LOCK_EX);
    return fd;
}
static inline void dvbt_claim_unlock(int fd) {
    if (fd >= 0) { flock(fd, LOCK_UN); close(fd); }
}

#define DVBT_CLAIM_AUTO_TTL 30
// TX start: the controller that keys the transmitter holds the board while it is on the air, unless a
// claim (its own) is already there. Renewed by dvbt_claim_auto_tick().
DVBT_AUTH_FN void dvbt_claim_auto_take(const char* req_key, const char* user, const char* ip) {
    int lk = dvbt_claim_lock();
    DvbtClaim c;
    if (!dvbt_claim_load(&c)) {
        memset(&c, 0, sizeof(c));
        c.autohold = 1;
        snprintf(c.key, sizeof(c.key), "%s", req_key);
        dvbt_auth_sanitize_text(user && user[0] ? user : ip, c.name, sizeof(c.name));
        dvbt_auth_sanitize_text(ip ? ip : "", c.ip, sizeof(c.ip));
        snprintf(c.purpose, sizeof(c.purpose), "transmitting");
        c.since = dvbt_claim_now();
        c.expires = c.since + DVBT_CLAIM_AUTO_TTL;
        (void)dvbt_claim_save(&c);
    }
    dvbt_claim_unlock(lk);
}

// Every couple of seconds in the TX daemon, and at TX stop: keep the automatic claim alive while the
// transmitter is on, drop it when it is not. Explicit claims are left alone.
DVBT_AUTH_FN void dvbt_claim_auto_tick(int tx_on) {
    int lk = dvbt_claim_lock();
    DvbtClaim c;
    if (dvbt_claim_load(&c) && c.autohold) {
        if (tx_on) { c.expires = dvbt_claim_now() + DVBT_CLAIM_AUTO_TTL; (void)dvbt_claim_save(&c); }
        else unlink(dvbt_claim_file_path());
    }
    dvbt_claim_unlock(lk);
}

// {"claimed":true,"owner":"..","owner_ip":"..","purpose":"..","auto":bool,"since_s":N,"expires_s":N[,"mine":bool]}
// req_key NULL: no "mine" (the daemons' status JSON, built without a requester)
DVBT_AUTH_FN int dvbt_claim_json(const DvbtClaim* c, const char* req_key, char* out, size_t sz) {
    char mine[24] = "";
    if (req_key) snprintf(mine, sizeof(mine), ",\"mine\":%s", (c->active && strcmp(c->key, req_key) == 0) ? "true" : "false");
    if (!c->active) return snprintf(out, sz, "{\"claimed\":false%s}", mine);
    long long now = dvbt_claim_now();
    return snprintf(out, sz, "{\"claimed\":true,\"owner\":\"%s\",\"owner_ip\":\"%s\",\"purpose\":\"%s\",\"auto\":%s,\"since_s\":%lld,\"expires_s\":%lld,\"enforced\":%s%s}",
                    c->name, c->ip, c->purpose, c->autohold ? "true" : "false", now - c->since, c->expires - now,
                    dvbt_claim_warn_only() ? "false" : "true", mine);
}

// The claim for a status JSON ("control": ...)
DVBT_AUTH_FN int dvbt_claim_status_json(char* out, size_t sz) {
    DvbtClaim c;
    dvbt_claim_load(&c);
    return dvbt_claim_json(&c, NULL, out, sz);
}

static int dvbt_claim_refusal(const DvbtClaim* c, const char* req_key, char* out, size_t sz) {
    char cj[400];
    dvbt_claim_json(c, req_key, cj, sizeof(cj));
    return snprintf(out, sz, "{\"ok\":false,\"code\":\"control_claimed\",\"error\":\"control_claimed\",\"message\":\"In use by %s%s%s. "
                    "Take over with POST /api/control/claim and override true.\",\"control\":%s}",
                    c->name[0] ? c->name : c->ip, c->purpose[0] ? ": " : "", c->purpose, cj);
}

// Guard for a state-changing request. Returns 1 when another controller holds the claim: the 423 body is
// in out and the attempt is in the access log (what = the request, e.g. "POST /api/config").
DVBT_AUTH_FN int dvbt_claim_check(const char* req_key, const char* ip, const char* user, const char* role,
                                  const char* what, char* out, size_t sz) {
    DvbtClaim c;
    if (!dvbt_claim_load(&c) || strcmp(c.key, req_key) == 0) return 0;
    char dt[128];
    if (dvbt_claim_warn_only()) {       // let it through; the log and the owner's change notice say who did it
        snprintf(dt, sizeof(dt), "%.40s while in use by %.39s (warn only)", what, c.name[0] ? c.name : c.ip);
        dvbt_access_log(ip, user, role, "CONTROL_WARN", dt);
        return 0;
    }
    dvbt_claim_refusal(&c, req_key, out, sz);
    snprintf(dt, sizeof(dt), "%.40s refused: in use by %.39s", what, c.name[0] ? c.name : c.ip);
    dvbt_access_log(ip, user, role, "CONTROL_BLOCKED", dt);
    return 1;
}

// /api/control/status (GET), /api/control/claim and /api/control/release (POST). Returns the HTTP code
// with the body in out, or 0 when the request is not one of these. Claim and release need a role that
// can transmit (operator, operator_maia, admin): 403 otherwise. The status is for every paired device.
//   claim body:   {"purpose":"bench matrix","ttl_s":600,"override":false}   (all optional)
//   release body: {"override":false}
static int dvbt_claim_http_locked(const char* method, const char* path, const char* body, const char* req_key,
                                  const char* user, const char* ip, const char* role, char* out, size_t sz);
DVBT_AUTH_FN int dvbt_claim_http(const char* method, const char* path, const char* body, const char* req_key,
                                 const char* user, const char* ip, const char* role, char* out, size_t sz) {
    if (strncmp(path, "/api/control/", 13) != 0) return 0;
    const char* sub = path + 13;
    if (strcmp(method, "POST") == 0 && (strcmp(sub, "claim") == 0 || strcmp(sub, "release") == 0)) {
        int lk = dvbt_claim_lock();
        int rc = dvbt_claim_http_locked(method, path, body, req_key, user, ip, role, out, sz);
        dvbt_claim_unlock(lk);
        return rc;
    }
    return dvbt_claim_http_locked(method, path, body, req_key, user, ip, role, out, sz);
}

static int dvbt_claim_http_locked(const char* method, const char* path, const char* body, const char* req_key,
                                  const char* user, const char* ip, const char* role, char* out, size_t sz) {
    const char* sub = path + 13;
    int is_get = strcmp(method, "GET") == 0, is_post = strcmp(method, "POST") == 0;
    DvbtClaim c;
    int active = dvbt_claim_load(&c);
    int mine = active && strcmp(c.key, req_key) == 0;
    char cj[400], dt[128];
    if (is_get && strcmp(sub, "status") == 0) {
        dvbt_claim_json(&c, req_key, cj, sizeof(cj));
        snprintf(out, sz, "{\"ok\":true,\"control\":%s}", cj);
        return 200;
    }
    if (!is_post || (strcmp(sub, "claim") != 0 && strcmp(sub, "release") != 0)) return 0;
    // The claim is between those who can change the board: a role that only watches cannot take or drop it.
    if (!role || (strcmp(role, "admin") != 0 && strcmp(role, "operator") != 0 && strcmp(role, "operator_maia") != 0)) {
        snprintf(out, sz, "{\"ok\":false,\"error\":\"Operator or admin role required\"}");
        snprintf(dt, sizeof(dt), "POST %.30s refused: role %.20s", path, role ? role : "none");
        dvbt_access_log(ip, user, role ? role : "none", "CONTROL_DENIED", dt);
        return 403;
    }
    int override = 0;
    (void)dvbt_auth_jbool(body ? body : "", "override", &override);
    if (active && !mine && !override) {
        dvbt_claim_refusal(&c, req_key, out, sz);
        snprintf(dt, sizeof(dt), "POST %.30s refused: in use by %.39s", path, c.name[0] ? c.name : c.ip);
        dvbt_access_log(ip, user, role, "CONTROL_BLOCKED", dt);
        return 423;
    }
    if (strcmp(sub, "release") == 0) {
        if (active) {
            unlink(dvbt_claim_file_path());
            if (mine) snprintf(dt, sizeof(dt), "Control released");
            else      snprintf(dt, sizeof(dt), "Control of %.39s released by another controller", c.name[0] ? c.name : c.ip);
            dvbt_access_log_ctl(ip, user, role, mine ? "CONTROL_RELEASE" : "CONTROL_OVERRIDE", dt);
        }
        snprintf(out, sz, "{\"ok\":true,\"control\":{\"claimed\":false,\"mine\":false}}");
        return 200;
    }
    DvbtClaim n;
    memset(&n, 0, sizeof(n));
    long long ttl = DVBT_CLAIM_TTL_DEFAULT, now = dvbt_claim_now();
    (void)dvbt_auth_jll(body ? body : "", "ttl_s", &ttl);
    if (ttl < DVBT_CLAIM_TTL_MIN) ttl = DVBT_CLAIM_TTL_MIN;
    if (ttl > DVBT_CLAIM_TTL_MAX) ttl = DVBT_CLAIM_TTL_MAX;
    char purpose[64] = "";
    int has_purpose = dvbt_auth_jstr(body ? body : "", "purpose", purpose, sizeof(purpose)) == 0;
    n.active = 1;
    snprintf(n.key, sizeof(n.key), "%s", req_key);
    dvbt_auth_sanitize_text(user && user[0] ? user : ip, n.name, sizeof(n.name));
    dvbt_auth_sanitize_text(ip ? ip : "", n.ip, sizeof(n.ip));
    if (has_purpose) dvbt_auth_sanitize_text(purpose, n.purpose, sizeof(n.purpose));
    else if (mine)   snprintf(n.purpose, sizeof(n.purpose), "%s", c.purpose);       // a renewal keeps it
    n.since = mine ? c.since : now;
    n.expires = now + ttl;
    if (dvbt_claim_save(&n) != 0) {
        snprintf(out, sz, "{\"ok\":false,\"error\":\"cannot store the claim\"}");
        return 500;
    }
    if (!mine) {                                   // a renewal is not logged
        if (active) snprintf(dt, sizeof(dt), "Control taken over from %.39s%s%.40s", c.name[0] ? c.name : c.ip,
                             n.purpose[0] ? ": " : "", n.purpose);
        else        snprintf(dt, sizeof(dt), "Control claimed for %lld s%s%.60s", ttl, n.purpose[0] ? ": " : "", n.purpose);
        dvbt_access_log_ctl(ip, user, role, active ? "CONTROL_OVERRIDE" : "CONTROL_CLAIM", dt);
    }
    dvbt_claim_json(&n, req_key, cj, sizeof(cj));
    snprintf(out, sz, "{\"ok\":true,\"control\":%s}", cj);
    return 200;
}

DVBT_AUTH_FN int dvbt_access_log_clear(const char* ip, const char* admin_user) {
    int fd = open(dvbt_access_log_file_path(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    close(fd);
    dvbt_access_log(ip, admin_user, "admin", "LOG_CLEARED", "Access log cleared by administrator");
    return 0;
}

DVBT_AUTH_FN char* dvbt_access_log_read_json(void) {
    char* ring[DVBT_ACCESS_LOG_MAX];
    memset(ring, 0, sizeof(ring));
    size_t total = 0;
    FILE* fr = fopen(dvbt_access_log_file_path(), "r");
    if (fr) {
        char line[384];
        while (fgets(line, sizeof(line), fr)) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
            if (len < 2 || line[0] != '{' || line[len - 1] != '}') continue;
            size_t slot = total % DVBT_ACCESS_LOG_MAX;
            free(ring[slot]);
            ring[slot] = strdup(line);
            total++;
        }
        fclose(fr);
    }
    size_t keep = (total < DVBT_ACCESS_LOG_MAX) ? total : DVBT_ACCESS_LOG_MAX;
    size_t cap = 64 + keep * 320;
    char* out = (char*)malloc(cap);
    if (!out) {
        for (int i = 0; i < DVBT_ACCESS_LOG_MAX; ++i) free(ring[i]);
        return NULL;
    }
    size_t pos = (size_t)snprintf(out, cap, "{\"ok\":true,\"entries\":[");
    // Emit newest-first so admin sees latest events at the top
    for (size_t i = 0; i < keep; ++i) {
        size_t idx = (total - 1 - i) % DVBT_ACCESS_LOG_MAX;
        const char* s = ring[idx];
        if (!s) continue;
        size_t sl = strlen(s);
        if (pos + sl + 8 >= cap) break;
        if (i > 0) out[pos++] = ',';
        memcpy(out + pos, s, sl);
        pos += sl;
    }
    out[pos++] = ']';
    out[pos++] = '}';
    out[pos] = '\0';
    for (int i = 0; i < DVBT_ACCESS_LOG_MAX; ++i) free(ring[i]);
    return out;
}

#endif // DVBT_AUTH_H
