// FM and AM ATV reception (g_rx_standard 2 and 3), part of dvbt_rx_daemon.c: settings, status and the FPGA registers. dvbt_rxfm_run.h
// has the reception itself.
//
// The FPGA front end (fpga/dvbt/rtl/fmatv_rx_axi.v) puts packed words on the receive DMA: composite video and the 48 kHz
// sound. Two threads take them and decode (dvbt_fmrx.h). The pictures go through a short queue to the MPEG-2 coder of a
// third (dvbt_m2v.h), the sound to an ffmpeg that makes MP2 of it, and dvbt_fmts.h makes a transport stream of both, as of a
// DVB signal: /stream.ts and the other outputs do not differ.
#ifndef DVBT_RXFM_H
#define DVBT_RXFM_H

// Included after g_rf_port, sysfs and parse helpers are declared
#define FMRX_BASE      0x43C50000U
#define FMRX_MAGIC     0x464D5456U
#define FMRX_REG_CTRL  (0x00 / 4)      // [0] on, [1] inverted, [2] RX2, [6] AM, [7] PAL filter of AM: these two change while it is off
#define FMRX_REG_MAGIC (0x04 / 4)
#define FMRX_REG_VERSION (0x08 / 4)
#define FMRX_VERSION_AM 0x00010002U     // from here on it receives AM
#define FMRX_REG_NCO   (0x0C / 4)
#define FMRX_REG_WORDS (0x14 / 4)
#define RXFM_FS        30720000L
#define RXAM_FS        15360000L
#define RXAM_LO_HZ     2750000LL        // the radio is tuned this far above the picture carrier
#define RXFM_DMA_BLK   (512U * 1024U)       // 8.5 ms
#define RXFM_DMA_BLKS  16
#define RXFM_Q         6                    // pictures that may wait for the coder
#define RXFM_KBPS      8000
#define RXFM_WIDTH     480                  // automatic: the 4.2 MHz of NTSC fill about 440; 720 is too much for a Zynq 7020

typedef struct {
    int    line_std;        // -1 find out, 0 NTSC, 1 PAL
    double sound_mhz;       // 0 = none
    double sound_dev_khz;
    int    inverted;
    int    width;           // 0 = as wide as the processor can do
} RxFmSet;
#define RXFM_DEFAULT { -1, 6.5, 50.0, 0, 0 }
#define RXAM_DEFAULT { 0, 4.5, 25.0, 1, 0 }     // sync is the strongest: inverted. The sound follows the line standard

typedef struct {
    int    active, line_locked, locked, pal, colour, width, height, clock_ok, sound, paused;
    double cfo_hz, dev_mhz, snr_db, dec_cpu, enc_cpu;
    unsigned long long pictures, left_out, losses, lost_words;
} RxFmSnap;

static volatile uint32_t* g_rxfm_regs = NULL;   // NULL: no front end in this bitstream
static int                g_rxfm_am = 0;        // it receives AM too
static RxFmSet            g_rxfm_set = RXFM_DEFAULT;
static RxFmSet            g_rxam_set = RXAM_DEFAULT;
static volatile unsigned  g_rxfm_seq = 0;       // another setting
static RxFmSnap           g_rxfm_snap;          // with g_rxfm_mtx
static pthread_mutex_t    g_rxfm_mtx = PTHREAD_MUTEX_INITIALIZER;

// Nothing answers at FMRX_BASE in a bitstream without the front end, and reading there would end this program. The receive
// core does not tell, the transmit core does: its CAP_VER bit 9 is set in the bitstreams with both ATV cores. Bit 11 of
// the receive core (rx_cap) comes first: bitstreams that have it have the transmit core too.
#define FMRX_TX_BASE 0x43C40000U
static int rxfm_present(int mem_fd, uint32_t rx_cap) {
    if (!(rx_cap & 0x800U)) return 0;
    void* p = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, mem_fd, FMRX_TX_BASE);
    if (p == MAP_FAILED) return 0;
    const volatile uint32_t* t = (const volatile uint32_t*)p;
    const int fm = t[0x04 / 4] == 0x44565458U && (t[0x24 / 4] & 0x200U);     // "DVTX"
    munmap(p, 0x1000);
    return fm;
}
static void rxfm_open(int mem_fd, uint32_t rx_cap) {
    if (!rxfm_present(mem_fd, rx_cap)) return;
    void* p = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, FMRX_BASE);
    if (p == MAP_FAILED) return;
    volatile uint32_t* r = (volatile uint32_t*)p;
    if (r[FMRX_REG_MAGIC] != FMRX_MAGIC) { munmap(p, 0x1000); return; }
    r[FMRX_REG_CTRL] = 0;               // a daemon that was killed may have left it on: DVB needs it transparent
    g_rxfm_regs = r;
    g_rxfm_am = r[FMRX_REG_VERSION] >= FMRX_VERSION_AM;
    fprintf(stderr, "[fm] FM%s ATV receive front end at 0x%08X\n", g_rxfm_am ? " and AM" : "", FMRX_BASE);
}
static void rxfm_front(const RxFmSet* s, int on, int am) {
    if (!g_rxfm_regs) return;
    g_rxfm_regs[FMRX_REG_CTRL] = 0;
    if (!on) return;
    g_rxfm_regs[FMRX_REG_NCO] = (uint32_t)llround((s->sound_mhz > 0 ? s->sound_mhz : 6.5) * 1e6 / (double)(am ? RXAM_FS : RXFM_FS) * 4294967296.0);
    const uint32_t c = (s->inverted ? 2U : 0U) | (g_rf_port == 2 ? 4U : 0U) | (am ? 0x40U : 0U) | (am && s->line_std == 1 ? 0x80U : 0U);
    if (am) g_rxfm_regs[FMRX_REG_CTRL] = c;
    g_rxfm_regs[FMRX_REG_CTRL] = c | 1U;
}

// ---- settings: the names of the transmitter (/api/tx/standard) ----------------------------------------
static int rxfm_num(const char* b, const char* key, double* v) {
    char k[40];
    snprintf(k, sizeof(k), "\"%s\"", key);
    const char* p = strstr(b, k);
    if (!p || !(p = strchr(p + strlen(k), ':'))) return -1;
    char* e = NULL;
    *v = strtod(p + 1, &e);
    return e == p + 1 ? -1 : 0;
}
static int rxfm_str(const char* b, const char* key, char* out, size_t n) {
    char k[40];
    snprintf(k, sizeof(k), "\"%s\"", key);
    const char* p = strstr(b, k);
    if (!p || !(p = strchr(p + strlen(k), ':'))) return -1;
    p++;
    p += strspn(p, " \t\r\n");
    if (*p++ != '"') return -1;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < n) out[i++] = *p++;
    out[i] = '\0';
    return 0;
}
// Returns NULL, or what is wrong. *s keeps what the request does not name
static const char* rxfm_parse(const char* b, RxFmSet* s) {
    static const double snd[] = { 0.0, 4.5, 5.5, 6.0, 6.5, 7.02, 7.2 };
    char v[16]; double d;
    if (rxfm_str(b, "fm_line_standard", v, sizeof(v)) == 0) {
        if (!strcasecmp(v, "auto")) s->line_std = -1;
        else if (!strcasecmp(v, "ntsc")) s->line_std = 0;
        else if (!strcasecmp(v, "pal")) s->line_std = 1;
        else return "fm_line_standard must be auto, ntsc or pal.";
    }
    if (rxfm_num(b, "fm_sound_mhz", &d) == 0) {
        int ok = 0;
        for (size_t i = 0; i < sizeof(snd) / sizeof(snd[0]); ++i) if (fabs(d - snd[i]) < 0.001) { s->sound_mhz = snd[i]; ok = 1; }
        if (!ok) return "fm_sound_mhz must be 0 (no sound), 4.5, 5.5, 6, 6.5, 7.02 or 7.2.";
    }
    if (rxfm_num(b, "fm_sound_deviation_khz", &d) == 0) {
        if (!(d >= 10 && d <= 100)) return "fm_sound_deviation_khz must be 10 to 100.";
        s->sound_dev_khz = d;
    }
    if (rxfm_str(b, "fm_polarity", v, sizeof(v)) == 0) {
        if (!strcasecmp(v, "normal")) s->inverted = 0;
        else if (!strcasecmp(v, "inverted")) s->inverted = 1;
        else return "fm_polarity must be normal or inverted.";
    }
    if (rxfm_num(b, "fm_picture_width", &d) == 0) {
        if (d != 0 && d != 352 && d != 480 && d != 720) return "fm_picture_width must be 0 (automatic), 352, 480 or 720.";
        s->width = (int)d;
    }
    return NULL;
}
static void rxam_line(RxFmSet* s, int pal, int sound) {
    *s = (RxFmSet){ pal, !sound ? 0.0 : pal ? 5.5 : 4.5, pal ? 50.0 : 25.0, 1, s->width };
}
// AM ATV, the same way. NTSC or PAL has to be known: the sound carrier and the filters depend on it
static const char* rxam_parse(const char* b, RxFmSet* s) {
    char v[16]; double d;
    int pal = s->line_std == 1, sound = s->sound_mhz > 0;
    if (rxfm_str(b, "am_line_standard", v, sizeof(v)) == 0) {
        if (!strcasecmp(v, "ntsc")) pal = 0;
        else if (!strcasecmp(v, "pal")) pal = 1;
        else return "am_line_standard must be ntsc or pal.";
    }
    const char* p = strstr(b, "\"am_sound\"");
    if (p && (p = strchr(p + 10, ':'))) {
        p++;
        p += strspn(p, " \t\r\n");
        if (!strncmp(p, "true", 4)) sound = 1;
        else if (!strncmp(p, "false", 5)) sound = 0;
        else return "am_sound must be true or false.";
    }
    if (rxfm_num(b, "am_picture_width", &d) == 0) {
        if (d != 0 && d != 352 && d != 480 && d != 720) return "am_picture_width must be 0 (automatic), 352, 480 or 720.";
        s->width = (int)d;
    }
    rxam_line(s, pal, sound);
    return NULL;
}
static int rxfm_same(const RxFmSet* a, const RxFmSet* b) {
    return a->line_std == b->line_std && a->sound_mhz == b->sound_mhz && a->sound_dev_khz == b->sound_dev_khz &&
           a->inverted == b->inverted && a->width == b->width;
}
static const char* rxfm_std_str(int s) { return s < 0 ? "auto" : s ? "pal" : "ntsc"; }
// ,"fm":{..},"am":{..}: each with what is received only while it is the one selected
static void rxfm_json(char* out, size_t sz) {
    const int std = g_rx_standard;
    RxFmSnap s, none;
    memset(&none, 0, sizeof(none));
    pthread_mutex_lock(&g_rxfm_mtx);
    const RxFmSnap now = g_rxfm_snap;
    pthread_mutex_unlock(&g_rxfm_mtx);
    const RxFmSet c = g_rxfm_set, a = g_rxam_set;
    const char* note = now.active && !now.clock_ok ? "The transmitter is on the air at another sample clock: reception has to wait" :
                       now.active && now.paused ? "Reception pauses while this board transmits" : "";
#define TF(x) ((x) ? "true" : "false")
    s = std == 2 ? now : none;
    int n = snprintf(out, sz,
             ",\"fm\":{\"supported\":%s,\"line_standard\":\"%s\",\"sound_mhz\":%.4g,\"sound_deviation_khz\":%.4g,\"polarity\":\"%s\","
             "\"picture_width\":%d,\"active\":%s,\"line_locked\":%s,\"locked\":%s,\"received_standard\":\"%s\",\"colour\":%s,"
             "\"width\":%d,\"height\":%d,\"cfo_hz\":%.0f,\"deviation_mhz\":%.2f,\"snr_db\":%.1f,\"pictures\":%llu,"
             "\"pictures_left_out\":%llu,\"losses\":%llu,\"lost_words\":%llu,\"decoder_cpu_pct\":%.0f,\"encoder_cpu_pct\":%.0f,"
             "\"note\":\"%s\"}",
             TF(g_rxfm_regs), rxfm_std_str(c.line_std), c.sound_mhz, c.sound_dev_khz, c.inverted ? "inverted" : "normal", c.width,
             TF(s.active), TF(s.line_locked), TF(s.locked), s.locked ? rxfm_std_str(s.pal) : "", TF(s.locked && s.colour),
             s.locked ? s.width : 0, s.locked ? s.height : 0, s.cfo_hz, s.dev_mhz, s.locked ? s.snr_db : -99.0, s.pictures, s.left_out,
             s.losses, s.lost_words, s.dec_cpu, s.enc_cpu, std == 2 ? note : "");
    if (n < 0 || (size_t)n >= sz) return;
    s = std == 3 ? now : none;
    snprintf(out + n, sz - (size_t)n,
             ",\"am\":{\"supported\":%s,\"line_standard\":\"%s\",\"sound\":%s,\"sound_mhz\":%.3g,\"picture_width\":%d,\"active\":%s,"
             "\"line_locked\":%s,\"locked\":%s,\"received_standard\":\"%s\",\"colour\":%s,\"width\":%d,\"height\":%d,\"snr_db\":%.1f,"
             "\"pictures\":%llu,\"pictures_left_out\":%llu,\"losses\":%llu,\"lost_words\":%llu,\"decoder_cpu_pct\":%.0f,\"encoder_cpu_pct\":%.0f,\"note\":\"%s\"}",
             TF(g_rxfm_am), rxfm_std_str(a.line_std), TF(a.sound_mhz > 0), a.line_std == 1 ? 5.5 : 4.5, a.width, TF(s.active),
             TF(s.line_locked), TF(s.locked), s.locked ? rxfm_std_str(s.pal) : "", TF(s.locked && s.colour), s.locked ? s.width : 0,
             s.locked ? s.height : 0, s.locked ? s.snr_db : -99.0, s.pictures, s.left_out, s.losses, s.lost_words, s.dec_cpu, s.enc_cpu,
             std == 3 ? note : "");
#undef TF
}
#endif
