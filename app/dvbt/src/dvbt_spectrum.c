// dvbt_spectrum - the receiver's spectrum as a television service (issue 2, doc/dvbt_spectrum_service.md)
//
//   maia-httpd /waterfall (spectrum of the samples the receiver gets, so reception is not disturbed)
//     -> picture 720x576 with scales, markers, a live and an averaged trace
//     -> ffmpeg, MPEG-2 video, only the pictures that carry a new trace
//     -> this program adds pictures that say "nothing changed" up to 25 per second, makes the transport
//        stream (PAT, PMT with the video alone, SDT) and sends it by UDP
//
// It runs always and sleeps while the service is off. Settings: dvbt_spectrum_cfg.h.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dvbt_clock.h"
#include "dvbt_spectrum_cfg.h"
#include "dvbt_si.h"

#define PW 720
#define PH 576
#define PX0 64          // the plot inside the picture
#define PX1 688
#define PY0 88
#define PY1 504
#define NCOL (PX1 - PX0)
#define SWEEP_PART 0.76  // the flat part of a sweep look, of the sample rate
#define FRAME_BYTES ((size_t)PW * PH * 3 / 2)

static const char* g_phy = "/sys/bus/iio/devices/iio:device0";
static int g_maia_port = 0;       // 0: 8000, then 80
static volatile sig_atomic_t g_quit = 0;
static volatile int g_rate_changed = 0;       // Maia has our spectrum rate, not its own

static void on_quit(int s) { (void)s; g_quit = 1; }

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

// ---- settings --------------------------------------------------------------------------------------------
static SpecCfg g_cfg;
static int g_cfg_gen = 0;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;   // g_cfg and the traces

static SpecCfg cfg_get(int* gen) {
    pthread_mutex_lock(&g_lock);
    SpecCfg c = g_cfg;
    if (gen) *gen = g_cfg_gen;
    pthread_mutex_unlock(&g_lock);
    return c;
}

static void cfg_poll(void) {
    static struct timespec seen = { -1, 0 };
    static ino_t ino = 0;
    struct stat st;
    if (stat(spec_cfg_path(), &st) != 0) memset(&st, 0, sizeof(st));
    if (st.st_mtim.tv_sec == seen.tv_sec && st.st_mtim.tv_nsec == seen.tv_nsec && st.st_ino == ino) return;
    seen = st.st_mtim;
    ino = st.st_ino;
    SpecCfg c;
    spec_cfg_load(&c);
    pthread_mutex_lock(&g_lock);
    g_cfg = c;
    g_cfg_gen++;
    pthread_mutex_unlock(&g_lock);
}

// ---- radio -----------------------------------------------------------------------------------------------
#define A_LO   "out_altvoltage0_RX_LO_frequency"
#define A_BW   "in_voltage_rf_bandwidth"
#define A_FS   "in_voltage_sampling_frequency"
#define A_GAIN "in_voltage0_hardwaregain"      // Maia looks at RX1

static int phy_read(const char* attr, double* v) {
    char p[192], b[64];
    char* e;
    snprintf(p, sizeof(p), "%s/%s", g_phy, attr);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = '\0';
    *v = strtod(b, &e);
    return e == b ? -1 : 0;
}

// The radio is the AllStar node's FM radio (package/asl3-node/src/asl_fm.c): then it is not ours to tune
static int fm_radio(void) {
    FILE* f = fopen("/run/ptt_owner", "r");
    int pid = 0;
    if (!f) return 0;
    if (fscanf(f, "%d", &pid) != 1) pid = 0;
    fclose(f);
    return pid > 0 && kill(pid, 0) == 0;
}

static int phy_write(const char* attr, double v) {
    if (fm_radio()) return -1;
    char p[192], b[32];
    snprintf(p, sizeof(p), "%s/%s", g_phy, attr);
    int fd = open(p, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int n = snprintf(b, sizeof(b), "%.0f", v);
    int rc = write(fd, b, (size_t)n) == n ? 0 : -1;
    close(fd);
    return rc;
}

static int receiving(void) {                   // unknown counts as receiving: then nothing is retuned
    FILE* f = fopen(SPEC_RX_FILE, "r");
    int c = f ? fgetc(f) : '1';
    if (f) fclose(f);
    return c != '0';
}

// ---- traces: one value per column of the plot ------------------------------------------------------------
static float   g_live[NCOL], g_avg[NCOL];
static int64_t g_seen[NCOL];                   // time of the last value, 0 = none
static double  g_low = 0, g_high = 0;          // MHz of the plot
static double  g_center = 0, g_rx_bw = 0;      // MHz, the received channel
static int64_t g_frame_t = 0;                  // last spectrum from Maia
static int     g_frames = 0;                   // counts them, so that a sweep step can wait for a fresh one
static int     g_sweeping = 0;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;

static void plot_range(void) {                 // the plot's edges, with the lock held
    double lo = g_cfg.low_mhz, hi = g_cfg.high_mhz;
    if (lo == 0 && hi == 0) {
        double half = g_rx_bw > 0 ? g_rx_bw * 0.5 : 3;
        if (g_center <= 0) return;
        lo = g_center - half;
        hi = g_center + half;
    }
    if (lo != g_low || hi != g_high) {
        g_low = lo;
        g_high = hi;
        memset(g_seen, 0, sizeof(g_seen));
    }
}

static void spectrum_in(float* amp, int n) {
    static double was_lo = 0, was_bw = 0;
    double lo, fs, bw, gain;
    if (n < 64 || phy_read(A_LO, &lo) != 0 || phy_read(A_FS, &fs) != 0 || phy_read(A_BW, &bw) != 0) return;
    if (phy_read(A_GAIN, &gain) != 0) gain = 0;
    int64_t t = now_us();
    int mixed = (lo != was_lo || bw != was_bw);    // retuned meanwhile: samples of two frequencies
    was_lo = lo;
    was_bw = bw;
    for (int i = n / 2 - 5; i <= n / 2 + 5; ++i)     // the receiver's own DC offset, not a signal
        amp[i] = (amp[n / 2 - 6] + amp[n / 2 + 6]) / 2;
    int rx = receiving();
    pthread_mutex_lock(&g_lock);
    g_frames++;
    g_frame_t = t;
    pthread_cond_broadcast(&g_cond);
    if (!g_sweeping) { g_center = lo / 1e6; g_rx_bw = bw / 1e6; }
    plot_range();
    double use = bw * 0.5;                     // outside the analog filter the level is too low
    if (use > fs * SWEEP_PART / 2) use = fs * SWEEP_PART / 2;
    // between the looks of a sweep only the receiver's narrow filter is in place: do not mix the two
    if (g_cfg.sweep && g_cfg.low_mhz > 0 && !g_sweeping && !rx) mixed = 1;
    double f0 = g_low * 1e6, per_col = (g_high - g_low) * 1e6 / NCOL, per_bin = fs / n;
    for (int c = 0; c < NCOL && per_col > 0 && !mixed; ++c) {
        double a = f0 + c * per_col, b = a + per_col;
        if (a < lo - use || b > lo + use) continue;
        int i0 = (int)floor((a - lo) / per_bin + n / 2.0), i1 = (int)ceil((b - lo) / per_bin + n / 2.0);
        if (i0 < 0) i0 = 0;
        if (i1 > n) i1 = n;
        float m = 0;
        double s = 0;
        int k = 0;
        for (int i = i0; i < i1; ++i, ++k) { if (amp[i] > m) m = amp[i]; s += (double)amp[i] * amp[i]; }
        if (!k || !(m > 0)) continue;
        float mean = (float)(10 * log10(s / k) - gain + g_cfg.offset_db);
        g_avg[c] = g_seen[c] ? g_avg[c] + (mean - g_avg[c]) * 0.15f : mean;
        g_live[c] = (float)(20 * log10(m) - gain + g_cfg.offset_db);
        g_seen[c] = t;
    }
    pthread_mutex_unlock(&g_lock);
}

// ---- maia-httpd: a small WebSocket client and the spectrum rate ------------------------------------------
static int maia_connect(int port) {
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct timeval tv = { 3, 0 };
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); return -1; }
    return fd;
}

static int read_all(int fd, void* b, size_t n) {
    for (size_t k = 0; k < n; ) {
        ssize_t r = recv(fd, (char*)b + k, n - k, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        k += (size_t)r;
    }
    return 0;
}

// One request to maia-httpd; the answer goes to b (text)
static void maia_request(int port, const char* rq, char* b, size_t sz) {
    size_t k = 0;
    ssize_t r;
    int fd = maia_connect(port);
    if (fd >= 0 && send(fd, rq, strlen(rq), MSG_NOSIGNAL) == (ssize_t)strlen(rq))
        while (k < sz - 1 && (r = recv(fd, b + k, sz - 1 - k, 0)) > 0) k += (size_t)r;
    if (fd >= 0) close(fd);
    b[k] = '\0';
}

// Spectra per second: Maia's present rate (0 = unknown), and a new one
static double maia_rate_get(int port) {
    char b[1024];
    maia_request(port, "GET /api/spectrometer HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", b, sizeof(b));
    const char* q = strstr(b, "\"output_sampling_frequency\":");
    return q ? atof(q + 28) : 0;
}
static void maia_rate_set(int port, double rate) {
    char rq[320], body[64], b[1024];
    int l = snprintf(body, sizeof(body), "{\"output_sampling_frequency\":%.3f}", rate);
    snprintf(rq, sizeof(rq), "PATCH /api/spectrometer HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n"
             "Content-Length: %d\r\nConnection: close\r\n\r\n%s", l, body);
    maia_request(port, rq, b, sizeof(b));
}

static void ws_session(int fd) {
    static float store[65536];
    uint8_t* buf = (uint8_t*)store;
    char h[1024];
    size_t k = 0, have = 0;
    const char* rq = "GET /waterfall HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: ZHZidF9zcGVjdHJ1bTE2IQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (send(fd, rq, strlen(rq), MSG_NOSIGNAL) != (ssize_t)strlen(rq)) return;
    do {                                           // byte by byte: what follows the header is a frame
        if (k == sizeof(h) - 1 || read_all(fd, h + k, 1) != 0) return;
        h[++k] = '\0';
    } while (k < 4 || memcmp(h + k - 4, "\r\n\r\n", 4) != 0);
    if (!strstr(h, " 101 ")) return;
    int sweep = cfg_get(NULL).sweep;
    for (;;) {
        uint8_t hd[10];
        SpecCfg c = cfg_get(NULL);
        if (g_quit || !c.enabled || c.sweep != sweep || read_all(fd, hd, 2) != 0) return;
        uint64_t len = hd[1];                      // a server does not mask
        if (len == 126) { if (read_all(fd, hd + 2, 2)) return; len = (uint64_t)hd[2] << 8 | hd[3]; }
        else if (len == 127) { if (read_all(fd, hd + 2, 8)) return; len = 0; for (int i = 2; i < 10; ++i) len = len << 8 | hd[i]; }
        else if (len > 127) return;
        int op = hd[0] & 15;
        if (op >= 8) {
            uint8_t o[131] = { 0x8A, (uint8_t)(0x80 | len) };
            if (len > 125 || read_all(fd, o + 6, (size_t)len) != 0 || op == 8) return;
            if (op == 9 && send(fd, o, (size_t)len + 6, MSG_NOSIGNAL) < 0) return;    // ping: pong, masked with zero
            continue;
        }
        if (op) have = 0;                          // 0 = the rest of a message
        if (len > sizeof(store) - have || read_all(fd, buf + have, (size_t)len) != 0) return;
        have += (size_t)len;
        if (!(hd[0] & 0x80)) continue;
        // float32: a step number, then one amplitude per bin, lowest frequency first (the number takes the place of bin 0)
        if (op != 1 && have >= 260 && have % 4 == 0) {
            store[0] = store[1];
            spectrum_in(store, (int)(have / 4));
        }
        have = 0;
    }
}

static void* maia_thread(void* arg) {
    static const int ports[2] = { 8000, 80 };
    (void)arg;
    for (; !g_quit; sleep(1)) {
        SpecCfg c = cfg_get(NULL);
        for (int i = 0; i < 2 && c.enabled; ++i) {
            int p = g_maia_port ? g_maia_port : ports[i], fd = maia_connect(p);
            if (fd < 0) continue;
            // a sweep needs a fresh spectrum soon after each step
            double had = c.sweep ? maia_rate_get(p) : 0;
            if (had > 0 && had < 9.5) { g_rate_changed = 1; maia_rate_set(p, 10); }
            ws_session(fd);
            close(fd);
            if (had > 0 && had < 9.5) { maia_rate_set(p, had); g_rate_changed = 0; }
            break;
        }
    }
    return NULL;
}

// ---- sweep: short looks beside the channel, only while nothing is received -------------------------------
// The clock lock keeps the receive daemon from tuning and the transmitter from keying up in between, so a step
// is kept short (about 0.3 s) and leaves the receiver 2.5 s in between, enough to find a signal.
static void set_sweeping(int on) {
    pthread_mutex_lock(&g_lock);
    g_sweeping = on;
    pthread_mutex_unlock(&g_lock);
}

static void sweep_step(double f_mhz) {
    int lk = dvbt_clock_lock();
    double lo, bw, fs, back;
    if (phy_read(A_LO, &lo) == 0 && phy_read(A_BW, &bw) == 0 && phy_read(A_FS, &fs) == 0 && !receiving() && !g_quit) {
        set_sweeping(1);
        if (phy_write(A_LO, f_mhz * 1e6) == 0) {
            struct timespec until;
            phy_write(A_BW, fs * 1.1);
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 450000000;
            if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; until.tv_sec++; }
            pthread_mutex_lock(&g_lock);
            for (int n = g_frames; g_frames - n < 2; )    // the first one still has samples from before
                if (pthread_cond_timedwait(&g_cond, &g_lock, &until) != 0) break;
            pthread_mutex_unlock(&g_lock);
        }
        if (phy_read(A_LO, &back) == 0 && fabs(back - f_mhz * 1e6) < 1000) phy_write(A_LO, lo);
        phy_write(A_BW, bw);
        set_sweeping(0);
    }
    dvbt_clock_unlock(lk);
}

static void* sweep_thread(void* arg) {
    int step = 0;
    (void)arg;
    for (;;) {
        double fs;
        usleep(2500000);
        SpecCfg c = cfg_get(NULL);
        if (!c.enabled || !c.sweep || c.low_mhz == 0 || receiving() || phy_read(A_FS, &fs) != 0 || fs < 2e6) continue;
        double part = fs * SWEEP_PART / 1e6, span = c.high_mhz - c.low_mhz;
        int n = (int)ceil(span / part);
        step = (step + 1) % n;
        sweep_step(n == 1 ? (c.low_mhz + c.high_mhz) / 2 : c.low_mhz + part / 2 + step * (span - part) / (n - 1));
    }
    return NULL;
}

// ---- drawing ---------------------------------------------------------------------------------------------
typedef struct { uint8_t y, u, v; } Yuv;
static uint8_t g_pic[FRAME_BYTES];

static Yuv rgb(uint32_t c) {
    double r = (c >> 16 & 255), g = (c >> 8 & 255), b = (c & 255);
    return (Yuv){ (uint8_t)(16.5 + 0.257 * r + 0.504 * g + 0.098 * b), (uint8_t)(128.5 - 0.148 * r - 0.291 * g + 0.439 * b),
                  (uint8_t)(128.5 + 0.439 * r - 0.368 * g - 0.071 * b) };
}
static inline void px(int x, int y, Yuv c) {
    if (x < 0 || y < 0 || x >= PW || y >= PH) return;
    int i = PW * PH + (y / 2) * (PW / 2) + x / 2;
    g_pic[y * PW + x] = c.y;
    g_pic[i] = c.u;
    g_pic[i + PW * PH / 4] = c.v;
}
static void box(int x0, int y0, int x1, int y1, Yuv c) {
    for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) px(x, y, c);
}

// 5x7 characters, one byte per column, lowest bit on top, from the space on
static const uint8_t font[95][5] = {
    {0,0,0,0,0},{0,0,0x5F,0,0},{0,7,0,7,0},{0x14,0x7F,0x14,0x7F,0x14},{0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,8,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50},{0,5,3,0,0},{0,0x1C,0x22,0x41,0},{0,0x41,0x22,0x1C,0},{0x14,8,0x3E,8,0x14},{8,8,0x3E,8,8},
    {0,0x50,0x30,0,0},{8,8,8,8,8},{0,0x60,0x60,0,0},{0x20,0x10,8,4,2},
    {0x3E,0x51,0x49,0x45,0x3E},{0,0x42,0x7F,0x40,0},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},{0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{1,0x71,9,5,3},{0x36,0x49,0x49,0x49,0x36},{6,0x49,0x49,0x29,0x1E},
    {0,0x36,0x36,0,0},{0,0x56,0x36,0,0},{8,0x14,0x22,0x41,0},{0x14,0x14,0x14,0x14,0x14},{0,0x41,0x22,0x14,8},{2,1,0x51,9,6},
    {0x32,0x49,0x79,0x41,0x3E},{0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},{0x7F,0x41,0x41,0x22,0x1C},
    {0x7F,0x49,0x49,0x49,0x41},{0x7F,9,9,9,1},{0x3E,0x41,0x49,0x49,0x7A},{0x7F,8,8,8,0x7F},{0,0x41,0x7F,0x41,0},{0x20,0x40,0x41,0x3F,1},
    {0x7F,8,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},{0x7F,2,0x0C,2,0x7F},{0x7F,4,8,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},{0x7F,9,9,9,6},
    {0x3E,0x41,0x51,0x21,0x5E},{0x7F,9,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},{1,1,0x7F,1,1},{0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,8,0x14,0x63},{7,8,0x70,8,7},{0x61,0x51,0x49,0x45,0x43},
    {0,0x7F,0x41,0x41,0},{2,4,8,0x10,0x20},{0,0x41,0x41,0x7F,0},{4,2,1,2,4},{0x40,0x40,0x40,0x40,0x40},{0,1,2,4,0},
    {0x20,0x54,0x54,0x54,0x78},{0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},{0x38,0x44,0x44,0x48,0x7F},{0x38,0x54,0x54,0x54,0x18},
    {8,0x7E,9,1,2},{0x0C,0x52,0x52,0x52,0x3E},{0x7F,8,4,4,0x78},{0,0x44,0x7D,0x40,0},{0x20,0x40,0x44,0x3D,0},{0x7F,0x10,0x28,0x44,0},
    {0,0x41,0x7F,0x40,0},{0x7C,4,0x18,4,0x78},{0x7C,8,4,4,0x78},{0x38,0x44,0x44,0x44,0x38},{0x7C,0x14,0x14,0x14,8},{8,0x14,0x14,0x18,0x7C},
    {0x7C,8,4,4,8},{0x48,0x54,0x54,0x54,0x20},{4,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},
    {0x3C,0x40,0x30,0x40,0x3C},{0x44,0x28,0x10,0x28,0x44},{0x0C,0x50,0x50,0x50,0x3C},{0x44,0x64,0x54,0x4C,0x44},
    {0,8,0x36,0x41,0},{0,0,0x7F,0,0},{0,0x41,0x36,8,0},{8,4,8,0x10,8} };

static int text_w(const char* s, int k) { return (int)strlen(s) * 6 * k - k; }
static void text(int x, int y, int k, const char* s, Yuv c) {
    for (; *s; ++s, x += 6 * k) {
        if (*s < 32 || *s > 126) continue;
        for (int i = 0; i < 5; ++i)
            for (int j = 0; j < 7; ++j)
                if (font[*s - 32][i] >> j & 1) box(x + i * k, y + j * k, x + (i + 1) * k, y + (j + 1) * k, c);
    }
}

static double nice_step(double span, int max_n) {      // 1, 2 or 5 times a power of ten, at most max_n steps
    static const double m[3] = { 1, 2, 5 };
    for (double p = pow(10, floor(log10(span / max_n))); ; p *= 10)
        for (int i = 0; i < 3; ++i)
            if (span / (p * m[i]) <= max_n) return p * m[i];
}

static int level_y(const SpecCfg* c, double v) {
    double q = (c->top_db - v) / (c->top_db - c->bottom_db);
    q = q < 0 ? 0 : q > 1 ? 1 : q;
    return PY0 + (int)(q * (PY1 - 1 - PY0) + 0.5);
}

static void trace(const float* v, const int64_t* seen, int64_t oldest, const SpecCfg* c, Yuv col, int thick) {
    int py = -1;
    for (int i = 0; i < NCOL; ++i) {
        if (seen[i] <= oldest) { py = -1; continue; }
        int y = level_y(c, v[i]), a = py < 0 || y < py ? y : py, b = py < 0 || y > py ? y : py;
        for (int k = a; k < b + thick && k < PY1; ++k) px(PX0 + i, k, col);
        py = y;
    }
}

static void draw(const SpecCfg* c) {
    static float live[NCOL], avg[NCOL];
    static int64_t seen[NCOL];
    pthread_mutex_lock(&g_lock);
    plot_range();
    memcpy(live, g_live, sizeof(live));
    memcpy(avg, g_avg, sizeof(avg));
    memcpy(seen, g_seen, sizeof(seen));
    double lo = g_low, hi = g_high, ch = g_center, bw = g_rx_bw;
    int64_t ft = g_frame_t;
    pthread_mutex_unlock(&g_lock);

    const Yuv bg = rgb(0x0A0E16), grid = rgb(0x2A3444), white = rgb(0xE8ECF2), dim = rgb(0x9AA6B8), band = rgb(0x16233A);
    const Yuv c_live = rgb(0xFFD24A), c_avg = rgb(0x49B6FF);
    char s[96];
    memset(g_pic, bg.y, PW * PH);
    memset(g_pic + PW * PH, bg.u, PW * PH / 4);
    memset(g_pic + PW * PH * 5 / 4, bg.v, PW * PH / 4);
    text(PX0, 30, 2, c->name[0] ? c->name : "Receiver", white);
    time_t tt = time(NULL);
    struct tm tm;
    gmtime_r(&tt, &tm);
    strftime(s, sizeof(s), "%Y-%m-%d %H:%M:%S UTC", &tm);
    text(PX1 - text_w(s, 1), 34, 1, s, dim);
    text(PX1 - text_w("live   average", 1), 48, 1, "live", c_live);
    text(PX1 - text_w("average", 1), 48, 1, "average", c_avg);
    if (hi <= lo) {
        text(PX0 + 130, 280, 2, "waiting for the receiver", dim);
        return;
    }
    const double kx = NCOL / (hi - lo);
    if (bw > 0.6) {                            // the received channel (the filter is 0.5 MHz wider than it)
        double a = PX0 + (ch - (bw - 0.5) / 2 - lo) * kx, b = PX0 + (ch + (bw - 0.5) / 2 - lo) * kx;
        if (a < PX1 && b > PX0) box(a < PX0 ? PX0 : (int)a, PY0, b > PX1 ? PX1 : (int)b, PY1, band);
    }
    double st = nice_step(c->top_db - c->bottom_db, 9);
    for (double v = ceil(c->bottom_db / st) * st; v <= c->top_db + 1e-9; v += st) {
        int y = level_y(c, v);
        box(PX0, y, PX1, y + 1, grid);
        snprintf(s, sizeof(s), "%.0f", v);
        text(PX0 - 6 - text_w(s, 1), y - 3, 1, s, dim);
    }
    text(PX0 - 6 - text_w("dB", 1), PY0 - 16, 1, "dB", dim);
    st = nice_step(hi - lo, 8);
    for (double v = ceil(lo / st - 1e-9) * st; v <= hi + 1e-9; v += st) {
        int x = PX0 + (int)((v - lo) * kx + 0.5);
        box(x, PY0, x + 1, PY1, grid);
        snprintf(s, sizeof(s), st < 0.1 ? "%.2f" : st < 1 ? "%.1f" : "%.0f", v);
        text(x - text_w(s, 1) / 2, PY1 + 8, 1, s, dim);
    }
    snprintf(s, sizeof(s), "%.3f - %.3f MHz", lo, hi);
    text((PX0 + PX1 - text_w(s, 2)) / 2, PY1 + 24, 2, s, white);
    int end[3] = { -99, -99, -99 };            // a label takes the first of three rows with room
    for (int i = 0; i < c->n_markers; ++i) {
        const SpecMarker* m = &c->marker[i];
        if (m->mhz < lo || m->mhz > hi) continue;
        int x = PX0 + (int)((m->mhz - lo) * kx + 0.5), w = text_w(m->label, 1), tx = x - w / 2, r = 0;
        if (tx + w > PX1) tx = PX1 - w;
        if (tx < PX0) tx = PX0;
        while (r < 2 && tx < end[r] + 4) ++r;
        end[r] = tx + w;
        Yuv mc = rgb(m->rgb);
        for (int y = PY0; y < PY1; ++y) if (y % 6 < 4) { px(x, y, mc); px(x + 1, y, mc); }
        text(tx, PY0 - 11 - r * 9, 1, m->label, mc);
    }
    int64_t oldest = now_us() - (c->sweep ? 60 : 10) * (int64_t)1000000;
    if (oldest < 0) oldest = 0;
    trace(avg, seen, oldest, c, c_avg, 2);
    trace(live, seen, oldest, c, c_live, 1);
    box(PX0 - 1, PY0 - 1, PX1 + 1, PY0, dim);
    box(PX0 - 1, PY1, PX1 + 1, PY1 + 1, dim);
    box(PX0 - 1, PY0, PX0, PY1, dim);
    box(PX1, PY0, PX1 + 1, PY1, dim);
    if (!ft || now_us() - ft > 5000000) text(PX0 + 130, 280, 2, "no spectrum from Maia SDR", rgb(0xFF6A5A));
}

// ---- encoder ---------------------------------------------------------------------------------------------
static pid_t  g_enc_pid = 0;
static int    g_enc_in = -1, g_enc_out = -1, g_enc_kbps = 0;
static double g_enc_fps = 0;
static pthread_mutex_t g_enc_lock = PTHREAD_MUTEX_INITIALIZER;   // g_enc_in, for the drawing thread

static void enc_stop(void) {
    pthread_mutex_lock(&g_enc_lock);
    if (g_enc_in >= 0) close(g_enc_in);
    if (g_enc_out >= 0) close(g_enc_out);
    g_enc_in = g_enc_out = -1;
    pthread_mutex_unlock(&g_enc_lock);
    if (g_enc_pid > 0) { kill(g_enc_pid, SIGKILL); waitpid(g_enc_pid, NULL, 0); }
    g_enc_pid = 0;
}

static int enc_start(const SpecCfg* c) {
    int in[2], out[2];
    char rate[32], gop[16], buf[32];
    const char* bin = spec_env("DVBT_SPECTRUM_FFMPEG", "ffmpeg");
    // ffmpeg believes it gets 25 pictures per second, so its bit rate is scaled
    snprintf(rate, sizeof(rate), "%.0fk", c->kbps * 25 / c->fps);
    snprintf(buf, sizeof(buf), "%.0fk", c->kbps * 1.2);
    snprintf(gop, sizeof(gop), "%d", c->fps < 1 ? 1 : (int)(c->fps * 2 + 0.5));   // a full picture every 2 s
    if (pipe2(in, O_CLOEXEC) != 0) return -1;
    if (pipe2(out, O_CLOEXEC) != 0) { close(in[0]); close(in[1]); return -1; }
    pid_t p = fork();
    if (p == 0) {
        int dn = open("/dev/null", O_WRONLY);
        dup2(in[0], 0);
        dup2(out[1], 1);
        if (dn >= 0 && !getenv("DVBT_SPECTRUM_FFMPEG")) dup2(dn, 2);
        signal(SIGPIPE, SIG_DFL);
        execlp(bin, "ffmpeg", "-nostdin", "-v", "error", "-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", "720x576",
               "-r", "25", "-i", "pipe:0", "-c:v", "mpeg2video", "-threads", "1", "-bf", "0", "-g", gop, "-sc_threshold", "1000000000",
               "-b:v", rate, "-maxrate", rate, "-bufsize", buf, "-qmin", "2", "-aspect", "16:9", "-flush_packets", "1",
               "-f", "rawvideo", "pipe:1", (char*)NULL);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    if (p < 0) { close(in[1]); close(out[0]); return -1; }
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    pthread_mutex_lock(&g_enc_lock);
    g_enc_pid = p;
    g_enc_in = in[1];
    g_enc_out = out[0];
    g_enc_kbps = c->kbps;
    g_enc_fps = c->fps;
    pthread_mutex_unlock(&g_enc_lock);
    return 0;
}

// Draws and feeds the encoder; in a thread of its own because the encoder may take a while to read a picture
static void* draw_thread(void* arg) {
    int64_t next = now_us();
    (void)arg;
    for (;;) {
        SpecCfg c = cfg_get(NULL);
        pthread_mutex_lock(&g_enc_lock);
        int fd = c.enabled && g_enc_in >= 0 ? fcntl(g_enc_in, F_DUPFD_CLOEXEC, 3) : -1;
        pthread_mutex_unlock(&g_enc_lock);
        if (fd < 0) { usleep(100000); next = now_us(); continue; }
        draw(&c);
        for (size_t k = 0; k < FRAME_BYTES; ) {
            ssize_t r = write(fd, g_pic + k, FRAME_BYTES - k);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            k += (size_t)r;
        }
        close(fd);
        next += (int64_t)(1e6 / c.fps);
        int64_t d = next - now_us();
        if (d < 0) next = now_us();
        else usleep((useconds_t)d);
    }
    return NULL;
}

// ---- video: ffmpeg's output picture by picture, and a picture that repeats the last one -------------------
typedef struct { uint8_t* b; size_t n; int gop; } Pic;
#define PQ 16
static Pic g_pq[PQ];
static int g_pq_n = 0;

static Pic pq_take(void) {
    Pic p = g_pq[0];
    memmove(g_pq, g_pq + 1, sizeof(Pic) * (size_t)--g_pq_n);
    return p;
}

static void put_bits(uint8_t* b, size_t* pos, unsigned v, int n) {
    for (int i = n - 1; i >= 0; --i, ++*pos) if (v >> i & 1) b[*pos / 8] |= (uint8_t)(0x80 >> (*pos % 8));
}

// temporal_reference (10 bits after the picture start code) and vbv_delay "not given"
static void pic_patch(uint8_t* p, unsigned tr) {
    p[4] = (uint8_t)(tr >> 2);
    p[5] = (uint8_t)((tr & 3) << 6 | (p[5] & 0x38) | 7);
    p[6] = 0xFF;
    p[7] = (uint8_t)(0xF8 | (p[7] & 7));
}

// A P picture in which every macroblock is taken over from the picture before
#define REPEAT_MAX 512
static size_t pic_repeat(uint8_t* b, unsigned tr) {
    static const uint8_t ext[9] = { 0, 0, 1, 0xB5, 0x81, 0x1F, 0xF3, 0x41, 0x80 };
    size_t n = 9;
    memset(b, 0, REPEAT_MAX);
    b[2] = 1;
    b[5] = 2 << 3;                              // P
    b[7] = 3;                                   // full_pel 0, forward_f_code 7 (its last bit is in the next byte)
    b[8] = 0x80;
    pic_patch(b, tr);
    memcpy(b + n, ext, sizeof(ext));
    n += sizeof(ext);
    for (int row = 1; row <= PH / 16; ++row) {
        size_t pos = (n + 4) * 8;
        b[n + 2] = 1;
        b[n + 3] = (uint8_t)row;
        put_bits(b, &pos, 2, 5);                // quantiser scale
        put_bits(b, &pos, 0, 1);                // no extra information
        put_bits(b, &pos, 1, 1);                // the first macroblock: motion only, 0 and 0
        put_bits(b, &pos, 1, 3);
        put_bits(b, &pos, 3, 2);
        put_bits(b, &pos, 8, 11);               // on to the last of 45 (increment 33 + 11); those between are skipped
        put_bits(b, &pos, 10, 8);
        put_bits(b, &pos, 1, 3);
        put_bits(b, &pos, 3, 2);
        n = (pos + 7) / 8;
    }
    return n;
}

static void es_in(const uint8_t* d, size_t n) {      // NULL: forget what is there
    static uint8_t buf[1 << 20];
    static size_t have = 0, scan = 0;
    static int slices = 0, gop = 0;
    if (!d || have + n > sizeof(buf)) {
        have = scan = 0;
        slices = gop = 0;
        while (g_pq_n) free(g_pq[--g_pq_n].b);
        if (!d || n > sizeof(buf)) return;
    }
    memcpy(buf + have, d, n);
    have += n;
    while (scan + 4 <= have) {
        if (buf[scan] || buf[scan + 1] || buf[scan + 2] != 1) { ++scan; continue; }
        uint8_t code = buf[scan + 3];
        if (slices && (code == 0x00 || code == 0xB3 || code == 0xB8 || code == 0xB7)) {    // the next picture begins
            if (g_pq_n == PQ) free(pq_take().b);
            uint8_t* c = malloc(scan);
            if (c) { memcpy(c, buf, scan); g_pq[g_pq_n++] = (Pic){ c, scan, gop }; }
            memmove(buf, buf + scan, have - scan);
            have -= scan;
            scan = 0;
            slices = gop = 0;
            continue;
        }
        if (code == 0xB8) gop = 1;
        if (code >= 1 && code <= 0xAF) slices = 1;
        scan += 4;
    }
}

// ---- transport stream ------------------------------------------------------------------------------------
#define FIFO 8192
static uint8_t (*g_fifo)[188];
static unsigned g_fh = 0, g_ft = 0;              // taken, put
static uint8_t g_tab[16][188];                  // the tables go out before the pictures that wait
static int g_tab_n = 0;
static uint8_t g_cc_pat, g_cc_pmt, g_cc_sdt, g_cc_v;
static unsigned long long g_sent = 0;

static void fifo_put(const uint8_t* p) { if (g_ft - g_fh < FIFO) memcpy(g_fifo[g_ft++ % FIFO], p, 188); }

static void section(const uint8_t* sec, size_t len, uint16_t pid, uint8_t* cc) {
    if (g_tab_n <= 14) g_tab_n += si_section_to_ts(sec, len, pid, cc, &g_tab[g_tab_n], 2);
}

static void tables(const SpecCfg* c, unsigned ver, int sdt) {
    uint8_t s[256];
    size_t pos = si_long_header(s, 0x00, 0xB0, 1, ver, 0, 0);            // PAT without a NIT
    si_put16(s + pos, (unsigned)c->program);
    si_put16(s + pos + 2, 0xE000u | (unsigned)c->pmt_pid);
    section(s, si_finish(s, pos + 4, 1, sizeof(s)), 0, &g_cc_pat);
    SiEs es = { .stream_type = 2, .pid = (uint16_t)c->video_pid };
    section(s, si_build_pmt(s, sizeof(s), (unsigned)c->program, ver, es.pid, &es, 1), (uint16_t)c->pmt_pid, &g_cc_pmt);
    if (!sdt) return;
    char name[96];                                                       // dvbt_si.h has names of 31 characters only
    if (c->name[0]) snprintf(name, sizeof(name), "Receiver %s Spectrum Analyzer", c->name);
    else snprintf(name, sizeof(name), "Receiver Spectrum Analyzer");
    size_t nl = strlen(name);
    pos = si_long_header(s, 0x42, 0xF0, 1, ver, 0, 0);
    si_put16(s + pos, 1);
    s[pos + 2] = 0xFF;
    si_put16(s + pos + 3, (unsigned)c->program);
    s[pos + 5] = 0xFC;
    si_put16(s + pos + 6, 4u << 13 | (unsigned)(nl + 5));
    pos += 8;
    s[pos++] = 0x48;
    s[pos++] = (uint8_t)(nl + 3);
    s[pos++] = 1;                                                        // digital television
    s[pos++] = 0;
    s[pos++] = (uint8_t)nl;
    memcpy(s + pos, name, nl);
    section(s, si_finish(s, pos + nl, 1, sizeof(s)), 0x11, &g_cc_sdt);
}

// One picture as a PES. Its first packet has room for the PCR, which is written when the packet leaves.
static void pes(const uint8_t* d, size_t n, uint64_t pts, int rai, uint16_t pid) {
    uint8_t h[14] = { 0, 0, 1, 0xE0, 0, 0, 0x84, 0x80, 5 };
    h[9] = (uint8_t)(0x21 | (pts >> 29 & 0x0E));
    h[10] = (uint8_t)(pts >> 22);
    h[11] = (uint8_t)(1 | (pts >> 14 & 0xFE));
    h[12] = (uint8_t)(pts >> 7);
    h[13] = (uint8_t)(1 | (pts << 1 & 0xFE));
    size_t hn = sizeof(h), off = 0, total = hn + n;
    for (int first = 1; off < total; first = 0) {
        uint8_t p[188];
        size_t af = first ? 8 : 0, left = total - off;     // af = bytes of the adaptation field with its length
        if (left < 184 - af) af = 184 - left;
        p[0] = 0x47;
        p[1] = (uint8_t)((first ? 0x40 : 0) | pid >> 8);
        p[2] = (uint8_t)pid;
        p[3] = (uint8_t)((af ? 0x30 : 0x10) | g_cc_v);
        g_cc_v = (g_cc_v + 1) & 15;
        if (af) {
            memset(p + 4, 0xFF, af);
            p[4] = (uint8_t)(af - 1);
            if (af > 1) p[5] = first ? (uint8_t)(0x10 | (rai ? 0x40 : 0)) : 0;
        }
        for (size_t i = 4 + af; i < 188; ++i, ++off) p[i] = off < hn ? h[off] : d[off - hn];
        fifo_put(p);
    }
}

static int pcr_stamp(uint8_t* p, uint64_t pcr27) {
    if (!(p[3] & 0x20) || p[4] < 7 || !(p[5] & 0x10)) return 0;
    uint64_t b = pcr27 / 300 & 0x1FFFFFFFFULL;
    unsigned e = (unsigned)(pcr27 % 300);
    p[6] = (uint8_t)(b >> 25);
    p[7] = (uint8_t)(b >> 17);
    p[8] = (uint8_t)(b >> 9);
    p[9] = (uint8_t)(b >> 1);
    p[10] = (uint8_t)((b & 1) << 7 | 0x7E | e >> 8);
    p[11] = (uint8_t)e;
    return 1;
}

// The next packet to leave at time t (us): tables, a PCR when the last one is old, pictures. 0 = nothing waits
static int next_packet(uint8_t* p, int64_t t, uint16_t pid) {
    static int64_t t_pcr = 0;
    static uint8_t cc = 0;                       // of the last video packet that left
    if (g_tab_n) {
        memcpy(p, g_tab[0], 188);
        memmove(g_tab, g_tab + 1, sizeof(g_tab[0]) * (size_t)--g_tab_n);
        return 1;
    }
    if (g_ft == g_fh) return 0;
    memcpy(p, g_fifo[g_fh % FIFO], 188);
    if (!(p[3] & 0x20) && (t - t_pcr > 30000 || t < t_pcr)) {
        memset(p, 0xFF, 188);                    // a packet with the PCR alone does not count in the continuity
        p[0] = 0x47;
        p[1] = (uint8_t)(pid >> 8);
        p[2] = (uint8_t)pid;
        p[3] = 0x20 | cc;
        p[4] = 183;
        p[5] = 0x10;
    } else {
        g_fh++;
        cc = p[3] & 15;
    }
    if (pcr_stamp(p, (uint64_t)t * 27)) t_pcr = t;
    return 1;
}

static int dest_open(const SpecCfg* c, struct sockaddr_storage* a, socklen_t* al) {
    char port[8];
    struct addrinfo hint = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM }, *r = NULL;
    snprintf(port, sizeof(port), "%d", c->port & 0xFFFF);
    if (getaddrinfo(c->host, port, &hint, &r) != 0 || !r) return -1;
    memcpy(a, r->ai_addr, r->ai_addrlen);
    *al = r->ai_addrlen;
    int fd = socket(r->ai_family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd >= 0 && r->ai_family == AF_INET) {
        unsigned char ttl = 8;                   // counts for a multicast address only
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, 1);
    }
    freeaddrinfo(r);
    return fd;
}

static void write_status(int running, double coded_per_s, const char* error) {
    char t[512], tmp[256];
    pthread_mutex_lock(&g_lock);
    int64_t now = now_us(), oldest = now > 60000000 ? now - 60000000 : 0;
    int cols = 0;
    for (int i = 0; i < NCOL; ++i) cols += g_seen[i] > oldest;
    int n = snprintf(t, sizeof(t), "{\"running\":%s,\"spectrum_age_s\":%.1f,\"plot_low_mhz\":%.4f,\"plot_high_mhz\":%.4f,\"covered_pct\":%d,"
                     "\"new_pictures_per_s\":%.1f,\"packets_sent\":%llu,\"error\":\"%s\"}\n", running ? "true" : "false",
                     g_frame_t ? (double)(now - g_frame_t) / 1e6 : -1.0, g_low, g_high, cols * 100 / NCOL, coded_per_s, g_sent, error);
    pthread_mutex_unlock(&g_lock);
    snprintf(tmp, sizeof(tmp), "%s.new", spec_status_path());
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    int ok = fwrite(t, 1, (size_t)n, f) == (size_t)n;
    if (fclose(f) == 0 && ok) rename(tmp, spec_status_path());
}

#define DELAY_US 900000LL       // from the moment a picture is queued to the moment it is shown

int main(int argc, char** argv) {
    for (int o; (o = getopt(argc, argv, "m:r:")) != -1; ) {
        if (o == 'm') g_maia_port = atoi(optarg);
        else if (o == 'r') g_phy = optarg;
        else { fprintf(stderr, "dvbt_spectrum [-m port of maia-httpd] [-r directory of the ad9361-phy device]\n"); return 1; }
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_quit);
    signal(SIGINT, on_quit);
    g_fifo = malloc(FIFO * 188);
    if (!g_fifo) return 1;
    cfg_poll();
    pthread_t t;
    if (pthread_create(&t, NULL, maia_thread, NULL) || pthread_create(&t, NULL, sweep_thread, NULL) ||
        pthread_create(&t, NULL, draw_thread, NULL)) return 1;

    struct sockaddr_storage to;
    socklen_t to_len = 0;
    int sock = -1, gen = -1, on = 0, started = 0, coded = 0;
    unsigned ver = 0, tr = 0;
    int64_t t0 = 0, pic = 0, t_tab = 0, t_sdt = 0, t_stat = 0, t_cfg = 0, t_enc = 0, t_dest = 0, t_send = 0, t_out = 0;
    double budget = 0;
    const char* error = "";
    static uint8_t in[65536], rep[REPEAT_MAX];
    for (;;) {
        int64_t now = now_us();
        int g;
        if (g_quit) {                            // put Maia's rate back, and let a look beside the channel end
            for (int i = 0; i < 12 && g_rate_changed; ++i) usleep(50000);
            (void)dvbt_clock_lock();
            enc_stop();
            return 0;
        }
        if (now - t_cfg > 500000) { cfg_poll(); t_cfg = now; }
        SpecCfg c = cfg_get(&g);
        if (g != gen) {                          // new settings: the stream goes on
            gen = g;
            ver = (ver + 1) & 31;
            t_tab = t_sdt = t_dest = 0;
            if (sock >= 0) close(sock);
            sock = -1;
            if (g_enc_pid && (!c.enabled || c.kbps != g_enc_kbps || c.fps != g_enc_fps)) {
                enc_stop();
                es_in(NULL, 0);
                t_enc = 0;
            }
        }
        if (!c.enabled) {
            if (on || !t_stat) { write_status(0, 0, ""); t_stat = now; }
            on = 0;
            usleep(500000);
            continue;
        }
        if (!on) {
            on = 1;
            started = 0;
            g_fh = g_ft = 0;
            g_tab_n = 0;
            t0 = t_send = now;
            t_out = 0;
            pic = 0;
            budget = 0;
            error = "";
        }
        if (sock < 0 && (!t_dest || now - t_dest > 5000000)) {
            sock = dest_open(&c, &to, &to_len);
            t_dest = now;
            error = sock < 0 ? "the host is not known" : "";
        }
        if (g_enc_pid && waitpid(g_enc_pid, NULL, WNOHANG) == g_enc_pid) {
            g_enc_pid = 0;
            enc_stop();
            es_in(NULL, 0);
            error = "the video encoder stopped";
        }
        if (!g_enc_pid && (!t_enc || now - t_enc > 3000000)) {
            if (enc_start(&c) != 0) error = "the video encoder does not start";
            t_enc = now;
        }
        struct pollfd pf = { g_enc_out, POLLIN, 0 };
        ssize_t r = -1;
        if (g_enc_out >= 0 && poll(&pf, 1, 4) > 0) r = read(g_enc_out, in, sizeof(in));
        if (r > 0) es_in(in, (size_t)r);
        else if (g_enc_out < 0 || pf.revents) usleep(4000);

        now = now_us();
        if (now - t0 > pic * 40000 + 1000000) pic = (now - t0) / 40000;            // after a pause: leave the gap out
        for (; pic * 40000 <= now - t0; ++pic) {
            uint64_t pts = (uint64_t)(pic * 3600 + DELAY_US * 9 / 100) & 0x1FFFFFFFFULL;
            while (!started && g_pq_n && !g_pq[0].gop) free(pq_take().b);
            if (g_pq_n) {
                Pic p = pq_take();
                if (p.gop) { tr = 0; tables(&c, ver, 0); t_tab = now; }
                for (size_t i = 0; i + 8 < p.n; ++i)
                    if (!p.b[i] && !p.b[i + 1] && p.b[i + 2] == 1 && !p.b[i + 3]) { pic_patch(p.b + i, tr); break; }
                pes(p.b, p.n, pts, p.gop, (uint16_t)c.video_pid);
                free(p.b);
                started = 1;
                coded++;
            } else if (started) {
                pes(rep, pic_repeat(rep, tr), pts, 0, (uint16_t)c.video_pid);
            } else continue;
            tr = (tr + 1) & 1023;
        }
        if (started && now - t_tab > 200000) {
            int s = now - t_sdt > 1000000;
            tables(&c, ver, s);
            t_tab = now;
            if (s) t_sdt = now;
        }
        // leave at an even rate, above what the pictures need on average
        const double rate = (c.kbps * 1.5 + 250) * 1e3 / (8 * 188);               // packets per second
        budget += (double)(now - t_send) * 1e-6 * rate;
        t_send = now;
        if (budget > 10) budget = 10;
        for (int n = 7; n == 7; ) {
            uint8_t d[7 * 188];
            for (n = 0; n < 7 && budget >= 1; ++n, budget -= 1) {
                int64_t t = t_out + (int64_t)(1e6 / rate);      // the time of each packet, also inside a datagram
                if (t < now - t0) t = now - t0;
                if (!next_packet(d + n * 188, t, (uint16_t)c.video_pid)) break;
                t_out = t;
            }
            if (n && sock >= 0 && sendto(sock, d, (size_t)n * 188, 0, (struct sockaddr*)&to, to_len) > 0) g_sent += (unsigned)n;
        }
        if (now - t_stat > 2000000) {
            write_status(1, coded * 1e6 / (double)(now - t_stat), error);
            coded = 0;
            t_stat = now;
        }
    }
}
