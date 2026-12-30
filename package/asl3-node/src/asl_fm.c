// asl_fm: the board's radio chip as the FM voice radio of the AllStarLink node (RADIO=fm in node.conf).
//
//   antenna -> AD936x -> fm_modem.h -> (chan_usrp: UDP, 8 kHz PCM, only while the squelch is open) -> app_rpt
//   app_rpt -> (chan_usrp, only while the node transmits) -> fm_modem.h -> AD936x -> antenna
//
// The chip is never shared: the DVB-T transmit daemon and this program hold a lock on RADIO_LOCK for as long as the
// radio is theirs, and this one also waits until no DVB-T receiver runs.
//
// Two processes, so that the transmitter goes off whatever happens:
//   worker  does everything below. It says once per block that it is alive.
//   guard   its parent. When the worker ends, hangs for a second or transmits longer than it may, the guard ends it
//           and mutes the radio. When the guard is killed, the worker gets SIGTERM and mutes the radio itself.
//
// Transmitting needs "tx 1" in the settings, a node that is keyed, and no /tmp/dvbt_tx_inhibit (the board's emergency
// stop). Off the air both outputs are at -89 dB, the TX LO is powered down and calib_mode is manual_tx_quad
// (doc/tx_calibration_bursts.md).
//
// Usage: asl_fm -c <settings> -s <status file> [-i port] [-o port]      (15647, 15646, both on 127.0.0.1)
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include "iio_dma.h"
#include "fm_modem.h"

#define RADIO_LOCK  "/run/radio.lock"
#define PTT_OWNER   "/run/ptt_owner"           // watchconsoletx.sh leaves the PTT line alone while this process lives
#define INHIBIT     "/tmp/dvbt_tx_inhibit"
#define PHY         "/sys/bus/iio/devices/iio:device0/"
#define PHY_REG     "/sys/kernel/debug/iio/iio:device0/direct_reg_access"
#define BLOCK_BYTES (FM_BLOCK * 4)
#define TX_BLOCKS   4                          // 80 ms
#define RX_BLOCKS   6
#define QUEUE       16                         // frames from the node
#define QUEUE_START 3                          // 60 ms before the transmitter is keyed
#define QUEUE_MAX   10                         // more than this: the node's clock is faster, drop one

typedef struct {
    long rx_hz, tx_hz;
    int wide, simplex, tx, atten_db, rx_port, tx_port, limit_s;
    int rx_gain;                               // dB, -1: automatic
    float rx_tone, tx_tone, squelch, ppm, rx_audio, tx_audio;        // the last two in dB
} Cfg;
static Cfg cfg = {.wide = 1, .atten_db = 30, .rx_gain = -1, .rx_port = 1, .tx_port = 1, .limit_s = 180, .squelch = 10};

static volatile sig_atomic_t g_stop, g_fail;
static int g_beat = -1;                        // pipe to the guard: W waiting, S the radio is ours, R receiver, T transmitter, K key, U unkey
static const char* g_state_file;
static const char* g_conf;
static int g_atten = 89, g_tx_mult = 256;     // __atomic: the levels of the transmitter, which may change while it is on; 256: as it comes
static int g_tx_on, g_tx_late, g_rx_mute;      // __atomic: transmitting, over the time limit, simplex: deaf

static void on_stop(int s) { (void)s; g_stop = 1; }
static void beat(char c) { if (g_beat >= 0) (void)!write(g_beat, &c, 1); }
static void ms(int n) { struct timespec t = {n / 1000, (n % 1000) * 1000000L}; nanosleep(&t, NULL); }
static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

// ---- the radio chip

static int phy_put(const char* attr, const char* v) {
    char p[160];
    snprintf(p, sizeof(p), PHY "%s", attr);
    return iio_dma_write_sysfs(p, v);
}
static int phy_num(const char* attr, long long v) {
    char b[32];
    snprintf(b, sizeof(b), "%lld", v);
    return phy_put(attr, b);
}
static int phy_get(const char* attr, double* v) {
    char p[160], b[64], *e;
    snprintf(p, sizeof(p), PHY "%s", attr);
    if (iio_dma_read_sysfs(p, b, sizeof(b)) != 0) return -1;
    *v = strtod(b, &e);
    return e == b ? -1 : 0;
}

// The PTT line is GPO0 of the chip, bit 4 of register 0x27; the other bits belong to the LNB supply
static void ptt(int on) {
    char b[32];
    if (iio_dma_write_sysfs(PHY_REG, "0x27") != 0 || iio_dma_read_sysfs(PHY_REG, b, sizeof(b)) != 0) return;
    long v = strtol(b, NULL, 0);
    snprintf(b, sizeof(b), "0x27 0x%lX", (unsigned long)(on ? v | 0x10 : v & ~0x10L));
    (void)iio_dma_write_sysfs(PHY_REG, b);
    if (access("/sys/class/leds/ptt/brightness", W_OK) == 0) (void)iio_dma_write_sysfs("/sys/class/leds/ptt/brightness", on ? "1" : "0");
}

static void mute(void) {
    (void)phy_put("out_voltage0_hardwaregain", "-89.00");
    (void)phy_put("out_voltage1_hardwaregain", "-89.00");
    (void)phy_put("out_altvoltage1_TX_LO_powerdown", "1");
    (void)phy_put("calib_mode", "manual_tx_quad");
    ptt(0);
}

static void dev_rate(const char* dev, const char* attr) {
    char p[160], v[16];
    int i = iio_dma_find_device(dev);
    if (i < 0) return;
    snprintf(p, sizeof(p), "/sys/bus/iio/devices/iio:device%d/%s", i, attr);
    snprintf(v, sizeof(v), "%d", FM_FS);
    (void)iio_dma_write_sysfs(p, v);
}

static long on_board(double hz) { return lrint(hz / (1 + cfg.ppm * 1e-6)); }     // what to ask of a crystal that is off

static void rx_gain(void) {
    char a[64];
    snprintf(a, sizeof(a), "in_voltage%d_gain_control_mode", cfg.rx_port - 1);
    (void)phy_put(a, cfg.rx_gain < 0 ? "slow_attack" : "manual");
    snprintf(a, sizeof(a), "in_voltage%d_hardwaregain", cfg.rx_port - 1);
    if (cfg.rx_gain >= 0) (void)phy_num(a, cfg.rx_gain);
}

static int db_mult(float db) { return (int)lrintf(256 * powf(10, db / 20)); }

static void tx_levels(void) {
    __atomic_store_n(&g_atten, cfg.atten_db, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tx_mult, db_mult(cfg.tx_audio), __ATOMIC_RELEASE);
}

static void louder(const int16_t* in, int mult, int16_t* out) {
    for (int i = 0; i < FM_VOICE; i++) {
        int v = in[i] * mult / 256;
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
    }
}

static int tx_gain(int atten) {
    char a[48], db[16];
    snprintf(a, sizeof(a), "out_voltage%d_hardwaregain", cfg.tx_port - 1);
    snprintf(db, sizeof(db), "-%d.00", atten);
    return phy_put(a, db);
}

static int radio_setup(void) {
    double v = 0, w = 0;
    mute();
    (void)phy_put("ensm_mode", "fdd");
    (void)phy_put("trx_rate_governor", "nominal");
    // 3.072 MS/s is valid with every filter another program may have left, and without one
    for (int i = 0; i < 2; i++) {
        (void)phy_num("in_voltage_sampling_frequency", FM_FS);
        (void)phy_num("out_voltage_sampling_frequency", FM_FS);
        (void)phy_put("in_out_voltage_filter_fir_en", "0");
        (void)phy_put("in_voltage_filter_fir_en", "0");
        (void)phy_put("out_voltage_filter_fir_en", "0");
    }
    dev_rate("cf-ad9361-dds-core-lpc", "out_voltage_sampling_frequency");
    dev_rate("cf-ad9361-lpc", "in_voltage_sampling_frequency");
    if (phy_get("in_voltage_sampling_frequency", &v) || phy_get("out_voltage_sampling_frequency", &w) || fabs(v - FM_FS) > 50 || fabs(w - FM_FS) > 50) {
        fprintf(stderr, "asl_fm: the radio did not take the sample rate (%.0f, %.0f)\n", v, w);
        return -1;
    }
    (void)phy_put("in_voltage_rf_bandwidth", "500000");
    (void)phy_put("out_voltage_rf_bandwidth", "1000000");
    rx_gain();
    (void)phy_put("out_altvoltage0_RX_LO_powerdown", "0");
    if (phy_num("out_altvoltage0_RX_LO_frequency", on_board((double)cfg.rx_hz - FM_OFFSET)) != 0 ||
        (cfg.tx && phy_num("out_altvoltage1_TX_LO_frequency", on_board((double)cfg.tx_hz)) != 0)) {
        fprintf(stderr, "asl_fm: the radio did not take the frequency\n");
        return -1;
    }
    mute();                                    // nothing above may have left the transmitter on
    return 0;
}

// ---- status, for asl_node json status

static void status(const char* state, const FmRx* r, float load) {
    char tmp[300];
    double gain = 0;
    char a[48];
    if (!g_state_file) return;
    snprintf(a, sizeof(a), "in_voltage%d_hardwaregain", cfg.rx_port - 1);
    if (r) (void)phy_get(a, &gain);
    snprintf(tmp, sizeof(tmp), "%s.new", g_state_file);
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "STATE %s\n", state);
    if (r) fprintf(f, "LEVEL %.0f\nQUIET %.0f\nOFFSET %.0f\nLOAD %.0f\nGAIN %.0f\n", (double)r->level_db - gain, (double)r->quiet_db, (double)r->offset_hz, (double)load, gain);
    if (fclose(f) == 0) (void)rename(tmp, g_state_file);
}

// ---- transmitter

static int udp(int port, int to) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)(to ? 0 : port)), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0 || bind(s, (struct sockaddr*)&a, sizeof(a))) return -1;
    a.sin_port = htons((uint16_t)port);
    return to && connect(s, (struct sockaddr*)&a, sizeof(a)) ? -1 : s;
}

static int16_t q_pcm[QUEUE][FM_VOICE];
static int q_head, q_n, q_end;                 // q_end: the node has unkeyed
static double q_last;

// One packet of the node, if there is one within wait_ms
static int take(int s, int wait_ms) {
    uint8_t b[600];
    struct pollfd p = {.fd = s, .events = POLLIN};
    if (poll(&p, 1, wait_ms) <= 0) return 0;
    ssize_t n = recv(s, b, sizeof(b), MSG_DONTWAIT);
    if (n < 32 || memcmp(b, "USRP", 4)) return 1;
    if (!b[15]) { q_end = 1; return 1; }       // unkeyed
    if (n < 32 + 2 * FM_VOICE || b[23]) return 1;                     // not sound
    q_end = 0;
    q_last = now_s();
    if (q_n >= QUEUE_MAX) { q_head = (q_head + 1) % QUEUE; q_n--; }
    int16_t* d = q_pcm[(q_head + q_n++) % QUEUE];
    for (int i = 0; i < FM_VOICE; i++) d[i] = (int16_t)(b[32 + 2 * i] | b[33 + 2 * i] << 8);
    return 1;
}

static int may_transmit(void) { return !g_stop && access(INHIBIT, F_OK) != 0; }

static int push(IioDma* d, FmTx* t, const int16_t* pcm) {
    static int16_t iq[2 * FM_BLOCK], loud[FM_VOICE];
    int mult = __atomic_load_n(&g_tx_mult, __ATOMIC_ACQUIRE);
    if (pcm && mult != 256) { louder(pcm, mult, loud); pcm = loud; }
    fm_tx_block(t, pcm, iq);
    for (int i = 0; i < 10; i++) {
        if (!may_transmit()) return -1;
        int rc = iio_dma_tx_push(d, iq, BLOCK_BYTES, 50);
        if (rc == 0) { beat('T'); return 0; }
        if (rc < 0) return -1;
    }
    return -1;
}

// One transmission, from the node's key to its unkey
static void transmit(int s, FmTx* t) {
    IioDma d;
    int good = 1, atten = 89;
    double t0 = now_s();
    beat('K');
    __atomic_store_n(&g_rx_mute, cfg.simplex, __ATOMIC_RELEASE);
    fm_tx_reset(t);
    if (iio_dma_open_ch(&d, "cf-ad9361-dds-core-lpc", 1, BLOCK_BYTES, TX_BLOCKS, cfg.tx_port == 2 ? 2 : 0) != 0) {
        fprintf(stderr, "asl_fm: no way to the transmitter\n");
        mute();
        beat('U');
        __atomic_store_n(&g_rx_mute, 0, __ATOMIC_RELEASE);
        ms(1000);
        q_n = 0;
        return;
    }
    // The carrier first, still at -89 dB; then the PTT line, which gives a relay 30 ms; then the power
    for (int i = 0; i < 3 && good; i++) good = push(&d, t, NULL) == 0;
    if (good) good = phy_num("out_altvoltage1_TX_LO_frequency", on_board((double)cfg.tx_hz)) == 0 && phy_put("out_altvoltage1_TX_LO_powerdown", "0") == 0;
    if (good) {
        ms(10);
        ptt(1);
        ms(30);
        atten = __atomic_load_n(&g_atten, __ATOMIC_ACQUIRE);
        good = may_transmit() && tx_gain(atten) == 0;
    }
    if (good) __atomic_store_n(&g_tx_on, 1, __ATOMIC_RELEASE);
    while (good) {
        while (take(s, 0)) {}
        if (!q_n && (q_end || now_s() - q_last > 0.2)) break;
        if (now_s() - t0 > cfg.limit_s) { __atomic_store_n(&g_tx_late, 1, __ATOMIC_RELEASE); break; }
        int want = __atomic_load_n(&g_atten, __ATOMIC_ACQUIRE);
        if (want != atten) {
            if (!may_transmit() || tx_gain(want) != 0) break;
            atten = want;
        }
        const int16_t* pcm = NULL;
        if (q_n) { pcm = q_pcm[q_head]; q_head = (q_head + 1) % QUEUE; q_n--; }
        good = push(&d, t, pcm) == 0;
    }
    // The last push returns when the last sound is on the air
    for (int i = 0; i < TX_BLOCKS && good; i++) good = push(&d, t, NULL) == 0;
    mute();
    if (!good && may_transmit()) {             // not to be tried again and again while the node is keyed
        fprintf(stderr, "asl_fm: the transmitter does not take samples\n");
        g_fail = g_stop = 1;                   // asl_node starts this program again
    }
    iio_dma_close(&d);
    beat('U');
    __atomic_store_n(&g_tx_on, 0, __ATOMIC_RELEASE);
    if (cfg.simplex) ms(100);                  // the own signal is still in the receiver's buffers
    __atomic_store_n(&g_rx_mute, 0, __ATOMIC_RELEASE);
}

static void* tx_thread(void* arg) {
    static FmTx t;
    int s = *(int*)arg;
    fm_tx_init(&t, cfg.wide, cfg.tx_tone);
    while (!g_stop) {
        (void)take(s, 100);
        if (q_n && now_s() - q_last > 0.2) q_n = 0;
        if (q_end) { q_n = q_n >= QUEUE_START ? q_n : 0; }
        if (__atomic_load_n(&g_tx_late, __ATOMIC_ACQUIRE)) {          // off until the node has let go
            q_n = 0;
            if (q_end || now_s() - q_last > 0.2) __atomic_store_n(&g_tx_late, 0, __ATOMIC_RELEASE);
        } else if (!cfg.tx || !may_transmit()) q_n = 0;
        else if (q_n >= QUEUE_START) transmit(s, &t);
    }
    return NULL;
}

// ---- receiver

static void say(int out, uint32_t seq, const int16_t* pcm) {
    uint8_t b[32 + 2 * FM_VOICE] = "USRP";
    b[4] = (uint8_t)(seq >> 24); b[5] = (uint8_t)(seq >> 16); b[6] = (uint8_t)(seq >> 8); b[7] = (uint8_t)seq;
    b[15] = 1;                                 // every such packet keys the node; it unkeys when they stop
    for (int i = 0; i < FM_VOICE; i++) { b[32 + 2 * i] = (uint8_t)pcm[i]; b[33 + 2 * i] = (uint8_t)((uint16_t)pcm[i] >> 8); }
    (void)!send(out, b, sizeof(b), 0);         // fails while the node is starting
}

static int read_settings(const char* path, Cfg* c);

// The levels in the settings file count at once. Everything else in it needs a restart of this program.
static void new_levels(FmRx* r) {
    static struct stat was;
    struct stat now;
    if (stat(g_conf, &now) != 0 || (now.st_ino == was.st_ino && now.st_mtim.tv_sec == was.st_mtim.tv_sec && now.st_mtim.tv_nsec == was.st_mtim.tv_nsec)) return;
    was = now;
    Cfg c = {.wide = 1, .atten_db = 30, .rx_gain = -1, .rx_port = 1, .tx_port = 1, .limit_s = 180, .squelch = 10};
    if (read_settings(g_conf, &c) != 0) return;
    int gain = c.rx_gain != cfg.rx_gain;
    cfg.atten_db = c.atten_db; cfg.rx_gain = c.rx_gain; cfg.rx_audio = c.rx_audio; cfg.tx_audio = c.tx_audio;
    cfg.squelch = r->open_db = c.squelch;
    if (gain) rx_gain();
    tx_levels();
}

static int receive(int out) {
    static FmRx r;
    int16_t pcm[FM_VOICE], loud[FM_VOICE];
    IioDma d;
    uint32_t seq = 1, id, len;
    const void* p;
    int n = 0, late = 0, rc = 0;
    float load = 0;
    fm_rx_init(&r, cfg.wide, cfg.rx_tone, cfg.squelch);
    if (iio_dma_open_ch(&d, "cf-ad9361-lpc", 0, BLOCK_BYTES, RX_BLOCKS, cfg.rx_port == 2 ? 2 : 0) != 0) {
        fprintf(stderr, "asl_fm: no way to the receiver\n");
        return 1;
    }
    while (!g_stop) {
        int e = iio_dma_rx_acquire(&d, &id, &p, &len, 100);
        if (e == 1 && ++late < 8) continue;
        if (e != 0 || len != BLOCK_BYTES) {
            if (!g_stop) { fprintf(stderr, "asl_fm: the receiver gives no samples\n"); rc = 1; }
            break;
        }
        late = 0;
        double t0 = now_s();
        int open = fm_rx_block(&r, (const int16_t*)p, pcm);
        if (iio_dma_rx_release(&d, id) != 0) { rc = 1; break; }
        if (__atomic_load_n(&g_rx_mute, __ATOMIC_ACQUIRE)) { fm_rx_close(&r); open = 0; }
        if (open) { louder(pcm, db_mult(cfg.rx_audio), loud); say(out, seq++, loud); }
        load += 0.02f * ((float)(now_s() - t0) * 5000 - load);
        beat('R');
        if (n++ % 10 == 0) {
            new_levels(&r);
            status(__atomic_load_n(&g_tx_late, __ATOMIC_ACQUIRE) ? "time_limit"
                   : __atomic_load_n(&g_tx_on, __ATOMIC_ACQUIRE) ? (open ? "both" : "transmitting")
                   : open ? "receiving" : cfg.tx && access(INHIBIT, F_OK) == 0 ? "inhibited"
                   : r.sq && cfg.rx_tone > 0 ? "no_tone" : "listening", &r, load);
        }
    }
    iio_dma_close(&d);
    return rc;
}

// ---- the two processes

static int dvbt_receiver_runs(void) {
    DIR* d = opendir("/proc");
    struct dirent* e;
    int yes = 0;
    while (d && !yes && (e = readdir(d))) {
        char p[300], c[32] = "";
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        snprintf(p, sizeof(p), "/proc/%s/comm", e->d_name);
        FILE* f = fopen(p, "r");
        if (!f) continue;
        yes = fgets(c, sizeof(c), f) && !strcmp(c, "dvbt_rx_daemon\n");
        fclose(f);
    }
    if (d) closedir(d);
    return yes;
}

static int worker(int in_port, int out_port, int lock, pid_t boss) {
    // Without this the guard's death would leave a transmitter that nobody watches
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() != boss) return 1;
    int said = 0;
    while (!g_stop && (flock(lock, LOCK_EX | LOCK_NB) != 0 || dvbt_receiver_runs())) {
        if (!said++) fprintf(stderr, "asl_fm: waiting, DVB-T has the radio\n");
        (void)flock(lock, LOCK_UN);            // the DVB-T transmitter may still want it back
        status("waiting", NULL, 0);
        beat('W');
        ms(500);
    }
    if (g_stop) return 0;
    beat('S');
    if (radio_setup() != 0) { status("no_radio", NULL, 0); return 1; }
    int in = udp(in_port, 0), out = udp(out_port, 1);
    if (in < 0 || out < 0) { perror("asl_fm: port"); return 1; }
    FILE* f = fopen(PTT_OWNER, "w");
    if (f) { fprintf(f, "%d\n", (int)getppid()); fclose(f); }
    ptt(0);
    tx_levels();
    pthread_t t;
    iio_dma_set_realtime(10);                  // both threads
    if (pthread_create(&t, NULL, tx_thread, &in) != 0) return 1;
    int rc = receive(out);
    g_stop = 1;
    pthread_join(t, NULL);
    mute();
    return rc || g_fail;
}

static int guard(int in_port, int out_port) {
    int p[2], st = 0;
    pid_t parent = getppid();
    prctl(PR_SET_PDEATHSIG, SIGTERM);          // it ends with asl_node, which starts it again if it ends early
    // The lock belongs to the open file, which both processes have: the radio is free only when both are gone
    int lock = open(RADIO_LOCK, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0) { perror("asl_fm: " RADIO_LOCK); return 1; }
    if (getppid() != parent || pipe2(p, O_CLOEXEC) != 0) return 1;
    pid_t boss = getpid(), w = fork();
    if (w < 0) return 1;
    if (w == 0) {
        close(p[0]);
        g_beat = p[1];
        fcntl(g_beat, F_SETFL, O_NONBLOCK);
        _exit(worker(in_port, out_port, lock, boss));
    }
    close(p[1]);
    double alive = now_s() + 9, sent = 0, keyed = 0;                   // the setup may take a while
    const char* why = NULL;
    int told = 0, keyed_on = 0, ours = 0;       // ours: the radio was taken over. Until then DVB-T may be on the air
    for (;;) {
        char b[64];
        struct pollfd f = {.fd = p[0], .events = POLLIN};
        int n = poll(&f, 1, 100);
        double t = now_s();
        if (n > 0) {
            ssize_t k = read(p[0], b, sizeof(b));
            if (k == 0) break;                                         // it has ended
            for (ssize_t i = 0; i < k; i++) {
                if (b[i] == 'R' && t > alive) alive = t;
                if (b[i] == 'R' && alive > t + 1) alive = t;           // running: from now on within a second
                if (b[i] == 'W' || b[i] == 'S') alive = t + 9;
                if (b[i] == 'S') ours = 1;
                if (b[i] == 'K') { keyed_on = 1; keyed = sent = t; }
                if (b[i] == 'T') sent = t;
                if (b[i] == 'U') keyed_on = 0;
            }
        }
        if (g_stop && !told) { told = 1; kill(w, SIGTERM); alive = t; }
        if (t - alive > 1.5) why = told ? "it does not end" : "the receiver hangs";
        else if (keyed_on && t - sent > 1) why = "the transmitter hangs";
        else if (keyed_on && t - keyed > cfg.limit_s + 5) why = "it transmits for too long";
        if (why) { kill(w, SIGKILL); break; }
    }
    if (why && ours) mute();                   // at once; and again below, when it is certainly gone
    while (waitpid(w, &st, 0) < 0 && errno == EINTR) {}
    if (ours) { mute(); unlink(PTT_OWNER); }
    if (why) fprintf(stderr, "asl_fm: ended by its guard: %s\n", why);
    if (g_state_file) unlink(g_state_file);
    return g_stop ? 0 : WIFEXITED(st) && !why ? WEXITSTATUS(st) : 1;
}

static int read_settings(const char* path, Cfg* c) {
    char k[32], v[32];
    FILE* f = fopen(path, "r");
    if (!f) { perror(path); return -1; }
    while (fscanf(f, "%31s %31s", k, v) == 2) {
        double x = atof(v);
        if (!strcmp(k, "rx_hz")) c->rx_hz = lrint(x);
        else if (!strcmp(k, "tx_hz")) c->tx_hz = lrint(x);
        else if (!strcmp(k, "wide")) c->wide = x != 0;
        else if (!strcmp(k, "simplex")) c->simplex = x != 0;
        else if (!strcmp(k, "tx")) c->tx = x == 1;
        else if (!strcmp(k, "atten")) c->atten_db = (int)x;
        else if (!strcmp(k, "rx_port")) c->rx_port = (int)x;
        else if (!strcmp(k, "tx_port")) c->tx_port = (int)x;
        else if (!strcmp(k, "limit")) c->limit_s = (int)x;
        else if (!strcmp(k, "rx_tone")) c->rx_tone = (float)x;
        else if (!strcmp(k, "tx_tone")) c->tx_tone = (float)x;
        else if (!strcmp(k, "squelch")) c->squelch = (float)x;
        else if (!strcmp(k, "rx_gain")) c->rx_gain = (int)x;
        else if (!strcmp(k, "rx_audio")) c->rx_audio = (float)x;
        else if (!strcmp(k, "tx_audio")) c->tx_audio = (float)x;
        else if (!strcmp(k, "ppm")) c->ppm = (float)x;
    }
    fclose(f);
    // asl_node has checked them; a second look at what decides where and how strongly this transmits
    #define IN_BAND(f) (((f) >= 144010000 && (f) <= 147990000) || ((f) >= 420010000 && (f) <= 449990000))
    if (!IN_BAND(c->rx_hz) || (c->tx && !IN_BAND(c->tx_hz)) || c->atten_db < 0 || c->atten_db > 89 || c->limit_s < 10 || c->limit_s > 600 ||
        c->rx_port < 1 || c->rx_port > 2 || c->tx_port < 1 || c->tx_port > 2 || !(fabsf(c->ppm) <= 100) ||
        c->rx_gain < -1 || c->rx_gain > 73 || !(fabsf(c->rx_audio) <= 20) || !(fabsf(c->tx_audio) <= 20)) {
        fprintf(stderr, "asl_fm: wrong settings in %s\n", path);
        return -1;
    }
    return 0;
}

int main(int argc, char** argv) {
    int in_port = 15647, out_port = 15646, o;
    const char* conf = NULL;
    while ((o = getopt(argc, argv, "c:s:i:o:")) != -1) {
        if (o == 'c') conf = optarg;
        else if (o == 's') g_state_file = optarg;
        else if (o == 'i') in_port = atoi(optarg);
        else if (o == 'o') out_port = atoi(optarg);
        else return 2;
    }
    if (!conf || read_settings(conf, &cfg) != 0) return 2;
    g_conf = conf;
    struct sigaction sa = {.sa_handler = on_stop};
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    return guard(in_port, out_port);
}
