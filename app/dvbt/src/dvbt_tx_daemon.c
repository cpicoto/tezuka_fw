// ============================================================================
// LibreSDR Standalone Onboard FPGA DVB-T 2K QPSK TX Daemon & Web Panel (:8089)
// ============================================================================
// Runs 100% onboard the LibreSDR ARM Cortex-A9 (<1.5% CPU!) driving our FPGA
// rtl/dvbt_tx_axi.v core at 0x43C40000 (MAGIC="DVTX") via standard local
// `iio_writedev cf-ad9361-dds-core-lpc voltage0 voltage1` (axi_ad9361_dac_dma):
//   - Input sources (ZERO PC SDR software / ZERO GNU Radio needed!):
//       1. Standalone SD-card MPEG-TS file loop (/boot/dvbt/test_pattern.ts)
//       2. Live UDP MPEG-TS ingest (udp://<sdr-ip>:5000) w/ Auto-Key VOX
//       3. Live TCP MPEG-TS ingest (tcp://<sdr-ip>:5000) w/ Auto-Key VOX
//   - Automatic null-packet (PID 0x1FFF) stuffing paced cleanly by FPGA DAC DMA
//   - Never touches shared AD9363A sampling_frequency (keeps 6.857143 MSPS
//     locked for simultaneous full-duplex 1255 MHz RX!)
//   - Strict RF safety: always mutes AD9363A (-89 dB + TX_LO powerdown=1) on
//     startup, stop, inhibit, VOX timeout, or SIGINT/SIGTERM!
//
// Cross-compile for LibreSDR:
//   arm-linux-gnueabihf-gcc -O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard
//       -static -Wall -Wextra -Werror sw/dvbt_tx_daemon.c -lm -lpthread -o sw/dvbt_tx_daemon_arm
// ============================================================================

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dvbt_tx_fec.h"
#include "dvbt_auth.h"
#include "dvbt_devname.h"
#include "dvbt_clock.h"
#include "dvbt_narrow.h"
#include "dvbt_stream_key.h"
#include "iio_dma.h"
#include "dvbt_perf.h"
#include "dvbt_mux.h"
#include "dvbt_aux.h"
#include "dvbt_tx_wd.h"
#include "dvbt_pts_probe.h"
#include "dvbt_feed.h"
#include "dvbt_codec.h"
#include "dvbt_rtmp_front.h"
#include "dvbt2_mod.h"
#include "dvbt_fm.h"

// Repeater multiplexer (mux mode): source 0 = the main input (RTMP / UDP :5000 / TCP :5000 / WS, via the
// ring below), sources 1..3 = extra programs over UDP (e.g. the repeater PC's spectrum + IAX feed).
static Mux g_mux;
// Video codec (H.264 / HEVC pass-through, dvbt_codec.h): of the stream as transmitted, read from the PAT /
// PMT of every packet handed to the modulator; and the codec the RTMP remuxer's bitstream filters are for.
static CodecSniff g_tx_codec;
static int g_rtmp_codec = VC_H264;               // atomic; follows the publisher (rtmp_remux_thread)
#define MUX_CFG_FILE "/boot/dvbt/mux.json"

static volatile sig_atomic_t g_stop = 0;
static volatile int g_radio_fm = 0;   // disarmed for the FM radio of the AllStar node, not for an external SDR program
static volatile sig_atomic_t g_emer_inhibit = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }
static void on_sigusr1(int sig) { (void)sig; g_emer_inhibit = 1; }

static uint16_t iq_gain_db_to_q12(double db) {
    if (db < -12.0) db = -12.0;
    if (db > 20.0)  db = 20.0;
    double lin = 4096.0 * pow(10.0, db / 20.0);
    if (lin < 1024.0)  lin = 1024.0;
    if (lin > 40960.0) lin = 40960.0;
    return (uint16_t)(lin + 0.5);
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// ============================================================================
// AD9361 Local Sysfs RF Control (/sys/bus/iio/devices/iio:device0)
// ============================================================================
#define AD9361_SYSFS "/sys/bus/iio/devices/iio:device0"

static int sysfs_read_str(const char* attr, char* out, size_t len) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", AD9361_SYSFS, attr);
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(out, (int)len, f)) { fclose(f); return -1; }
    fclose(f);
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    return 0;
}

static int sysfs_write_str(const char* attr, const char* val) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", AD9361_SYSFS, attr);
    FILE* f = fopen(path, "w");
    if (!f) return -1;
    int rc = (fputs(val, f) == EOF) ? -1 : 0;
    if (fclose(f) != 0) rc = -1;
    return rc;
}

static int sysfs_read_ll(const char* attr, long long* out) {
    char b[64];
    if (sysfs_read_str(attr, b, sizeof(b)) != 0) return -1;
    char* end = NULL;
    long long v = strtoll(b, &end, 10);
    if (end == b) return -1;
    *out = v;
    return 0;
}

static int iio_dev_read_ll(const char* dev_name, const char* attr, long long* out) {
    int idx = iio_dma_find_device(dev_name);
    if (idx < 0) return -1;
    char p[160], b[64];
    snprintf(p, sizeof(p), "/sys/bus/iio/devices/iio:device%d/%s", idx, attr);
    if (iio_dma_read_sysfs(p, b, sizeof(b)) != 0) return -1;
    char* end = NULL;
    long long v = strtoll(b, &end, 10);
    if (end == b) return -1;
    *out = v;
    return 0;
}

static void iio_dev_set_rate(const char* dev_name, const char* attr, long rate_hz) {
    int idx = iio_dma_find_device(dev_name);
    if (idx < 0) return;
    char p[160], v[32];
    snprintf(p, sizeof(p), "/sys/bus/iio/devices/iio:device%d/%s", idx, attr);
    snprintf(v, sizeof(v), "%ld", rate_hz);
    (void)iio_dma_write_sysfs(p, v);
}

// ============================================================================
// FPGA TX AXI4-Lite Control/Telemetry (/dev/mem, 0x43C40000, MAGIC="DVTX")
// ============================================================================
#define TX_REG_CTRL       (0x00 / 4)
#define TX_REG_MAGIC      (0x04 / 4)
#define TX_REG_STATUS     (0x08 / 4)
#define TX_REG_SYM_COUNT  (0x0C / 4)
#define TX_REG_UNDERRUNS  (0x10 / 4)
#define TX_REG_TX_GAIN    (0x14 / 4)
#define TX_REG_FFT_CFG    (0x18 / 4)
#define TX_REG_CLIP_COUNT (0x1C / 4)
#define TX_REG_ERR_COUNT  (0x20 / 4)
#define TX_REG_CAP_VER    (0x24 / 4)
#define TX_REG_PTT        (0x28 / 4)
#define DVBT_TX_MAGIC     0x44565458U // "DVTX"

typedef struct {
    int fd;
    volatile uint32_t* regs;
    uint32_t base;
    uint32_t cap_ver; // 0 on v3, 0x00040007 on v4, 0x0005000F on v5 (16-QAM/64-QAM)
    int chan_sel_ok;  // bitstream has CTRL[12] (TX1/TX2 channel select): read-back probe
    volatile uint32_t* fm;  // FM ATV transmitter (dvbt_fmtx.h), NULL when the bitstream has none
} TxFpga;

// FM ATV: CAP_VER bit 9 says that its registers exist. Nothing answers at that address in other
// bitstreams, and reading there would end this program.
#define FMTX_BASE 0x43C60000U
static int tx_fpga_has_fm(const TxFpga* f) { return (f && f->regs && f->fm) ? 1 : 0; }
static int tx_fpga_has_am(const TxFpga* f) { return tx_fpga_has_fm(f) && f->fm[FMTX_REG_VERSION / 4] >= FMTX_VERSION_AM; }

static int tx_fpga_has_v5(const TxFpga* f) {
    return (f && f->regs && (((f->cap_ver >> 16) >= 5U) || ((f->cap_ver & 8U) != 0U))) ? 1 : 0;
}

// DVB-T2 symbol mode (fpga/dvbt/docs/t2_symbol_mode.md): CTRL[14], announced by CAP_VER bit 6
static int tx_fpga_has_t2(const TxFpga* f) { return (f && f->regs && (f->cap_ver & 0x40U)) ? 1 : 0; }
// CAP_VER bit 7: CIC interpolator for the narrow channels, 62.5 to 667 kHz (dvbt_narrow.h)
static int g_tx_narrow = 0;
static int g_tx_cic_low = 0;   // CAP_VER bit 8: 667 kHz, and 1 MHz on the clock of 6 MHz
static int tx_fpga_has_narrow(const TxFpga* f) { return (f && f->regs && (f->cap_ver & 0x80U)) ? 1 : 0; }

// Amplifier keying (fpga/dvbt/docs/amp_ptt.md): CAP_VER bit 10, a pin of the PlutoSky R2. The amplifier is on before
// there is RF and goes off after it. The FPGA lets go 0.5 s after the last write, and only ptt_arm() gets it back.
#define PTT_TAIL_MS 20
static volatile uint32_t* g_ptt_reg = NULL;      // NULL = this board or bitstream has none
static volatile int g_ptt_use = 0;               // setting, off by default
static volatile int g_ptt_lead_ms = 100;         // setting: from PTT to RF
static volatile int g_ptt_wait = 0;              // the amplifier is not ready: rf_tx_set_atten stays at -89 dB
static int  ptt_used(void)  { return g_ptt_use && g_ptt_reg; }
static int  ptt_is_on(void) { volatile uint32_t* r = g_ptt_reg; return r && (*r & 1U); }
static double g_ptt_t = 0.0;                     // last write that keeps it on, modulator thread only
static void ptt_arm(void)   { volatile uint32_t* r = g_ptt_reg; if (r) { *r = 3U; g_ptt_t = now_sec(); } }
static void ptt_keep(void) {                     // from the transmit loop, every 50 ms; the FPGA ignores it when it is off
    volatile uint32_t* r = g_ptt_reg;
    if (!r || !g_ptt_use) return;
    double t = now_sec();
    if (t - g_ptt_t < 0.05) return;
    *r = 1U;
    g_ptt_t = t;
}
static void ptt_off_now(void) { volatile uint32_t* r = g_ptt_reg; if (r) *r = 0U; }
static void ptt_off_after_rf(void) {             // the RF is off already
    if (!ptt_is_on()) return;
    struct timespec ts = {0, PTT_TAIL_MS * 1000000L};
    nanosleep(&ts, NULL);
    ptt_off_now();
}

// Transmission standard and the DVB-T2 settings (POST /api/tx/start, saved in the RF prefs).
// In T2 the bandwidth and the guard interval are the DVB-T settings; modulation and code
// rate have their own, since the sets differ. One PLP, 2K, 16200-bit FEC frames (dvbt2_mod.h).
static volatile int g_tx_standard = 0;    // 0 = DVB-T, 1 = DVB-T2, 2 = FM ATV, 3 = AM ATV
static const char* tx_std_str(int s) { return s == 1 ? "dvbt2" : s == 2 ? "fmatv" : s == 3 ? "amatv" : "dvbt"; }
static FmSet g_fm = FM_SET_DEFAULT;       // FM ATV settings (dvbt_fm.h), under g_tx.lock
static AmSet g_am = AM_SET_DEFAULT;       // AM ATV settings, likewise
static int g_tx_fm_live = 0;              // latched at key-up, as g_tx_port_live: 1 = FM ATV, 2 = AM ATV
#define FM_TS_BPS 5000000                 // no modulation sets the rate: what the inputs are run at
static struct { int w, h, too_big; unsigned long long pics, repeat, skip; } g_fm_st;   // under g_tx.lock
// The FM signal is constant and nearly full scale, DVB-T is noise at 6000 LSB RMS with the default IQ gain (+9.42 dB).
// The attenuator takes the difference, so a setting of attenuation and IQ gain gives the same mean power in both.
#define FM_ABOVE_DVBT_DB 13.8
#define FM_ABOVE_AM_DB   3.3     // the sync tip of AM ATV: that is its peak power, and the power it is given by
static volatile double g_fm_att_off = -FM_ABOVE_DVBT_DB;
static void fm_att_from_gain(double iq_gain_db) { g_fm_att_off = iq_gain_db - 9.4 - FM_ABOVE_DVBT_DB; }
static volatile int g_t2_mod = 1;         // 0 QPSK, 1 16-QAM, 2 64-QAM, 3 256-QAM
static volatile int g_t2_cod = 2;         // 0..7 = 1/2, 3/5, 2/3, 3/4, 4/5, 5/6, 1/3, 2/5; the last two make it a T2-Lite signal
static volatile int g_t2_ti = 0;          // 1 = time interleaving over the T2 frame
static volatile int g_t2_pp = 0;          // pilot pattern 1..7, 0 = by guard interval
static volatile int g_t2_frame_ms = 64;   // T2 frame duration aimed at
static int g_tx_t2_live = 0;              // latched at key-up, as g_tx_port_live

static const char* t2_mod_str(int m) { static const char* n[4] = {"QPSK", "16QAM", "64QAM", "256QAM"}; return n[m & 3]; }
static const char* t2_cod_str(int c) { static const char* n[8] = {"1/2", "3/5", "2/3", "3/4", "4/5", "5/6", "1/3", "2/5"}; return n[c & 7]; }
static int t2_parse_mod(const char* s) {
    if (!strcasecmp(s, "QPSK")) return 0;
    if (!strcasecmp(s, "16QAM") || !strcasecmp(s, "16-QAM")) return 1;
    if (!strcasecmp(s, "64QAM") || !strcasecmp(s, "64-QAM")) return 2;
    if (!strcasecmp(s, "256QAM") || !strcasecmp(s, "256-QAM")) return 3;
    return -1;
}
static int t2_parse_cod(const char* s) {
    for (int c = 0; c < 8; ++c) if (!strcmp(s, t2_cod_str(c))) return c;
    return -1;
}

// The T2 configuration for the current settings at bandwidth `bw_mhz` and guard interval `gi`.
// Building one costs a frame layout, and the rate is asked for on every status poll: the last
// answer is kept. Returns 0, or the error of dvbt2_mod_default_cfg.
static int t2_cfg_for(double bw_mhz, int gi, dvbt2_cfg_t* out) {
    static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    static dvbt2_cfg_t last;
    static double last_bw = 0.0;
    static int last_key = -1, last_rc = -1;
    int key = (g_t2_mod & 3) | ((g_t2_cod & 7) << 2) | ((g_t2_pp & 7) << 5) | ((gi & 3) << 8) | ((g_t2_frame_ms & 0x3FF) << 10) | ((g_t2_ti & 1) << 20);
    pthread_mutex_lock(&mtx);
    if (key != last_key || bw_mhz != last_bw) {
        last_rc = dvbt2_mod_default_cfg(&last, g_t2_mod, g_t2_cod, gi & 3, g_t2_pp, bw_mhz, (double)g_t2_frame_ms);
        if (last_rc == 0) dvbt2_mod_set_ti(&last, g_t2_ti);
        last_key = key;
        last_bw = bw_mhz;
    }
    int rc = last_rc;
    if (out) *out = last;
    pthread_mutex_unlock(&mtx);
    return rc;
}

static int tx_fpga_has_hw_fec(const TxFpga* f) {
    // v6 and bit 4: a v5 image never has the HW TX FEC (bit 5 is the 1x full-rate flag)
    return (f && f->regs && ((f->cap_ver >> 16) >= 6U) && ((f->cap_ver & 16U) != 0U)) ? 1 : 0;
}

// RF output port: 1 = TX1 (default), 2 = TX2 (needs chan_sel_ok). Takes effect at key-up.
static volatile int g_tx_rf_port = 1;
static int tx_rf_port_active(const TxFpga* f) { return (g_tx_rf_port == 2 && f && f->chan_sel_ok) ? 2 : 1; }
// Port latched at key-up: the FPGA CTRL[12], the DMA channel pair and the
// attenuation all follow this one value, so a mid-air request cannot split them.
static int g_tx_port_live = 1;

// Reference clock (LibreSDR vctcxo_lock IP at 0x43C00000, driven by Tezuka's gpsdo_boot.sh):
// read-only view for /api/tx/status. 0x08 live DAC setpoint, 0x0C [1:0] source select
// (0 = 10 MHz, 1/2 = PPS, 3 = none), 0x10 [0] locked, [1] reference present.
#define VCXO_BASE 0x43C00000U
#define VCXO_DT_NODE "/sys/firmware/devicetree/base/amba_pl@0/vcxoctrl@43c00000"
static volatile uint32_t* g_vcxo = NULL;

static void vcxo_open(void) {
    if (access(VCXO_DT_NODE, F_OK) != 0) return;      // not a board with the IP (e.g. Pluto+)
    int fd = open("/dev/mem", O_RDONLY | O_SYNC);
    if (fd < 0) return;
    void* p = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, fd, VCXO_BASE);
    close(fd);
    if (p != MAP_FAILED) g_vcxo = (volatile uint32_t*)p;
}

static void vcxo_status_json(char* out, size_t sz) {
    if (!g_vcxo) { snprintf(out, sz, "{\"hw\":false}"); return; }
    uint32_t sel = g_vcxo[0x0C / 4] & 3U, st = g_vcxo[0x10 / 4], dac = g_vcxo[0x08 / 4] & 0xFFFFU;
    const char* src = (sel == 0U) ? "10mhz" : (sel == 3U) ? "none" : "pps";
    snprintf(out, sz, "{\"hw\":true,\"source\":\"%s\",\"ref_present\":%s,\"locked\":%s,\"dac\":%u}",
             src, (st & 2U) ? "true" : "false", (st & 1U) ? "true" : "false", (unsigned)dac);
}

static int tx_fpga_open(TxFpga* f, uint32_t base) {
    memset(f, 0, sizeof(*f));
    f->fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (f->fd < 0) { perror("[tx_fpga] open /dev/mem"); return -1; }
    void* p = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, base);
    if (p == MAP_FAILED) { perror("[tx_fpga] mmap"); close(f->fd); f->fd = -1; return -1; }
    f->regs = (volatile uint32_t*)p;
    f->base = base;
    uint32_t magic = f->regs[TX_REG_MAGIC];
    if (magic != DVBT_TX_MAGIC) {
        fprintf(stderr, "[tx_fpga] Expected MAGIC 0x%08X at 0x%08X, got 0x%08X\n",
                DVBT_TX_MAGIC, base, magic);
        munmap((void*)f->regs, 0x1000);
        close(f->fd);
        f->regs = NULL; f->fd = -1;
        return -1;
    }
    f->cap_ver = f->regs[TX_REG_CAP_VER];
    // Channel-select probe (enable=0: bypass is unaffected by CTRL[12]; v5 mod_sel uses CTRL[11:10])
    f->regs[TX_REG_CTRL] = 1U << 12;
    f->chan_sel_ok = ((f->regs[TX_REG_CTRL] >> 12) & 1U) ? 1 : 0;
    f->regs[TX_REG_CTRL] = 0U; // Boot safe in bypass/off
    f->regs[TX_REG_TX_GAIN] = 12128U; // 2.961x Q12 -> 6000 LSB RMS (-14.7 dBFS, exact match to sw/dvbt_tx.py)
    const char* ver_tag = tx_fpga_has_hw_fec(f) ? " v6 (QPSK/16/64-QAM + HW TX FEC)" :
                          tx_fpga_has_v5(f) ? " v5 (QPSK/16-QAM/64-QAM)" :
                          ((f->cap_ver != 0U) ? " v4" : " v3");
    if (f->cap_ver & 0x200U) {
        void* q = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, FMTX_BASE);
        if (q != MAP_FAILED) {
            f->fm = (volatile uint32_t*)q;
            if (f->fm[FMTX_REG_MAGIC / 4] == FMTX_MAGIC) {
                f->fm[FMTX_REG_CTRL / 4] = 0U;
                fprintf(stderr, "[tx_fpga] FM ATV transmitter found, version 0x%08X\n", f->fm[FMTX_REG_VERSION / 4]);
            } else {
                munmap(q, 0x1000);
                f->fm = NULL;
            }
        }
    }
    g_ptt_reg = (f->cap_ver & 0x400U) ? &f->regs[TX_REG_PTT] : NULL;
    ptt_off_now();
    g_tx_narrow = tx_fpga_has_narrow(f);
    g_tx_cic_low = (g_tx_narrow && (f->cap_ver & 0x100U)) ? 1 : 0;
    fprintf(stderr, "[tx_fpga] Found DVB-T TX core at 0x%08X (MAGIC=DVTX, cap=0x%08X%s%s%s)\n",
            base, f->cap_ver, ver_tag, f->chan_sel_ok ? ", TX1/TX2 select" : "", g_tx_narrow ? ", narrow channels" : "");
    return 0;
}

static void tx_fpga_enable(TxFpga* f, int gi_sel, int interp3, uint32_t cic_bits, int fec_code, int mod_code, uint16_t gain_q12, int hw_fec_en) {
    if (!f->regs) return;
    f->regs[TX_REG_TX_GAIN] = gain_q12;
    // On v4+ bitstream (cap_ver bit 0 = RC windowing), enable 16-sample raised-cosine edge window (CTRL[9:8]=2)
    uint32_t win_sel  = (f->cap_ver & 1U) ? 2U : 0U;
    // On v5+ bitstream (cap_ver bit 3 = QAM16/64), set CTRL[11:10] = mod_sel (0=QPSK, 1=16QAM, 2=64QAM)
    uint32_t mod_bits = tx_fpga_has_v5(f) ? ((uint32_t)(mod_code & 3) << 10) : 0U;
    uint32_t port_bit = (uint32_t)(g_tx_port_live == 2 && f->chan_sel_ok) << 12;
    uint32_t sym_bit  = (uint32_t)(g_tx_t2_live && tx_fpga_has_t2(f)) << 14;   // T2 symbol mode, overrides the two below
    uint32_t fec_bit  = (uint32_t)(hw_fec_en && !sym_bit && tx_fpga_has_hw_fec(f)) << 13;
    // Narrow channels: CTRL[27:17], the CIC interpolator behind the 3x FIR (CAP_VER bit 7)
    uint32_t ctrl = (tx_fpga_has_narrow(f) ? cic_bits : 0U) | sym_bit | fec_bit | port_bit | mod_bits |
                    (win_sel << 8) |
                    ((uint32_t)(fec_code & 7) << 5) |
                    ((uint32_t)(interp3 ? 1 : 0) << 4) |
                    ((uint32_t)(gi_sel & 3) << 1) | 1U;
    // Cleanly reset both dvbt_tx_core AND xfft_dvbt_tx_2k before starting!
    f->regs[TX_REG_CTRL] = ctrl | 8U;
    struct timespec ts = {0, 2000000L}; // 2 ms
    nanosleep(&ts, NULL);
    f->regs[TX_REG_CTRL] = ctrl;
}

// FM and AM ATV: the DVB-T core passes on what the FM core makes. Returns when that takes records: the DMA must start later.
static int tx_fpga_enable_fm(TxFpga* f, const FmSet* s, const AmSet* a) {      // a: AM ATV
    if (!tx_fpga_has_fm(f)) return -1;
    FmtxParams p;
    if (a) fmtx_params_am(&p, a->pal, a->dsb, a->sound ? am_sound_mhz(a->pal) * 1e6 : 0.0, am_sound_dev_khz(a->pal) * 1e3, AM_PEAK, AM_SOUND_LEVEL);
    else fmtx_params(&p, s->pal, s->emphasis, s->inverted, s->dev_mhz * 1e6, s->sound_mhz * 1e6, s->sound_dev_khz * 1e3, FM_SOUND_LEVEL);
    f->regs[TX_REG_CTRL] = 0U;
    f->fm[FMTX_REG_CTRL / 4] = 0U;
    f->fm[FMTX_REG_VGAIN / 4] = (uint32_t)p.vgain;
    f->fm[FMTX_REG_CENTER / 4] = p.center;
    f->fm[FMTX_REG_SINC / 4] = p.sinc;
    f->fm[FMTX_REG_AGAIN / 4] = (uint32_t)p.again;
    f->fm[FMTX_REG_SLEVEL / 4] = (uint32_t)p.slevel;
    const uint32_t c = (p.pal ? FMTX_CTRL_PAL : 0U) | (p.emphasis ? FMTX_CTRL_EMPH : 0U) | (p.am ? FMTX_CTRL_AM : 0U) | (p.dsb ? FMTX_CTRL_DSB : 0U) |
                       (g_tx_port_live == 2 && f->chan_sel_ok ? FMTX_CTRL_TX2 : 0U);
    f->fm[FMTX_REG_CTRL / 4] = c;
    f->fm[FMTX_REG_CTRL / 4] = c | FMTX_CTRL_ENABLE;
    for (int i = 0; i < 20; ++i) {
        struct timespec ts = {0, 500000L};
        nanosleep(&ts, NULL);
        if (f->fm[FMTX_REG_STATUS / 4] & 1U) return 0;
    }
    return -1;
}

// What the watchdog, the underrun protection and the status look at: symbols sent, or picture lines in FM
static uint32_t tx_fpga_sent(const TxFpga* f) { return g_tx_fm_live && f->fm ? f->fm[FMTX_REG_LINES / 4] : f->regs[TX_REG_SYM_COUNT]; }
static uint32_t tx_fpga_underruns(const TxFpga* f) { return g_tx_fm_live && f->fm ? f->fm[FMTX_REG_STATUS / 4] >> 16 : f->regs[TX_REG_UNDERRUNS]; }
static int tx_fpga_modulating(const TxFpga* f) {
    if (g_tx_fm_live && f->fm) return (f->fm[FMTX_REG_STATUS / 4] & 1U) && f->fm[FMTX_REG_LINES / 4] != 0U;
    return (int)(f->regs[TX_REG_STATUS] & 1U);
}

#define DVBT_RX_BASE      0x43C30000U
#define DVBT_RX_MAGIC     0x44564254U // "DVBT"

static int is_pluto_board(void) {
    char buf[128] = {0};
    int fd = open("/proc/device-tree/model", O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    for (ssize_t i = 0; i < n; ++i) if (buf[i] == '\0') buf[i] = ' ';
    // PlutoSky R2 ("PlutoSky Rev.2", xc7z020) HAS the DVB-T RX core at 0x43C30000;
    // only Pluto/Pluto+ (xc7z010) is TX-only!
    return (strstr(buf, "Pluto") != NULL && strstr(buf, "PlutoSky") == NULL) ? 1 : 0;
}

static int fpga_read_ctrl_phys(uint32_t phys_base, uint32_t expected_magic, uint32_t* out_val) {
    int fd = open("/dev/mem", O_RDONLY | O_SYNC);
    if (fd < 0) return -1;
    void* map = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, fd, phys_base);
    close(fd);
    if (map == MAP_FAILED) return -1;
    volatile uint32_t* regs = (volatile uint32_t*)map;
    uint32_t magic = regs[1];
    int rc = -1;
    if (magic == expected_magic) {
        if (out_val) *out_val = regs[0];
        rc = 0;
    }
    munmap(map, 0x1000);
    return rc;
}

static int fpga_write_bypass_phys(uint32_t phys_base, uint32_t expected_magic) {
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) return -1;
    void* map = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, phys_base);
    close(fd);
    if (map == MAP_FAILED) return -1;
    volatile uint32_t* regs = (volatile uint32_t*)map;
    uint32_t magic = regs[1];
    int rc = -1;
    if (magic == expected_magic) {
        regs[0] = 0U; // CTRL[0]=0 -> raw I/Q bypass
        rc = 0;
    }
    munmap(map, 0x1000);
    return rc;
}

static void tx_fpga_disable(TxFpga* f) {
    if (f && f->regs) f->regs[TX_REG_CTRL] = 0U;
    if (tx_fpga_has_fm(f)) f->fm[FMTX_REG_CTRL / 4] = 0U;
}

static void tx_fpga_close(TxFpga* f) {
    if (f->regs) {
        ptt_off_now();
        g_ptt_reg = NULL;
        f->regs[TX_REG_CTRL] = 0U;
        if (f->fm) {
            f->fm[FMTX_REG_CTRL / 4] = 0U;
            munmap((void*)f->fm, 0x1000);
            f->fm = NULL;
        }
        munmap((void*)f->regs, 0x1000);
        f->regs = NULL;
    }
    if (f->fd >= 0) { close(f->fd); f->fd = -1; }
}

// ============================================================================
// RF Safety: Mute & Ordered Power-Up (NEVER touches sampling_frequency!)
// ============================================================================
static void rf_tx_mute(void) {
    // Mute BOTH TX ports: on a 2R2T AD9363 the unused port is otherwise left at
    // whatever attenuation it had (stock boot: TX2 at -10 dB).
    (void)sysfs_write_str("out_voltage0_hardwaregain", "-89.00");
    (void)sysfs_write_str("out_voltage1_hardwaregain", "-89.00");
    (void)sysfs_write_str("out_altvoltage1_TX_LO_powerdown", "1");
    // In its other modes the driver calibrates the transmitter at every change of the sample clock or the filter width,
    // and switches the LO on for that: a burst on the transmit frequency each time a receiver that searches changes its
    // clock. A start of the chip driver and other radio programs leave it so.
    (void)sysfs_write_str("calib_mode", "manual_tx_quad");
    ptt_off_after_rf();
}

static void rf_tx_set_atten(double atten_db) {
    if (atten_db > 0.0) atten_db = -atten_db;
    if (g_tx_fm_live) atten_db += g_fm_att_off + (g_tx_fm_live == 2 ? FM_ABOVE_AM_DB : 0.0);
    if (atten_db > 0.0) atten_db = 0.0;
    if (atten_db < -89.0 || g_ptt_wait) atten_db = -89.0;
    char buf[32];
    snprintf(buf, sizeof(buf), "%.2f", atten_db);
    if (g_tx_port_live == 2) {
        (void)sysfs_write_str("out_voltage0_hardwaregain", "-89.00");
        (void)sysfs_write_str("out_voltage1_hardwaregain", buf);
    } else {
        (void)sysfs_write_str("out_voltage1_hardwaregain", "-89.00");
        (void)sysfs_write_str("out_voltage0_hardwaregain", buf);
    }
}

// ============================================================================
// ETSI EN 300 744 DVB-T Standard Parameters (BWs 1..8 MHz, FEC 1/2..7/8, GI 1/32..1/4)
// ============================================================================
static double normalize_bw_mhz(double bw) {
    static const double valid[] = { 1.0, 1.7, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0 };
    const dvbt_narrow_t* nb = dvbt_narrow_have(bw, g_tx_narrow, g_tx_cic_low);
    if (nb) return nb->bw_mhz;
    double best = 2.0, best_d = 1e9;
    for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); ++i) {
        double d = fabs(bw - valid[i]);
        if (d < best_d) { best_d = d; best = valid[i]; }
    }
    return best;
}

// A narrow channel (62.5 to 667 kHz) that this bitstream can do
static int tx_bw_narrow_ok(double bw_mhz) { return dvbt_narrow_have(bw_mhz, g_tx_narrow, g_tx_cic_low) != NULL; }
// CTRL[27:17]
static uint32_t tx_cic_bits(double bw_mhz) {
    const dvbt_narrow_t* n = dvbt_cic_have(bw_mhz, g_tx_narrow, g_tx_cic_low);
    return dvbt_cic_ctrl(n, n ? n->sh_tx : 0);
}

static int dvbt_bw_uses_interp3(double bw_mhz) {
    // 1.0, 1.7, 2.0 MHz use FPGA 3x 57-tap -67.6 dB FIR (keeps AD9363A Fs >= 3.43 MSPS
    // and locks 2.0 MHz to 6.857143 MSPS for full-duplex with 6 MHz RX).
    return (bw_mhz <= 2.1) ? 1 : 0;
}

static int dvbt_bw_is_duplex(double bw_mhz) {
    if (g_tx_standard >= 2) return 0;      // FM and AM ATV have clocks of their own
    const dvbt_narrow_t* nb = dvbt_cic_have(bw_mhz, g_tx_narrow, g_tx_cic_low);
    if (nb) return nb->clock_hz == 6857143L;
    return (fabs(bw_mhz - 2.0) < 0.05 || fabs(bw_mhz - 6.0) < 0.05) ? 1 : 0;
}

static long dvbt_bw_target_fs_hz(double bw_mhz) {
    if (g_tx_fm_live) return (long)FMTX_RATE / g_tx_fm_live;
    if (dvbt_bw_is_duplex(bw_mhz)) return 6857143L;
    double mult = dvbt_bw_uses_interp3(bw_mhz) ? 3.0 : 1.0;
    // DVB-T2 at 1.7 MHz: the standard's elementary period is 71/131 us, not 7/8 of 1/1.7 us
    // (EN 302 755); the AD9363 runs at 3 x 131/71 = 5.535211 MS/s with the x3 filter
    if (g_tx_standard == 1 && bw_mhz > 1.65 && bw_mhz < 1.75) return (long)(dvbt2_mod_fs_hz(bw_mhz) * mult + 0.5);
    return (long)(bw_mhz * (8000000.0 / 7.0) * mult + 0.5);
}

// DVB-T2 is coded in software. Measured on both Zynq-7020 boards (dvbt2_bench, one core): the fastest mode,
// 256-QAM 5/6, takes 39 % of real time at 6 MHz and 47 % at 8 MHz, so every width of the list runs live.
// The widths of DVB-T2 as a JSON list: the narrow channels first, when the bitstream has them
static const char* t2_bw_json(void) {
    return DVBT_WIDTHS_JSON(g_tx_narrow, g_tx_cic_low, "1,1.7,2,3,4,5,6,7,8");
}
// The widths that leave the receiver its 6 MHz, as a JSON list
static const char* duplex_bw_json(void) {
    return g_tx_cic_low ? DVBT_WIDTHS_JSON(g_tx_narrow, 1, "1,2,6") : DVBT_WIDTHS_JSON(g_tx_narrow, 0, "2,6");
}
static int t2_bw_live(double bw_mhz) { return tx_bw_narrow_ok(bw_mhz) || (bw_mhz > 0.9 && bw_mhz < 8.05); }
#define T2_BW_ERR_FMT "{\"ok\":false,\"code\":\"t2_bandwidth\",\"t2_bandwidths_mhz\":%s,\"error\":\"DVB-T2 does not transmit in this width on this board (t2_bandwidths_mhz lists the widths).\"}"

static int parse_fec_code(const char* s, int def_code) {
    if (!s || !s[0]) return def_code;
    if (strcmp(s, "1/2") == 0) return DVBT_FEC_12;
    if (strcmp(s, "2/3") == 0) return DVBT_FEC_23;
    if (strcmp(s, "3/4") == 0) return DVBT_FEC_34;
    if (strcmp(s, "5/6") == 0) return DVBT_FEC_56;
    if (strcmp(s, "7/8") == 0) return DVBT_FEC_78;
    return def_code;
}

static const char* fec_code_to_str(int fec_code) {
    switch (fec_code) {
        case DVBT_FEC_12: return "1/2";
        case DVBT_FEC_23: return "2/3";
        case DVBT_FEC_34: return "3/4";
        case DVBT_FEC_56: return "5/6";
        case DVBT_FEC_78: return "7/8";
        default:          return "2/3";
    }
}

static int parse_gi_sel(const char* s, int def_gi) {
    if (!s || !s[0]) return def_gi;
    if (strcmp(s, "1/32") == 0 || strcmp(s, "0") == 0) return 0;
    if (strcmp(s, "1/16") == 0 || strcmp(s, "1") == 0) return 1;
    if (strcmp(s, "1/8")  == 0 || strcmp(s, "2") == 0) return 2;
    if (strcmp(s, "1/4")  == 0 || strcmp(s, "3") == 0) return 3;
    return def_gi;
}

static const char* gi_sel_to_str(int gi_sel) {
    switch (gi_sel & 3) {
        case 0:  return "1/32";
        case 1:  return "1/16";
        case 2:  return "1/8";
        default: return "1/4";
    }
}

static int parse_mod_code(const char* s, int def_mod) {
    if (!s || !s[0]) return def_mod;
    if (strcasecmp(s, "QPSK") == 0 || strcmp(s, "0") == 0) return DVBT_MOD_QPSK;
    if (strcasecmp(s, "16QAM") == 0 || strcasecmp(s, "16-QAM") == 0 || strcmp(s, "1") == 0) return DVBT_MOD_16QAM;
    if (strcasecmp(s, "64QAM") == 0 || strcasecmp(s, "64-QAM") == 0 || strcmp(s, "2") == 0) return DVBT_MOD_64QAM;
    return def_mod;
}

static const char* mod_code_to_str(int mod_code) {
    switch (mod_code) {
        case DVBT_MOD_16QAM: return "16QAM";
        case DVBT_MOD_64QAM: return "64QAM";
        default:             return "QPSK";
    }
}

// The DVB-T rate, whatever the standard in use (dvbt_muxrate_bps() below is the rate of the standard in use)
static int dvbt_t_muxrate_bps(double bw_mhz, int fec_code, int gi_sel, int mod_code) {
    // Exact ETSI EN 300 744 2K (QPSK/16-QAM/64-QAM) net MPEG-TS bitrate:
    //   fs_sym = bw_mhz * (8/7) MHz,  sym_len = 2048 + gi_len
    //   R_ts   = (fs_sym / sym_len) * (1512 * bits_per_carrier) * (fec_num / fec_den) * (188 / 204)
    static const int fnum[5] = { 1, 2, 3, 5, 7 };
    static const int fden[5] = { 2, 3, 4, 6, 8 };
    static const int glen[4] = { 64, 128, 256, 512 };
    int fc = (fec_code >= 0 && fec_code <= 4) ? fec_code : DVBT_FEC_23;
    int gi = gi_sel & 3;
    double fs_sym = dvbt_bw_exact_mhz(bw_mhz) * (8000000.0 / 7.0);
    double sym_rate = fs_sym / (2048.0 + (double)glen[gi]);
    double bits_per_sym = 1512.0 * (double)dvbt_tx_fec_bits_per_carrier(mod_code);
    double r = sym_rate * bits_per_sym * ((double)fnum[fc] / (double)fden[fc]) * (188.0 / 204.0);
    return (int)(r + 0.5);
}

static int dvbt_muxrate_bps(double bw_mhz, int fec_code, int gi_sel, int mod_code) {
    if (g_tx_standard >= 2) return FM_TS_BPS;
    if (g_tx_standard == 1) {
        // DVB-T2: what one T2 frame carries over what it lasts (fec_code and mod_code are the DVB-T settings, unused)
        dvbt2_cfg_t c;
        if (t2_cfg_for(bw_mhz, gi_sel, &c) == 0) return (int)(dvbt2_mod_ts_bps(&c, bw_mhz) + 0.5);
    }
    return dvbt_t_muxrate_bps(bw_mhz, fec_code, gi_sel, mod_code);
}

static volatile int g_tx_clock_custom = 0;

// Bulletproof AD9361 clock + FIR restore (works from ANY starting sample rate
// 521 kSPS..61.44 MSPS and ANY 1x/2x/4x RX or TX FIR left by 3rd-party SDR apps).
// Disabling a 2x/4x AD9361 FIR while Fs < 2.083334 MSPS fails with -EINVAL, and
// writing 6.857143 MSPS while a 128-tap 4x FIR is active can fail or leave RX/TX
// clocks mismatched (stretching 2 MHz TX -> 4-6 MHz). Stepping through 3.072 MSPS
// is valid for all FIR modes (1x/2x/4x) and > 2.083334 MSPS so FIR disable always succeeds.
static int rf_ensure_ad9361_clock(long target_fs_hz, int force_reset) {
    long long in_fs = 0, out_fs = 0, in_fir = 0, out_fir = 0, dac_fs = 0, adc_fs = 0;
    int got_in   = (sysfs_read_ll("in_voltage_sampling_frequency", &in_fs) == 0);
    int got_out  = (sysfs_read_ll("out_voltage_sampling_frequency", &out_fs) == 0);
    int got_ifir = (sysfs_read_ll("in_voltage_filter_fir_en", &in_fir) == 0);
    int got_ofir = (sysfs_read_ll("out_voltage_filter_fir_en", &out_fir) == 0);
    int got_dac  = (iio_dev_read_ll("cf-ad9361-dds-core-lpc", "out_voltage_sampling_frequency", &dac_fs) == 0);
    int got_adc  = (iio_dev_read_ll("cf-ad9361-lpc",          "in_voltage_sampling_frequency",  &adc_fs) == 0);
    if (!got_in && !got_out) return -1; // No AD9361 sysfs (host workstation)

    int fir_active  = (got_ifir && in_fir != 0) || (got_ofir && out_fir != 0);
    int fs_mismatch = (got_in  && llabs(in_fs  - (long long)target_fs_hz) > 50LL) ||
                      (got_out && llabs(out_fs - (long long)target_fs_hz) > 50LL) ||
                      (got_dac && llabs(dac_fs - (long long)target_fs_hz) > 50LL) ||
                      (got_adc && llabs(adc_fs - (long long)target_fs_hz) > 50LL);
    if (!force_reset && !fir_active && !fs_mismatch) {
        return 0; // Already locked to target_fs_hz with FIR off (zero SPI disturbance)
    }

    (void)sysfs_write_str("ensm_mode", "fdd");
    (void)sysfs_write_str("trx_rate_governor", "nominal");

    if (fir_active || force_reset || (got_in && in_fs < 2500000LL) || (got_out && out_fs < 2500000LL)) {
        // Step through 3.072 MSPS first so AD9361 allows disabling any 2x/4x FIR cleanly
        (void)sysfs_write_str("in_voltage_sampling_frequency", "3072000");
        (void)sysfs_write_str("out_voltage_sampling_frequency", "3072000");
        (void)sysfs_write_str("in_out_voltage_filter_fir_en", "0");
        (void)sysfs_write_str("in_voltage_filter_fir_en", "0");
        (void)sysfs_write_str("out_voltage_filter_fir_en", "0");
    }

    char buf[32];
    snprintf(buf, sizeof(buf), "%ld", target_fs_hz);
    int rc_in  = sysfs_write_str("in_voltage_sampling_frequency", buf);
    int rc_out = sysfs_write_str("out_voltage_sampling_frequency", buf);
    (void)sysfs_write_str("in_out_voltage_filter_fir_en", "0");
    (void)sysfs_write_str("in_voltage_filter_fir_en", "0");
    (void)sysfs_write_str("out_voltage_filter_fir_en", "0");

    // Force Tezuka FPGA 8x TX interpolator / RX decimator back to 1x bypass
    iio_dev_set_rate("cf-ad9361-dds-core-lpc", "out_voltage_sampling_frequency", target_fs_hz);
    iio_dev_set_rate("cf-ad9361-lpc",          "in_voltage_sampling_frequency",  target_fs_hz);

    in_fs = out_fs = in_fir = out_fir = -1;
    (void)sysfs_read_ll("in_voltage_sampling_frequency", &in_fs);
    (void)sysfs_read_ll("out_voltage_sampling_frequency", &out_fs);
    (void)sysfs_read_ll("in_voltage_filter_fir_en", &in_fir);
    (void)sysfs_read_ll("out_voltage_filter_fir_en", &out_fir);
    char rx_pr[128] = "", tx_pr[128] = "";
    (void)sysfs_read_str("rx_path_rates", rx_pr, sizeof(rx_pr));
    (void)sysfs_read_str("tx_path_rates", tx_pr, sizeof(tx_pr));
    fprintf(stderr, "[tx_rf] AD9361 clock restore -> target=%ld Hz (in_fs=%lld out_fs=%lld in_fir=%lld out_fir=%lld rc=%d/%d)\n",
            target_fs_hz, in_fs, out_fs, in_fir, out_fir, rc_in, rc_out);
    if (rx_pr[0] || tx_pr[0]) {
        fprintf(stderr, "[tx_rf]   rx_path_rates: %s | tx_path_rates: %s\n", rx_pr, tx_pr);
    }
    return (llabs(in_fs - (long long)target_fs_hz) <= 50LL &&
            llabs(out_fs - (long long)target_fs_hz) <= 50LL &&
            in_fir == 0 && out_fir == 0) ? 0 : -1;
}

// Give the sample clock back to the receiver, at the rate it needs now (dvbt_clock.h)
static void rf_tx_restore_duplex_clock(void) {
    if (g_tx_clock_custom) {
        int lk = dvbt_clock_lock();
        long fs = dvbt_clock_rx_get();
        (void)rf_ensure_ad9361_clock(fs, 0);
        g_tx_clock_custom = 0;
        dvbt_clock_unlock(lk);
        fprintf(stderr, "[tx_rf] Restored shared AD9363A clock -> %.6f MSPS\n", fs / 1e6);
    }
}

// The chip corrects the amplitude and phase between I and Q and its carrier leak with values found by a calibration. The
// driver makes one at its start, on 2450 MHz, and those values are wrong elsewhere: at 437.75 MHz the mirror image of the
// signal was 33 dB below it, and 53 dB below it after a calibration there. So: one calibration (about 25 ms) at a key-up
// or a hop to another frequency or filter width, or when the chip is 15 degrees warmer or colder than at the last one.
// Only with the TX LO on and both outputs at -89 dB, on the way to the air: it is a burst on the transmit frequency
// (doc/tx_calibration_bursts.md). "tx_quad" runs once and leaves calib_mode as it is.
// The receiver of the board stands still for that time too, so it is not done at every key-up.
//
// A calibration can fail (once in about 40 on the bench) and leaves values that are much worse than those of the start. The
// chip says so: bits 0 and 1 of registers 0x0A7 and 0x0A8, carrier leak and quadrature converged. Then once more, and if
// that fails too, back to the values from before, which the chip takes with the force bits (0x09F).
#define AD9361_REG_FILE "/sys/kernel/debug/iio/iio:device0/direct_reg_access"
static int rf_reg_write(unsigned reg, unsigned val) {
    char b[32];
    snprintf(b, sizeof(b), "0x%03X 0x%02X", reg, val);
    FILE* f = fopen(AD9361_REG_FILE, "w");
    if (!f) return -1;
    int rc = fputs(b, f) == EOF ? -1 : 0;
    return fclose(f) != 0 ? -1 : rc;
}

static int rf_reg_read(unsigned reg) {
    unsigned v = 0;
    char b[16];
    snprintf(b, sizeof(b), "0x%03X", reg);
    FILE* f = fopen(AD9361_REG_FILE, "w");
    if (!f) return -1;
    int rc = fputs(b, f) == EOF ? -1 : 0;
    if (fclose(f) != 0 || rc != 0 || !(f = fopen(AD9361_REG_FILE, "r"))) return -1;
    rc = fscanf(f, "%x", &v) == 1 ? (int)(v & 0xFF) : -1;
    fclose(f);
    return rc;
}

static int rf_tx_cal_good(void) {
    int a = rf_reg_read(0x0A7), b = rf_reg_read(0x0A8);
    return a < 0 || b < 0 || ((a & 3) == 3 && (b & 3) == 3);     // no access to the registers: the driver's word for it
}

static volatile int g_tx_uncal = 1;    // 1 = another program had the radio: the values in the chip may not be ours
static long g_tx_filter_hz = 0;
static void rf_tx_calibrate(double freq_mhz, long bw_hz) {
    static double cal_freq = 0.0;
    static long cal_bw = 0;
    static long long cal_temp = 0;
    long long temp = 0;
    (void)sysfs_read_ll("in_temp0_input", &temp);        // 1/1000 degree
    if (fabs(freq_mhz - cal_freq) < 0.005 * freq_mhz && bw_hz == cal_bw && llabs(temp - cal_temp) < 15000 &&
        !__atomic_exchange_n(&g_tx_uncal, 0, __ATOMIC_ACQ_REL)) return;
    double t0 = now_sec();
    int old[8], good = 0;
    for (int i = 0; i < 8; i++) old[i] = rf_reg_read(0x08E + i);
    (void)rf_reg_write(0x09F, 0);
    for (int n = 0; n < 2 && !good; n++) good = sysfs_write_str("calib_mode", "tx_quad") == 0 && rf_tx_cal_good();
    cal_freq = freq_mhz; cal_bw = bw_hz; cal_temp = temp;
    g_tx_uncal = !good;                  // a failed one is tried again at the next key-up
    if (!good) {
        int known = 1;
        for (int i = 0; i < 8; i++) known &= old[i] >= 0;
        if (known) {
            (void)rf_reg_write(0x09F, 0x0F);
            for (int i = 0; i < 8; i++) (void)rf_reg_write(0x08E + i, (unsigned)old[i]);
        }
    }
    fprintf(stderr, "[tx_rf] transmitter calibration at %.3f MHz, filter %.1f MHz: %s, %.0f ms\n", freq_mhz, bw_hz / 1e6,
            good ? "good" : "failed, the values from before are used", (now_sec() - t0) * 1e3);
}

static int rf_tx_prepare_muted(double freq_mhz, double bw_mhz) {
    // 1. Stay muted while tuning TX LO, TX RF bandwidth, and (for non-duplex BWs) sampling_frequency!
    rf_tx_mute();
    char buf[64];
    long target_fs = dvbt_bw_target_fs_hz(bw_mhz);
    // Held until the LO is on: from then on the receiver daemon sees the transmitter and leaves the clock alone
    int lk = dvbt_clock_lock();
    // Zero writes when the clock is already right with the FIR off; heals if an external SDR
    // program left a different clock or FIR active
    (void)rf_ensure_ad9361_clock(target_fs, 0);
    g_tx_clock_custom = labs(target_fs - dvbt_clock_rx_get()) > 50L;
    if (g_tx_clock_custom)
        fprintf(stderr, "[tx_rf] Simplex TX clock -> %.6f MSPS (BW %.3g MHz, 3xFIR=%d)\n",
                target_fs / 1e6, bw_mhz, dvbt_bw_uses_interp3(bw_mhz));
    long bw_hz = (long)(bw_mhz * 1000000.0 + 500000.0);
    if (bw_hz < 1000000L) bw_hz = 1000000L;
    if (g_tx_fm_live) bw_hz = g_tx_fm_live == 2 ? 14000000L : 20000000L;
    long long freq_hz = (long long)(freq_mhz * 1e6 + 0.5);
    snprintf(buf, sizeof(buf), "%ld", bw_hz);
    (void)sysfs_write_str("out_voltage_rf_bandwidth", buf);
    snprintf(buf, sizeof(buf), "%lld", freq_hz);
    int rc = sysfs_write_str("out_altvoltage1_TX_LO_frequency", buf);
    // 2. Power up TX LO while still at -89 dB and let PLL settle 80 ms (caller unmutes only after FPGA modulation active)
    if (rc == 0) rc = sysfs_write_str("out_altvoltage1_TX_LO_powerdown", "0");
    dvbt_clock_unlock(lk);
    if (rc != 0) return -1;
    struct timespec ts = {0, 80000000L}; // 80 ms
    nanosleep(&ts, NULL);
    g_tx_filter_hz = bw_hz;
    rf_tx_calibrate(freq_mhz, bw_hz);
    return 0;
}

// ============================================================================
// Thread-Safe 188-Byte MPEG-TS Ring Buffer (for UDP/TCP Ingest + Auto-Key VOX)
// ============================================================================
#define TS_RING_PKTS 4096 // ~770 KB (~3.0 s @ 2 Mbps, ~195 ms @ 31.7 Mbps 8M 64-QAM 7/8)

typedef struct {
    pthread_mutex_t mtx;
    uint8_t pkts[TS_RING_PKTS][188];
    int64_t tns[TS_RING_PKTS];   // arrival time (CLOCK_MONOTONIC ns), used by mux mode
    int rd, wr, count;
    double last_rx_time;
    uint64_t total_in_pkts;
    uint64_t total_payload_pkts; // non-null (PID != 0x1FFF) packets ingested across UDP/TCP/WS
    uint64_t total_null_pkts;
    uint64_t total_drops;
    // Latency telemetry / fast unkey (all protected by mtx)
    int      src_from_tcp;     // 1 = most recent input came from TCP :5000 (eligible for fast EOF unkey)
    int      src_eof;          // 1 = live TCP source closed; unkey once the ring + FEC/DMA drain
    int      awaiting_first;   // 1 = idle; next push stamps first_rx_time (key-up timer start)
    double   first_rx_time;
    uint64_t catchup_drops;    // null packets shed at ingest to catch a live source up to real time
    int      tcp_queued_bytes; // bytes waiting in the :5000 socket receive queue (FIONREAD)
    int      peak_backlog_bytes; // high-water mark of (count*188 + tcp_queued_bytes) during current session
    int      tcp_client;       // 1 = a TCP :5000 client is connected
    int      tcp_live;         // 1 = that client is local (RTMP / browser remuxer): live catch-up on
    int      payload_pct;      // non-null share of the last second of ingest (0..100, -1 = n/a)
} TsInRing;

static void ts_ring_init(TsInRing* r) {
    memset(r, 0, sizeof(*r));
    rt_mutex_init(&r->mtx);
    r->awaiting_first = 1;
    r->payload_pct = -1;
}

static void ts_ring_clear(TsInRing* r) {
    pthread_mutex_lock(&r->mtx);
    r->rd = r->wr = r->count = 0;
    pthread_mutex_unlock(&r->mtx);
}

static void ts_ring_reset_vox(TsInRing* r) {
    pthread_mutex_lock(&r->mtx);
    r->rd = r->wr = r->count = 0;
    r->last_rx_time = 0.0;
    r->src_from_tcp = 0;
    r->src_eof = 0;
    r->awaiting_first = 1;
    r->peak_backlog_bytes = 0;
    pthread_mutex_unlock(&r->mtx);
}

static int ts_ring_count(TsInRing* r) {
    pthread_mutex_lock(&r->mtx);
    int c = r->count;
    pthread_mutex_unlock(&r->mtx);
    return c;
}

static void ts_ring_push_batch_capped_src(TsInRing* r, const uint8_t* pkts, int n_pkts, int max_pkts, int count_drop, int from_tcp) {
    if (n_pkts <= 0) return;
    if (max_pkts < 16) max_pkts = 16;
    if (max_pkts > TS_RING_PKTS) max_pkts = TS_RING_PKTS;
    pthread_mutex_lock(&r->mtx);
    int64_t t_arr = mux_now_ns();
    for (int i = 0; i < n_pkts; ++i) {
        const uint8_t* p = pkts + (size_t)i * 188;
        pts_probe_pkt(p);
        while (r->count >= max_pkts) {
            r->rd = (r->rd + 1) % TS_RING_PKTS;
            r->count--;
            if (count_drop) r->total_drops++;
        }
        memcpy(r->pkts[r->wr], p, 188);
        r->tns[r->wr] = t_arr;
        r->wr = (r->wr + 1) % TS_RING_PKTS;
        r->count++;
        r->total_in_pkts++;
        uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
        if (pid != 0x1FFF) r->total_payload_pkts++;
    }
    int cur_backlog = r->count * 188 + r->tcp_queued_bytes;
    if (cur_backlog > r->peak_backlog_bytes) r->peak_backlog_bytes = cur_backlog;
    r->last_rx_time = now_sec();
    if (r->awaiting_first) { r->first_rx_time = r->last_rx_time; r->awaiting_first = 0; }
    r->src_from_tcp = from_tcp ? 1 : 0;
    r->src_eof = 0;
    pthread_mutex_unlock(&r->mtx);
}

static void ts_ring_push_batch_capped(TsInRing* r, const uint8_t* pkts, int n_pkts, int max_pkts, int count_drop) {
    ts_ring_push_batch_capped_src(r, pkts, n_pkts, max_pkts, count_drop, 0);
}

static void ts_ring_push_capped(TsInRing* r, const uint8_t pkt[188], int max_pkts, int count_drop) {
    ts_ring_push_batch_capped(r, pkt, 1, max_pkts, count_drop);
}

static void ts_ring_trim_newest(TsInRing* r, int keep_pkts) {
    if (keep_pkts < 0) keep_pkts = 0;
    pthread_mutex_lock(&r->mtx);
    while (r->count > keep_pkts) {
        r->rd = (r->rd + 1) % TS_RING_PKTS;
        r->count--;
    }
    pthread_mutex_unlock(&r->mtx);
}

static void ts_ring_push(TsInRing* r, const uint8_t pkt[188], int count_drop) {
    ts_ring_push_capped(r, pkt, TS_RING_PKTS, count_drop);
}

// pop with the packet's arrival time (mux mode)
static int ts_ring_pop_t(TsInRing* r, uint8_t out[188], int64_t* t_ns) {
    pthread_mutex_lock(&r->mtx);
    if (r->count == 0) {
        pthread_mutex_unlock(&r->mtx);
        return 0;
    }
    memcpy(out, r->pkts[r->rd], 188);
    *t_ns = r->tns[r->rd];
    r->rd = (r->rd + 1) % TS_RING_PKTS;
    r->count--;
    pthread_mutex_unlock(&r->mtx);
    return 1;
}

static int ts_ring_pop(TsInRing* r, uint8_t out[188]) {
    pthread_mutex_lock(&r->mtx);
    if (r->count == 0) {
        pthread_mutex_unlock(&r->mtx);
        return 0;
    }
    memcpy(out, r->pkts[r->rd], 188);
    r->rd = (r->rd + 1) % TS_RING_PKTS;
    r->count--;
    pthread_mutex_unlock(&r->mtx);
    return 1;
}

// ============================================================================
// Repeater-Compliant 32-Byte NUL-Padded SDT (PID 0x0011) & PAT Sniffer
// ============================================================================
static uint32_t mpeg2_crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= ((uint32_t)data[i] << 24);
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x80000000U) crc = (crc << 1) ^ 0x04C11DB7U;
            else                   crc <<= 1;
        }
    }
    return crc;
}

static void build_nul_padded_sdt_packet(uint8_t out[188], const char* callsign,
                                        uint16_t sid, uint16_t tsid, uint16_t onid,
                                        uint8_t cc, uint8_t version) {
    memset(out, 0xFF, 188);
    uint8_t padded[32];
    memset(padded, 0, sizeof(padded));
    if (callsign) {
        for (size_t i = 0; i < 31 && callsign[i]; ++i) {
            unsigned char c = (unsigned char)callsign[i];
            padded[i] = (c >= 0x20 && c <= 0x7E) ? c : '_';
        }
    }
    // Service descriptor (tag 0x48): type=0x01, provider_len=32, provider[32], name_len=32, name[32]
    uint8_t desc[69];
    desc[0] = 0x48;
    desc[1] = 67;
    desc[2] = 0x01;
    desc[3] = 32;
    memcpy(&desc[4], padded, 32);
    desc[36] = 32;
    memcpy(&desc[37], padded, 32);

    // SDT section (table_id 0x42)
    uint8_t sec[128];
    size_t pos = 0;
    size_t sec_len = 8 + 5 + sizeof(desc) + 4; // header_after_len(8) + svc_entry(5+69) + crc(4) = 86
    sec[pos++] = 0x42;
    sec[pos++] = (uint8_t)(0xF0 | ((sec_len >> 8) & 0x0F));
    sec[pos++] = (uint8_t)(sec_len & 0xFF);
    sec[pos++] = (uint8_t)(tsid >> 8);
    sec[pos++] = (uint8_t)(tsid & 0xFF);
    sec[pos++] = (uint8_t)(0xC1 | ((version & 0x1F) << 1)); // version_number + current_next=1
    sec[pos++] = 0x00; // section_number
    sec[pos++] = 0x00; // last_section_number
    sec[pos++] = (uint8_t)(onid >> 8);
    sec[pos++] = (uint8_t)(onid & 0xFF);
    sec[pos++] = 0xFF; // reserved_future_use
    sec[pos++] = (uint8_t)(sid >> 8);
    sec[pos++] = (uint8_t)(sid & 0xFF);
    sec[pos++] = 0xFC; // reserved + EIT
    sec[pos++] = (uint8_t)(0x80 | ((sizeof(desc) >> 8) & 0x0F)); // running_status=4
    sec[pos++] = (uint8_t)(sizeof(desc) & 0xFF);
    memcpy(&sec[pos], desc, sizeof(desc));
    pos += sizeof(desc);
    uint32_t crc = mpeg2_crc32(sec, pos);
    sec[pos++] = (uint8_t)((crc >> 24) & 0xFF);
    sec[pos++] = (uint8_t)((crc >> 16) & 0xFF);
    sec[pos++] = (uint8_t)((crc >> 8) & 0xFF);
    sec[pos++] = (uint8_t)(crc & 0xFF);

    out[0] = 0x47;
    out[1] = 0x40; // PUSI=1, PID=0x0011
    out[2] = 0x11;
    out[3] = (uint8_t)(0x10 | (cc & 0x0F));
    out[4] = 0x00; // pointer_field
    memcpy(&out[5], sec, pos);
}

static void sniff_pat_ids(const uint8_t pkt[188], uint16_t* out_tsid, uint16_t* out_sid) {
    if (pkt[0] != 0x47 || !(pkt[1] & 0x40)) return;
    int afc = (pkt[3] >> 4) & 3;
    int off = 4;
    if (afc == 3) off += 1 + pkt[4];
    else if (afc != 1) return;
    if (off >= 187) return;
    off += 1 + pkt[off]; // pointer_field
    if (off + 12 >= 188) return;
    if (pkt[off] != 0x00) return; // table_id 0 = PAT
    int slen = ((pkt[off + 1] & 0x0F) << 8) | pkt[off + 2];
    int end = off + 3 + slen - 4;
    if (end > 188) end = 188;
    *out_tsid = (uint16_t)((pkt[off + 3] << 8) | pkt[off + 4]);
    for (int p = off + 8; p + 4 <= end; p += 4) {
        uint16_t prog = (uint16_t)((pkt[p] << 8) | pkt[p + 1]);
        if (prog != 0) { *out_sid = prog; return; }
    }
}

// ============================================================================
// Global TX State & Manager
// ============================================================================
typedef struct {
    pthread_mutex_t lock;
    TxFpga*  fpga;
    TsInRing ring;

    // Config
    double   freq_mhz;
    double   bw_mhz;       // 1.0, 1.7, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0
    int      fec_code;     // 0=1/2, 1=2/3, 2=3/4, 3=5/6, 4=7/8
    int      gi_sel;       // 0=1/32, 1=1/16, 2=1/8, 3=1/4
    int      mod_code;     // 0=QPSK, 1=16QAM (FPGA v5), 2=64QAM (FPGA v5)
    double   atten_db;     // -89 .. 0 (persisted in /boot/dvbt/tx_rf.json)
    double   iq_gain_db;   // -12 .. +20 dB digital IQ drive (maps to Q12 TX_REG_GAIN)
    double   iq_gain_saved; // the one that is remembered: a start in FM or AM ATV raises iq_gain_db only until the stop
    uint16_t tx_gain_q12;  // default 12128 (+9.42 dB)
    char     rtmp_key[48];      // Configurable OBS RTMP stream key (CSPRNG on first boot, persisted in tx_rf.json)
    int      rtmp_key_generated; // 1 if auto-generated on first boot / via generator
    char     source[32];   // "file", "udp", "tcp"
    char     ts_file[256]; // /boot/dvbt/test_pattern.ts
    char     callsign[32]; // Station SDT Service Name (admin-owned, persisted in /boot/dvbt/operator.json & tx_callsign.txt)
    char     active_tx_callsign[32]; // Callsign sent in the SDT for the current transmission
    char     op_name[64];  // Operator display name
    char     op_locator[16]; // Maidenhead grid locator (e.g. CN87)
    int      op_configured;  // 0 until first-run setup completed or tx_callsign.txt exists
    int      udp_port;     // default 5000
    int      tcp_port;     // default 5000, same number as the UDP input (9002 is the MQTT broker wss listener)
    int      rtmp_port;    // default 1935
    int      rx_port;      // default 8088 (local reverse-proxy target for /rx/*)
    int      maia_port;    // default 80 (local reverse-proxy target for Maia SDR /waterfall/*)
    int      rtmp_ready;   // 1 if ffmpeg_remux is running
    pid_t    rtmp_pid;

    // Live state
    int      want_run;     // 1 = active (either transmitting or armed)
    int      restart_req;  // 1 = tear down and re-key with new bw/fec/source
    double   stop_hold_t;  // now_sec() of a stop: the input that was running then does not key (0 = no hold)
    int      retune_req;   // 1 = seamless live TX LO frequency hop (no FPGA/DMA teardown!)
    int      auto_key;     // 1 = Auto-Key on incoming UDP/TCP stream
    int      on_air;       // 1 = RF physically keyed
    int      keying;       // 1 = key-up under way with the settings as they are: the standard must not change
    int      inhibit;      // 1 = maintenance lockout (RF forced off)
    int      sdr_disarmed; // 1 = DVB-T RX+TX disarmed & FPGA cores in raw IQ bypass for external SDR apps
    uint64_t syms_pushed;
    char     dma_mode[24];
    int      dma_block_syms;
    char     cam_claim_id[48];
    char     status_msg[160];

    // Latency telemetry
    int      unkey_idle_ms;    // unkey after this long with no input (default 2000; -U)
    double   prekey_until;     // now_sec() up to which an armed live source keys up before its first
                               // input (null packets + SDT), so a repeater can lock while the
                               // sender's encoder starts; set by /api/tx/start (prekey_s, default 0 = off)
    uint64_t prekey_in0;       // ring.total_in_pkts at that start request (input counter never resets)
    int      catchup_ms;       // live catch-up: shed nulls only above this backlog (default 50; -C; 0 = off)
    double   keyup_ms;         // last key-up: first input packet -> RF unmuted
    double   last_unkey_ms;    // last unkey: last input packet -> RF muted
    char     unkey_reason[16]; // eof | idle | stop | inhibit | restart | dma_error | underrun | stall | deadman | tot
    double   keyup_t0;
    int      keyup_prekey;     // last key-up was a pre-key (no input yet in this session)
    int      prekey_keep_pkts; // pre-roll kept when the input starts after a pre-key
    double   prekey_trim_t;    // when to trim the input's start-up burst (0 = not yet, -1 = done)

    // RF Safety: Control-Link Deadman's Switch (browser/app disconnect) & Max TX Time-Out Timer (TOT)
    int      deadman_sec;      // drop TX if browser/control session heartbeat drops > N s (default 15; 5..180, 0=off on LAN only)
    int      max_tx_sec;       // hard max continuous TX time-out timer in seconds (default 180 = 3 min; 0=off, or 10..3600)
    int      ctrl_hb_required; // 1 when TX was started/armed from browser/app/remote control session
    double   last_ctrl_hb_ts;  // now_sec() of last operator/admin heartbeat, TX start, WS frame, or repeater input
    double   rpt_last_rx_ts;   // now_sec() of the last TS payload from the local receiver (UDP from 127.0.0.1);
                               // while the repeater retransmits a received signal, that input is the heartbeat
    double   tot_hold_t0;      // restarted by the signal watchdog: the time-out timer counts from here, not from the new session
    uint32_t tx_stalls;        // times the signal watchdog found the modulator stopped, since the start
    int      safety_tripped;   // 1 = deadman tripped, 2 = TOT tripped (cleared on explicit TX start/stop)
    double   tot_ref_t;        // TOT counts from the later of key-up and this (operating-mode changes)

    // Repeater operating mode (doc/dvbt_repeater.md): repeater = keyed only while the input has a signal;
    // netmode = keyed (signal or not) until NETMODE_HOLD_SEC after the last netmode API call, with the deadman and TOT
    // raised to at least NETMODE_SAFETY_SEC; when the hold ends it falls back to repeater mode by itself.
    // Not persisted: the daemon always starts in repeater mode.
    int      netmode;
    double   netmode_t0;       // now_sec() when netmode was entered (from repeater mode)
    double   netmode_last_call; // now_sec() of the last netmode API call (entry or renewal)
    double   netmode_until;    // now_sec() when it ends (netmode_last_call + NETMODE_HOLD_SEC)
    char     netmode_by[32];   // who entered it (access-log user)
    char     netmode_end[16];  // why the last netmode ended: expired | api | stop | safety | inhibit

    // Per-transmission summary (key-up to unkey), kept after unkey until the next key-up
    struct {
        int      valid, active;
        double   t0, t1, freq, atten, iqg;
        char     mod[8], fec[8], gi[8];
        int      t2;                                 // DVB-T2 session: mod / fec are the T2 constellation and LDPC rate
        int      fm;                                 // 1 = FM ATV, 2 = AM ATV session: the symbols are picture lines
        uint64_t in0, null0, drop0, catch0;          // ring totals at key-up
        uint64_t in, nulls, drops, catchups;         // deltas at unkey
        uint32_t syms, underruns, clips, hdr_err, seq_err;
        double   pl_sum, backlog_max_ms;
        int      pl_n, pl_max, cur_mux;
    } sess;

    // WebSocket (/ws/tx) ingest telemetry
    uint64_t ws_sessions;
    uint64_t ws_bytes;
    uint64_t ws_frames;
    int      ws_active;
    int      ws_remux_active;
    int      ws_remux_exits;
    int      ws_last_muxrate;

    // Auth rate-limiting & connection caps
    DvbtRateTable pair_rl;
    int           rx_proxy_active;

    // Built-in SNTP time sync (persisted in /boot/dvbt/ntp.json, default pool.ntp.org)
    int           ntp_enabled;
    char          ntp_server[96];
    int           ntp_synced;
    long long     ntp_last_sync;
    char          ntp_status[128];
} TxDaemon;

// Per-transmission summary. sess_begin_locked runs with d->lock held, at key-up; sess_end runs before
// the FPGA core is disabled (its counters reset with it); sess_sample runs once a second in the ingest thread.
static void sess_begin_locked(TxDaemon* d, double freq, int mod_c, int fec_c, int gi) {
    memset(&d->sess, 0, sizeof(d->sess));
    d->sess.valid = 1; d->sess.active = 1; d->sess.t0 = now_sec();
    d->sess.freq = freq; d->sess.atten = d->atten_db; d->sess.iqg = d->iq_gain_db; d->sess.pl_max = -1;
    d->sess.cur_mux = dvbt_muxrate_bps(d->bw_mhz, fec_c, gi, mod_c);
    d->sess.t2 = g_tx_t2_live;                       // latched just before, at this key-up
    d->sess.fm = g_tx_fm_live;
    snprintf(d->sess.mod, sizeof(d->sess.mod), "%s", d->sess.fm == 2 ? "AM" : d->sess.fm ? "FM" : d->sess.t2 ? t2_mod_str(g_t2_mod) : mod_code_to_str(mod_c));
    snprintf(d->sess.fec, sizeof(d->sess.fec), "%s", d->sess.fm ? "" : d->sess.t2 ? t2_cod_str(g_t2_cod) : fec_code_to_str(fec_c));
    snprintf(d->sess.gi, sizeof(d->sess.gi), "%s", d->sess.fm ? "" : gi_sel_to_str(gi));
    pthread_mutex_lock(&d->ring.mtx);
    d->sess.in0 = d->ring.total_in_pkts; d->sess.null0 = d->ring.total_null_pkts;
    d->sess.drop0 = d->ring.total_drops; d->sess.catch0 = d->ring.catchup_drops;
    d->ring.peak_backlog_bytes = d->ring.count * 188 + d->ring.tcp_queued_bytes;
    pthread_mutex_unlock(&d->ring.mtx);
}

static void sess_fill_counters(TxDaemon* d) {   // d->lock held
    int peak_bytes = 0;
    pthread_mutex_lock(&d->ring.mtx);
    d->sess.in = d->ring.total_in_pkts - d->sess.in0;
    d->sess.nulls = d->ring.total_null_pkts - d->sess.null0;
    d->sess.drops = d->ring.total_drops - d->sess.drop0;
    d->sess.catchups = d->ring.catchup_drops - d->sess.catch0;
    peak_bytes = d->ring.peak_backlog_bytes;
    pthread_mutex_unlock(&d->ring.mtx);
    if (d->sess.cur_mux > 0) {
        double pk_ms = (double)peak_bytes * 8000.0 / (double)d->sess.cur_mux;
        if (pk_ms > d->sess.backlog_max_ms) d->sess.backlog_max_ms = pk_ms;
    }
    if (d->fpga && d->fpga->regs) {
        d->sess.syms = tx_fpga_sent(d->fpga);
        d->sess.underruns = tx_fpga_underruns(d->fpga);
        if (d->fpga->cap_ver != 0U) {
            uint32_t ec = d->fpga->regs[TX_REG_ERR_COUNT];
            d->sess.clips = d->fpga->regs[TX_REG_CLIP_COUNT];
            d->sess.hdr_err = ec & 0xFFFFU; d->sess.seq_err = (ec >> 16) & 0xFFFFU;
        }
    }
}

static void sess_end(TxDaemon* d) {
    pthread_mutex_lock(&d->lock);
    if (d->sess.active) {
        sess_fill_counters(d);
        d->sess.t1 = now_sec();
        d->sess.active = 0;
    }
    d->tot_hold_t0 = 0.0;
    pthread_mutex_unlock(&d->lock);
}

static void sess_sample(TxDaemon* d, int payload_pct, int cur_mux) {
    int peak_bytes = 0;
    pthread_mutex_lock(&d->ring.mtx);
    int cur_bytes = d->ring.count * 188 + d->ring.tcp_queued_bytes;
    if (cur_bytes > d->ring.peak_backlog_bytes) d->ring.peak_backlog_bytes = cur_bytes;
    peak_bytes = d->ring.peak_backlog_bytes;
    pthread_mutex_unlock(&d->ring.mtx);
    double backlog = cur_mux > 0 ? (double)peak_bytes * 8000.0 / (double)cur_mux : 0.0;
    pthread_mutex_lock(&d->lock);
    if (d->sess.active) {
        if (payload_pct >= 0) {
            d->sess.pl_sum += payload_pct; d->sess.pl_n++;
            if (payload_pct > d->sess.pl_max) d->sess.pl_max = payload_pct;
        }
        if (backlog > d->sess.backlog_max_ms) d->sess.backlog_max_ms = backlog;
    }
    pthread_mutex_unlock(&d->lock);
}

static void sess_json(TxDaemon* d, char* out, size_t sz) {   // d->lock held
    if (!d->sess.valid) { snprintf(out, sz, "{\"valid\":false}"); return; }
    if (d->sess.active) sess_fill_counters(d);
    double now = now_sec();
    double dur = (d->sess.active ? now : d->sess.t1) - d->sess.t0;
    snprintf(out, sz,
             "{\"valid\":true,\"active\":%s,\"duration_s\":%.1f,\"ended_ago_s\":%.0f,"
             "\"freq_mhz\":%.3f,\"standard\":\"%s\",\"modulation\":\"%s\",\"fec_rate\":\"%s\",\"gi_str\":\"%s\",\"atten_db\":%.1f,\"iq_gain_db\":%.1f,"
             "\"keyup_ms\":%.0f,\"unkey_reason\":\"%s\",\"unkey_ms\":%.0f,"
             "\"in_pkts\":%llu,\"null_pkts\":%llu,\"catchup_drops\":%llu,\"ring_drops\":%llu,"
             "\"payload_avg_pct\":%.0f,\"payload_max_pct\":%d,\"backlog_max_ms\":%.0f,"
             "\"symbols\":%u,\"underruns\":%u,\"clips\":%u,\"clips_per_s\":%.0f,\"hdr_errors\":%u,\"seq_errors\":%u}",
             d->sess.active ? "true" : "false", dur, d->sess.active ? -1.0 : now - d->sess.t1,
             d->sess.freq, tx_std_str(d->sess.fm ? d->sess.fm + 1 : d->sess.t2), d->sess.mod, d->sess.fec, d->sess.gi, d->sess.atten, d->sess.iqg,
             d->keyup_ms, d->sess.active ? "" : (d->unkey_reason[0] ? d->unkey_reason : "none"),
             d->sess.active ? -1.0 : d->last_unkey_ms,
             (unsigned long long)d->sess.in, (unsigned long long)d->sess.nulls,
             (unsigned long long)d->sess.catchups, (unsigned long long)d->sess.drops,
             d->sess.pl_n ? d->sess.pl_sum / d->sess.pl_n : -1.0, d->sess.pl_max, d->sess.backlog_max_ms,
             d->sess.syms, d->sess.underruns, d->sess.clips, dur > 0 ? d->sess.clips / dur : 0.0,
             d->sess.hdr_err, d->sess.seq_err);
}

static TxDaemon g_tx;

// ---- Output tap: the TS exactly as it goes to the modulator, for GET /stream.ts (paired devices) ---------
// One writer (the modulator thread) and lock-free readers that each keep their own position and skip ahead
// when they fall a whole ring behind. Nothing is copied while no client is connected.
#define TAP_PKTS        16384                    // 3.0 MB: 4 s at 6 Mbit/s
#define TAP_BYTES       ((uint64_t)TAP_PKTS * 188u)
#define TAP_MAX_CLIENTS 4
static uint8_t* g_tap_buf = NULL;
static uint64_t g_tap_wr = 0;                    // bytes ever written (atomic)
static int      g_tap_clients = 0;               // atomic
static inline void tap_push(const uint8_t pkt[188]) {
    if (!g_tap_buf || __atomic_load_n(&g_tap_clients, __ATOMIC_RELAXED) <= 0) return;
    uint64_t w = __atomic_load_n(&g_tap_wr, __ATOMIC_RELAXED);
    memcpy(g_tap_buf + (size_t)(w % TAP_BYTES), pkt, 188);
    __atomic_store_n(&g_tap_wr, w + 188, __ATOMIC_RELEASE);
}

// ---- Remote receivers: a feed that is allowed to key the transmitter (feed code further down) -------------
// mux_now_ns() of the last TS payload packet from such a feed; 0 = none yet (atomic)
static int64_t g_feed_key_ns = 0;
static inline int feed_key_recent(double idle_s) {
    int64_t t = __atomic_load_n(&g_feed_key_ns, __ATOMIC_RELAXED);
    return t != 0 && (mux_now_ns() - t) < (int64_t)(idle_s * 1e9);
}

// UDP (:5000) + TCP (:5000) MPEG-TS ingest thread (always listening when running)
static void* net_ingest_thread(void* arg) {
    TxDaemon* d = (TxDaemon*)arg;
    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
    int tfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    if (ufd >= 0) {
        setsockopt(ufd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        int rcvbuf = 2 * 1024 * 1024;
        setsockopt(ufd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        struct sockaddr_in ua = {0};
        ua.sin_family = AF_INET;
        ua.sin_addr.s_addr = INADDR_ANY;
        ua.sin_port = htons((uint16_t)d->udp_port);
        if (bind(ufd, (struct sockaddr*)&ua, sizeof(ua)) < 0) {
            perror("[net_tx] udp bind"); close(ufd); ufd = -1;
        }
    }
    if (tfd >= 0) {
        setsockopt(tfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in ta = {0};
        ta.sin_family = AF_INET;
        ta.sin_addr.s_addr = INADDR_ANY;
        ta.sin_port = htons((uint16_t)d->tcp_port);
        if (bind(tfd, (struct sockaddr*)&ta, sizeof(ta)) < 0 || listen(tfd, 2) < 0) {
            perror("[net_tx] tcp bind/listen"); close(tfd); tfd = -1;
        }
    }

    int tcp_cli = -1;
    int tcp_live = 0;     // client is the local RTMP/browser remuxer: shed nulls to stay live
    uint8_t tcp_acc[188];
    int tcp_acc_len = 0;
    uint8_t udp_buf[4096];
    double pl_t0 = now_sec();
    uint64_t pl_prev_payload = 0, pl_prev_in = 0, pl_prev_catch = 0;
    static uint8_t tcp_tmp[188 * 128];
    static uint8_t batch_pkts[128 * 188];

    while (!g_stop) {
        pthread_mutex_lock(&d->lock);
        int is_on_air = d->on_air;
        int cur_mux = dvbt_muxrate_bps(d->bw_mhz, d->fec_code, d->gi_sel, d->mod_code);
        pthread_mutex_unlock(&d->lock);
        // Ultra-low-latency live TS queue bounds scaled to active DVB-T muxrate:
        //   - TCP: lossless backpressure (~60 ms) locks CBR 1:1 to AD9363A crystal
        //   - UDP: shed incoming PID 0x1FFF null padding (~75 ms) with burst ceiling
        int pkts_per_s   = cur_mux / (188 * 8);
        int tcp_cap      = (pkts_per_s * 60) / 1000;
        if (tcp_cap < 64)   tcp_cap = 64;
        if (tcp_cap > 2048) tcp_cap = 2048;
        int udp_soft_cap = (tcp_cap * 5) / 4;
        int udp_hard_cap = (tcp_cap * 8 > 512) ? (tcp_cap * 8) : 512;
        if (udp_hard_cap > TS_RING_PKTS) udp_hard_cap = TS_RING_PKTS;
        // Live catch-up (local remuxer only): shed null packets only while more than catchup_ms is
        // queued, so the normal frame-by-frame bursts from OBS pass untouched and only a real
        // backlog (the start-up burst, a clock drift) is removed; allow 2x that before falling back
        // to backpressure. catchup_ms = 0 turns it off (plain backpressure, as for external TCP). External
        // TCP senders keep lossless backpressure, which paces an unpaced file sender.
        int catchup_ms = d->catchup_ms;
        int live_on = tcp_live && catchup_ms > 0;
        int catchup_pkts = (int)(((long long)pkts_per_s * catchup_ms) / 1000);
        if (catchup_pkts < 1) catchup_pkts = 1;
        if (catchup_pkts > TS_RING_PKTS / 2) catchup_pkts = TS_RING_PKTS / 2;
        int live_hard_cap = catchup_pkts * 2;
        if (live_hard_cap < 16) live_hard_cap = 16;
        if (live_hard_cap > TS_RING_PKTS) live_hard_cap = TS_RING_PKTS;

        int q = 0;
        if (tcp_cli >= 0) {
            if (ioctl(tcp_cli, FIONREAD, &q) != 0) q = 0;
        }
        pthread_mutex_lock(&d->ring.mtx);
        int rcnt = d->ring.count;
        d->ring.tcp_queued_bytes = q;
        int cur_backlog = rcnt * 188 + q;
        if (cur_backlog > d->ring.peak_backlog_bytes) d->ring.peak_backlog_bytes = cur_backlog;
        uint64_t cur_pl = d->ring.total_payload_pkts;
        uint64_t cur_in = d->ring.total_in_pkts;
        uint64_t cur_ca = d->ring.catchup_drops;
        pthread_mutex_unlock(&d->ring.mtx);

        int poll_tcp = (tcp_cli >= 0) && (!is_on_air || rcnt < (live_on ? live_hard_cap : tcp_cap));

        double pl_now = now_sec();
        if (pl_now - pl_t0 >= 1.0) {
            double dt = pl_now - pl_t0;
            uint64_t d_pl = cur_pl - pl_prev_payload;
            uint64_t d_net = (cur_in - pl_prev_in) + (cur_ca - pl_prev_catch);
            pl_prev_payload = cur_pl;
            pl_prev_in = cur_in;
            pl_prev_catch = cur_ca;
            double cap_pps = (double)cur_mux / (188.0 * 8.0);
            int pct = -1;
            if (d_net > 0 && cap_pps > 0.0) {
                pct = (int)(100.0 * (double)d_pl / (dt * cap_pps) + 0.5);
                if (pct < 0) pct = 0;
            }
            pthread_mutex_lock(&d->ring.mtx);
            d->ring.payload_pct = pct;
            pthread_mutex_unlock(&d->ring.mtx);
            if (is_on_air) sess_sample(d, pct, cur_mux);
            pl_t0 = pl_now;
        }

        struct pollfd pfds[3];
        int nfds = 0;
        int idx_u = -1, idx_t = -1, idx_c = -1;
        if (ufd >= 0) { idx_u = nfds; pfds[nfds].fd = ufd; pfds[nfds++].events = POLLIN; }
        if (tfd >= 0) { idx_t = nfds; pfds[nfds].fd = tfd; pfds[nfds++].events = POLLIN; }
        if (poll_tcp) { idx_c = nfds; pfds[nfds].fd = tcp_cli; pfds[nfds++].events = POLLIN; }

        // 1 ms cadence when TCP is backpressured keeps high-rate 16/64-QAM fed without stalls
        if (poll(pfds, (nfds_t)nfds, (tcp_cli >= 0 && !poll_tcp) ? 1 : 50) <= 0) continue;

        if (idx_u >= 0 && (pfds[idx_u].revents & POLLIN)) {
            int bn = 0;
            int cur_rcnt = ts_ring_count(&d->ring);
            int rpt_payload = 0;   // TS payload packets from the local receiver (repeater input) in this wake-up
            for (int dg = 0; dg < 16; ++dg) {
                struct sockaddr_in src;
                socklen_t srclen = sizeof(src);
                ssize_t n = recvfrom(ufd, udp_buf, sizeof(udp_buf), (dg == 0) ? 0 : MSG_DONTWAIT,
                                     (struct sockaddr*)&src, &srclen);
                if (n <= 0) break;
                int from_rx = (srclen >= (socklen_t)sizeof(src) && src.sin_family == AF_INET &&
                               ntohl(src.sin_addr.s_addr) == INADDR_LOOPBACK);
                for (ssize_t off = 0; off + 188 <= n; ) {
                    if (udp_buf[off] == 0x47) {
                        uint16_t pid = (uint16_t)(((udp_buf[off + 1] & 0x1F) << 8) | udp_buf[off + 2]);
                        if (from_rx && pid != 0x1FFF && rpt_payload++ == 0) {
                            // Repeater input counts as the control heartbeat: the RX daemon forwards to 127.0.0.1
                            // only while it is TS-locked on a received signal, so an unattended repeater keeps its
                            // deadman satisfied while it has something to retransmit (doc/dvbt_repeater.md,
                            // "Deadman and the received signal"). Refreshed before this wake-up's packets reach
                            // the ring, so the key-up they trigger never sees a stale heartbeat.
                            double t = now_sec();
                            pthread_mutex_lock(&d->lock);
                            d->rpt_last_rx_ts = t;
                            if (d->ctrl_hb_required) d->last_ctrl_hb_ts = t;
                            pthread_mutex_unlock(&d->lock);
                        }
                        if (pid == 0x1FFF && (cur_rcnt + bn) >= udp_soft_cap) {
                            off += 188;
                            continue;
                        }
                        memcpy(batch_pkts + (size_t)bn * 188, &udp_buf[off], 188);
                        bn++;
                        if (bn >= 128) {
                            ts_ring_push_batch_capped(&d->ring, batch_pkts, bn, udp_hard_cap, is_on_air);
                            cur_rcnt = ts_ring_count(&d->ring);
                            bn = 0;
                        }
                        off += 188;
                    } else {
                        off++;
                    }
                }
            }
            if (bn > 0) {
                ts_ring_push_batch_capped(&d->ring, batch_pkts, bn, udp_hard_cap, is_on_air);
            }
        }
        if (idx_t >= 0 && (pfds[idx_t].revents & POLLIN)) {
            int c = accept(tfd, NULL, NULL);
            if (c >= 0) {
                if (tcp_cli >= 0) close(tcp_cli);
                int nd = 1;
                setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
                struct sockaddr_in pa;
                socklen_t pl = sizeof(pa);
                tcp_live = (getpeername(c, (struct sockaddr*)&pa, &pl) == 0 &&
                            pa.sin_family == AF_INET &&
                            ntohl(pa.sin_addr.s_addr) == INADDR_LOOPBACK);
                if (!tcp_live) {
                    // Backpressure mode: keep the kernel queue to ~60 ms of mux so it can't hide a backlog
                    int rb = (int)(((long long)cur_mux / 8) * 60 / 1000 / 2); // kernel doubles it
                    if (rb < 4096) rb = 4096;
                    setsockopt(c, SOL_SOCKET, SO_RCVBUF, &rb, sizeof(rb));
                }
                tcp_cli = c;
                tcp_acc_len = 0;
                pthread_mutex_lock(&d->ring.mtx);
                d->ring.tcp_client = 1;
                d->ring.tcp_live = tcp_live;
                pthread_mutex_unlock(&d->ring.mtx);
                fprintf(stderr, "[net_tx] TCP :%d client connected (%s)\n", d->tcp_port,
                        tcp_live ? "local remuxer, live catch-up" : "external, backpressure");
            }
        }
        if (idx_c >= 0 && (pfds[idx_c].revents & (POLLIN | POLLHUP | POLLERR))) {
            // Limit each TCP read to available headroom (at least 32 pkts) so ring stays low-latency
            int cur_cap = live_on ? live_hard_cap : tcp_cap;
            int want_pkts = is_on_air ? (cur_cap - rcnt) : 128;
            if (want_pkts < 32)  want_pkts = 32;
            if (want_pkts > 128) want_pkts = 128;
            ssize_t n = recv(tcp_cli, tcp_tmp, (size_t)want_pkts * 188, 0);
            if (n <= 0) {
                close(tcp_cli);
                tcp_cli = -1;
                tcp_acc_len = 0;
                tcp_live = 0;
                pthread_mutex_lock(&d->ring.mtx);
                if (d->ring.src_from_tcp)
                    d->ring.src_eof = 1;   // TCP source gone: unkey once ring + FEC/DMA drain
                d->ring.tcp_client = 0;
                d->ring.tcp_live = 0;
                d->ring.tcp_queued_bytes = 0;
                pthread_mutex_unlock(&d->ring.mtx);
            } else {
                int bn = 0;
                for (ssize_t i = 0; i < n; ) {
                    if (tcp_acc_len == 0) {
                        if (tcp_tmp[i] != 0x47) { i++; continue; }
                        if (i + 188 <= n) {
                            uint16_t pid = (uint16_t)(((tcp_tmp[i + 1] & 0x1F) << 8) | tcp_tmp[i + 2]);
                            if (live_on && is_on_air && pid == 0x1FFF && ts_ring_count(&d->ring) + bn >= catchup_pkts) {
                                pthread_mutex_lock(&d->ring.mtx);
                                d->ring.catchup_drops++;
                                d->ring.last_rx_time = now_sec();
                                d->ring.src_from_tcp = 1;
                                d->ring.src_eof = 0;
                                pthread_mutex_unlock(&d->ring.mtx);
                            } else {
                                memcpy(batch_pkts + (size_t)bn * 188, &tcp_tmp[i], 188);
                                bn++;
                            }
                            i += 188;
                            if (bn >= 128) {
                                ts_ring_push_batch_capped_src(&d->ring, batch_pkts, bn, TS_RING_PKTS, is_on_air, 1);
                                bn = 0;
                            }
                            continue;
                        }
                    }
                    tcp_acc[tcp_acc_len++] = tcp_tmp[i++];
                    if (tcp_acc_len == 188) {
                        uint16_t pid = (uint16_t)(((tcp_acc[1] & 0x1F) << 8) | tcp_acc[2]);
                        if (live_on && is_on_air && pid == 0x1FFF && ts_ring_count(&d->ring) + bn >= catchup_pkts) {
                            pthread_mutex_lock(&d->ring.mtx);
                            d->ring.catchup_drops++;
                            d->ring.last_rx_time = now_sec();
                            d->ring.src_from_tcp = 1;
                            d->ring.src_eof = 0;
                            pthread_mutex_unlock(&d->ring.mtx);
                        } else {
                            memcpy(batch_pkts + (size_t)bn * 188, tcp_acc, 188);
                            bn++;
                        }
                        tcp_acc_len = 0;
                        if (bn >= 128) {
                            ts_ring_push_batch_capped_src(&d->ring, batch_pkts, bn, TS_RING_PKTS, is_on_air, 1);
                            bn = 0;
                        }
                    }
                }
                if (bn > 0) {
                    ts_ring_push_batch_capped_src(&d->ring, batch_pkts, bn, TS_RING_PKTS, is_on_air, 1);
                }
            }
        }
    }
    if (tcp_cli >= 0) close(tcp_cli);
    if (ufd >= 0) close(ufd);
    if (tfd >= 0) close(tfd);
    return NULL;
}

// Helper: spawn `iio_writedev -b 16384 cf-ad9361-dds-core-lpc voltage0 voltage1` (zero-underrun DMA blocks)
static int spawn_iio_writer(pid_t* out_pid) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        dup2(pfd[0], STDIN_FILENO);
        close(pfd[0]); close(pfd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        if (g_tx_port_live == 2)
            execlp("iio_writedev", "iio_writedev", "-b", "16384",
                   "cf-ad9361-dds-core-lpc", "voltage2", "voltage3", (char*)NULL);
        else
            execlp("iio_writedev", "iio_writedev", "-b", "16384",
                   "cf-ad9361-dds-core-lpc", "voltage0", "voltage1", (char*)NULL);
        _exit(127);
    }
    close(pfd[0]);
#ifdef F_SETPIPE_SZ
    (void)fcntl(pfd[1], F_SETPIPE_SZ, 131072);
#endif
    *out_pid = pid;
    return pfd[1];
}

static void stop_iio_writer(int* wfd, pid_t* pid) {
    if (*pid > 0) kill(*pid, SIGTERM);
    if (*wfd >= 0) { close(*wfd); *wfd = -1; }
    if (*pid > 0) {
        int st = 0;
        for (int i = 0; i < 20; ++i) {
            if (waitpid(*pid, &st, WNOHANG) == *pid) { *pid = -1; return; }
            struct timespec ts = {0, 10000000L}; // 10 ms
            nanosleep(&ts, NULL);
        }
        kill(*pid, SIGKILL);
        waitpid(*pid, &st, 0);
        *pid = -1;
    }
}

#define NETMODE_HOLD_SEC   4200   // netmode ends this long (1 h 10 min) after its last netmode API call
#define NETMODE_SAFETY_SEC 5400   // deadman and TOT are at least this long while in netmode (1 h 30 min)

// Effective timers: the configured ones, raised to NETMODE_SAFETY_SEC while in netmode (0 = off stays
// off). The configured values are never overwritten, so leaving netmode restores them by itself.
static int tx_eff_deadman_sec_locked(const TxDaemon* d) {
    if (d->netmode && d->deadman_sec > 0 && d->deadman_sec < NETMODE_SAFETY_SEC) return NETMODE_SAFETY_SEC;
    return d->deadman_sec;
}

static int tx_eff_tot_sec_locked(const TxDaemon* d) {
    if (d->netmode && d->max_tx_sec > 0 && d->max_tx_sec < NETMODE_SAFETY_SEC) return NETMODE_SAFETY_SEC;
    return d->max_tx_sec;
}

// Seconds the TOT has counted so far: from key-up, or from the last operating-mode change if later
static double tx_tot_elapsed_locked(const TxDaemon* d, double now) {
    if (!(d->on_air && d->sess.active && d->sess.t0 > 0.0)) return 0.0;
    double t0 = d->tot_hold_t0 > 0.0 ? d->tot_hold_t0 : d->sess.t0;
    double ref = t0 > d->tot_ref_t ? t0 : d->tot_ref_t;
    double e = now - ref;
    return e > 0.0 ? e : 0.0;
}

// Remaining TOT seconds while on air, -1 when not counting
static double tx_tot_rem_locked(const TxDaemon* d, double now) {
    int tot = tx_eff_tot_sec_locked(d);
    if (!d->on_air || tot <= 0) return -1.0;
    double r = (double)tot - tx_tot_elapsed_locked(d, now);
    return r > 0.0 ? r : 0.0;
}

// Leave netmode (caller holds d->lock): back to repeater-mode keying with the configured timers. The TOT
// and the deadman restart from now, so a carrier that is still up on a received signal gets the full
// repeater-mode TOT, and a controller has one deadman period to send its next heartbeat.
static void netmode_leave_locked(TxDaemon* d, const char* why) {
    if (!d->netmode) return;
    double now = now_sec();
    d->netmode = 0;
    d->tot_ref_t = now;
    if (d->last_ctrl_hb_ts > 0.0) d->last_ctrl_hb_ts = now;
    snprintf(d->netmode_end, sizeof(d->netmode_end), "%s", why);
}

// Returns 0 = OK, 1 = deadman tripped (control session dropped), 2 = max TX TOT reached.
// The deadman only counts while the carrier is up: armed standby (muted, LO off) radiates nothing, so an
// unattended repeater waiting for a signal is never disarmed. A source that keys up with a stale heartbeat
// (no controller, and not the local receiver's repeat feed, which refreshes it) trips on its first check.
// Caller must hold d->lock.
static int tx_safety_check_locked(const TxDaemon* d, int* out_limit_sec) {
    double now = now_sec();
    int eff_dm = tx_eff_deadman_sec_locked(d);
    if (d->on_air && d->ctrl_hb_required && eff_dm > 0 && d->last_ctrl_hb_ts > 0.0) {
        if ((now - d->last_ctrl_hb_ts) > (double)eff_dm) {
            if (out_limit_sec) *out_limit_sec = eff_dm;
            return 1;
        }
    }
    int eff_tot = tx_eff_tot_sec_locked(d);
    if (d->on_air && d->sess.active && eff_tot > 0 && d->sess.t0 > 0.0) {
        if (tx_tot_elapsed_locked(d, now) >= (double)eff_tot) {
            if (out_limit_sec) *out_limit_sec = eff_tot;
            return 2;
        }
    }
    return 0;
}

static TxStallWd g_tx_wd;        // signal watchdog (dvbt_tx_wd.h), modulator thread only

static int tx_stalled(const TxDaemon* d) {
    return d->fpga && d->fpga->regs && tx_stall_check(&g_tx_wd, tx_fpga_sent(d->fpga), now_sec());
}

static int write_all_checked(int fd, const void* buf, size_t len, TxDaemon* d) {
    const uint8_t* p = (const uint8_t*)buf;
    while (len > 0 && !g_stop) {
        if (g_emer_inhibit || access("/tmp/dvbt_tx_inhibit", F_OK) == 0) {
            rf_tx_mute();
            pthread_mutex_lock(&d->lock);
            d->inhibit = 1;
            d->want_run = 0;
            pthread_mutex_unlock(&d->lock);
            return -2;
        }
        pthread_mutex_lock(&d->lock);
        int keep = d->want_run && !d->inhibit && !d->sdr_disarmed && !d->restart_req;
        int trip = keep ? tx_safety_check_locked(d, NULL) : 0;
        pthread_mutex_unlock(&d->lock);
        if (!keep) return -2;
        if (trip == 1) return -3; // deadman
        if (trip == 2) return -4; // TOT
        if (tx_stalled(d)) return -5;
        ptt_keep();

        struct pollfd pfd = {.fd = fd, .events = POLLOUT};
        int pr = poll(&pfd, 1, 50);
        if (pr == 0) continue; // re-check stop/inhibit/deadman every 50 ms!
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;

        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return (len == 0) ? 0 : -1;
}

static int tx_dma_push_checked(IioDma* dma, const void* buf, uint32_t len, TxDaemon* d) {
    while (!g_stop) {
        if (g_emer_inhibit || access("/tmp/dvbt_tx_inhibit", F_OK) == 0) {
            rf_tx_mute();
            pthread_mutex_lock(&d->lock);
            d->inhibit = 1;
            d->want_run = 0;
            pthread_mutex_unlock(&d->lock);
            return -2;
        }
        pthread_mutex_lock(&d->lock);
        int keep = d->want_run && !d->inhibit && !d->sdr_disarmed && !d->restart_req;
        int trip = keep ? tx_safety_check_locked(d, NULL) : 0;
        pthread_mutex_unlock(&d->lock);
        if (!keep) return -2;
        if (trip == 1) return -3; // deadman
        if (trip == 2) return -4; // TOT

        ptt_keep();
        int rc = iio_dma_tx_push(dma, buf, len, 50);
        if (rc >= 0 && tx_stalled(d)) return -5;
        if (rc == 0) return 0;
        if (rc == 1) continue; // 50 ms poll timeout — re-check stop/inhibit/deadman
        return -1;
    }
    return -1;
}

#define TX_HOLD_MSG "Stopped: the running input is ignored until it ends or pauses; press Start to transmit"

// End of a transmission, the same for every way off the air: mute, keep the reason, one line in the log for the unkey
// and one for the session. last_rx: time of the last input packet, 0 = not known or cleared by a stop.
static void tx_off_air(TxDaemon* d, const char* why, double last_rx) {
    rf_tx_mute();
    double ms = last_rx > 0.0 ? (now_sec() - last_rx) * 1000.0 : -1.0;
    pthread_mutex_lock(&d->lock);
    snprintf(d->unkey_reason, sizeof(d->unkey_reason), "%s", why);
    d->last_unkey_ms = ms;
    pthread_mutex_unlock(&d->lock);
    pthread_mutex_lock(&d->ring.mtx);
    d->ring.awaiting_first = 1;   // next input starts the key-up timer
    pthread_mutex_unlock(&d->ring.mtx);
    sess_end(d);
    pthread_mutex_lock(&d->lock);
    fprintf(stderr, "[tx] unkey (%s) %.0f ms after last input\n", why, ms);
    fprintf(stderr, "[tx] session: %.1f s, input %llu pkts, nulls added %llu, ring drops %llu, "
            "max TX queue %.0f ms, payload %.0f %%\n",
            d->sess.t1 - d->sess.t0, (unsigned long long)d->sess.in, (unsigned long long)d->sess.nulls,
            (unsigned long long)d->sess.drops, d->sess.backlog_max_ms,
            d->sess.pl_n ? d->sess.pl_sum / d->sess.pl_n : -1.0);
    pthread_mutex_unlock(&d->lock);
    tx_fpga_disable(d->fpga);
}

static void stop_tx_output(int* use_direct_dma, IioDma* dma, int* wfd, pid_t* wpid) {
    if (*use_direct_dma) {
        iio_dma_close(dma);
        *use_direct_dma = 0;
    }
    stop_iio_writer(wfd, wpid);
}

// FM ATV: everything that has arrived goes to the picture decoder. The test card is played at its own speed.
static const char* ffmpeg_bin(void) {
    return access("/usr/bin/ffmpeg_remux", X_OK) == 0 ? "/usr/bin/ffmpeg_remux" :
           access("/boot/dvbt/ffmpeg_remux", X_OK) == 0 ? "/boot/dvbt/ffmpeg_remux" : NULL;
}
static void fm_take_input(TxDaemon* d, FmSrc* fm, AuxCard* card, double card_t0, int64_t* card_slot, int on_air) {
    uint8_t pkt[188];
    if (card) {
        const int64_t due = (int64_t)((now_sec() - card_t0) * FM_TS_BPS / 1504.0);
        while (*card_slot < due) {
            if (aux_card_slot(card, (*card_slot)++, FM_TS_BPS, pkt) != 1) continue;
            fm_src_push(fm, pkt);
            if (on_air) { tap_push(pkt); codec_sniff_pkt(&g_tx_codec, pkt); }
        }
    } else {
        while (ts_ring_pop(&d->ring, pkt)) {
            fm_src_push(fm, pkt);
            if (on_air) { tap_push(pkt); codec_sniff_pkt(&g_tx_codec, pkt); }
        }
    }
    fm_src_pump(fm);
    pthread_mutex_lock(&d->lock);
    g_fm_st.w = fm->in_w; g_fm_st.h = fm->in_h;
    g_fm_st.pics = fm->n_pics; g_fm_st.repeat = fm->n_repeat; g_fm_st.skip = fm->n_skip;
    pthread_mutex_unlock(&d->lock);
}

// Main TX modulator worker thread (feeds 96-word symbols into FPGA via direct IIO MMAP DMA)
static void* tx_mod_thread(void* arg) {
    TxDaemon* d = (TxDaemon*)arg;
    // Elevate modulator to SCHED_FIFO real-time so 14.8 ms direct DMA blocks never underrun
    iio_dma_set_realtime(50);

    static DvbtTxFec fec;
    static Dvbt2Mod t2;               // DVB-T2 modulator, opened at key-up in T2
    int       t2_on = 0;              // this key-up is DVB-T2 (latched)
    uint32_t* t2_batch = NULL;        // one DMA block of symbol-mode words
    uint32_t  t2_blk_words = 0, t2_fill = 0;
    static FmSrc fm;                  // FM ATV: the picture decoder, open from the first input to the unkey
    int       fm_on = 0, fm_open = 0, fm_big = 0;
    FmSet     fm_set = g_fm;
    AmSet     am_set = g_am;
    const char* atv = "FM ATV";
    char      atv_set[80] = "";
    uint32_t* fm_words = NULL;        // one DMA block: a field
    double    fm_card_t0 = 0.0;
    uint8_t null_pkt[188];
    memset(null_pkt, 0xFF, sizeof(null_pkt));
    null_pkt[0] = 0x47; null_pkt[1] = 0x1F; null_pkt[2] = 0xFF; null_pkt[3] = 0x10;

    int wfd = -1;
    pid_t wpid = -1;
    IioDma tx_dma;
    memset(&tx_dma, 0, sizeof(tx_dma));
    tx_dma.fd = -1;
    int use_direct_dma = 0;
    int batch_target = 34;
    FILE* f_ts = NULL;

    // Up to 68 symbols/batch x 304 words/sym (64-QAM) = 82,688 B (static BSS avoids stack bloat)
    static uint32_t batch[68 * DVBT_TX_MAX_SYM_WORDS];
    int batch_syms = 0;
    int cur_sym_words = DVBT_TX_SYM_WORDS;
    uint32_t sym_tmp[2 * DVBT_TX_MAX_SYM_WORDS];
    uint16_t cur_tsid = 435, cur_sid = 435;
    uint8_t  sdt_cc = 0;
    uint8_t  sdt_ver = 0;
    char     last_sdt_call[32] = "";
    int      pkts_since_sdt = 400;
    int      rf_unmuted = 0;
    double   ptt_t0 = 0.0;        // the amplifier was keyed then, 0 = not yet in this transmission
    int      retune_mute_batches = 0;
    int      mux_on = 0;          // mux mode latched at key-up
    int64_t  mux_t0 = 0, mux_k = 0;  // CBR slot clock: slot k leaves at mux_t0 + k * 1504 / muxrate
    int64_t  mux_hold_ns = 0;     // narrow channels: how far ahead of the air the packets are taken (mux_set_hold)
    static AuxCard tx_card;       // the test card file, played at its own speed (dvbt_aux.h)
    int      card_on = 0;         // it could be loaded; else the file goes out packet by packet (f_ts)
    int64_t  card_slot = 0;       // output packets since key-up
    uint32_t und_win_base = 0;
    double   und_win_t0 = 0.0;
    int      stall_n = 0;         // restarts by the signal watchdog since stall_t0
    double   stall_t0 = 0.0;
    int      emer_logged = 0;
    int      mux_ovl_logged = 0;  // an overload episode of the main program is in the access log
    uint64_t mux_ovl_drops0 = 0;

    while (!g_stop) {
        // Out-of-band emergency stop: SIGUSR1 or `touch /tmp/dvbt_tx_inhibit`
        if (g_emer_inhibit || access("/tmp/dvbt_tx_inhibit", F_OK) == 0) {
            pthread_mutex_lock(&d->lock);
            int is_disarmed = d->sdr_disarmed;
            int need_mute = (!is_disarmed && (g_emer_inhibit || !emer_logged)) || d->on_air || use_direct_dma || wfd >= 0;
            g_emer_inhibit = 0;
            d->inhibit = 1;
            d->want_run = 0;
            d->auto_key = 0;
            d->restart_req = 0;
            if (!is_disarmed) {
                snprintf(d->status_msg, sizeof(d->status_msg), "EMERGENCY TX INHIBIT (muted)");
            }
            pthread_mutex_unlock(&d->lock);
            if (need_mute) rf_tx_mute();
            if (!emer_logged) {
                dvbt_access_log("local", "system", "system", "EMERGENCY_INHIBIT", "Out-of-band SIGUSR1 or /tmp/dvbt_tx_inhibit");
                emer_logged = 1;
            }
        } else {
            emer_logged = 0;
        }

        pthread_mutex_lock(&d->lock);
        // TX INHIBIT stops the FM radio of the AllStar node too. It is a program of its own and looks for this file.
        if (g_radio_fm && d->inhibit) {
            int fd = open("/tmp/dvbt_tx_inhibit", O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
            if (fd >= 0) close(fd);
        }
        d->keying = 0;       // a key-up that did not get to on_air
        int was_netmode = d->netmode;
        int disarmed = d->sdr_disarmed;
        int want = d->want_run && !d->inhibit && !disarmed;
        int safety_limit = 0;
        int safety_trip = want ? tx_safety_check_locked(d, &safety_limit) : 0;
        if (safety_trip != 0) {
            // Control-link deadman's switch or Max TX TOT tripped: disarm completely so a hung stream cannot re-key!
            d->want_run = 0;
            d->auto_key = 0;
            d->ctrl_hb_required = 0;
            d->safety_tripped = safety_trip;
            want = 0;
            netmode_leave_locked(d, "safety");
        }
        // Netmode: ends by itself NETMODE_HOLD_SEC after its last netmode API call (back to repeater mode),
        // and with anything that stops the transmitter (stop, inhibit, disarm, a safety trip)
        char netmode_ended[16] = "";
        if (d->netmode) {
            if (!want) netmode_leave_locked(d, d->inhibit ? "inhibit" : "stop");
            else if (now_sec() >= d->netmode_until) netmode_leave_locked(d, "expired");
        }
        if (was_netmode && !d->netmode) snprintf(netmode_ended, sizeof(netmode_ended), "%s", d->netmode_end);
        int netmode = d->netmode;
        double prekey_until = want ? d->prekey_until : 0.0;
        uint64_t prekey_in0 = d->prekey_in0;
        int restart = d->restart_req;
        if (restart) d->restart_req = 0;
        int do_retune = d->retune_req;
        if (do_retune) d->retune_req = 0;
        double hold_t = d->stop_hold_t;
        int vox  = d->auto_key;
        int is_file = (strcmp(d->source, "file") == 0);
        double freq = d->freq_mhz;
        double bw   = d->bw_mhz;
        int fec_c   = d->fec_code;
        int gi      = d->gi_sel;
        int mod_c   = d->mod_code;
        uint16_t gn = d->tx_gain_q12;
        char fpath[256];
        strncpy(fpath, d->ts_file, sizeof(fpath) - 1);
        fpath[sizeof(fpath) - 1] = '\0';
        pthread_mutex_unlock(&d->lock);
        if (netmode_ended[0]) {
            char dt[96];
            snprintf(dt, sizeof(dt), "Netmode ended (%s): back to repeater mode", netmode_ended);
            dvbt_access_log("local", "system", "system", "NETMODE_END", dt);
            fprintf(stderr, "[tx] %s\n", dt);
        }
        {   // mux mode: the main program does not fit in the output (packets are being dropped). One log
            // entry when it starts and one when it ends, so an unattended repeater leaves a trace.
            double ovl_s = 0.0;
            uint64_t ovf = 0;
            int ovl = mux_on && mux_overload_get(&g_mux, 0, &ovl_s, &ovf);
            if (ovl && !mux_ovl_logged) {
                char dt[160];
                snprintf(dt, sizeof(dt), "Input does not fit in the output (%d kbit/s): dropping packets for %.0f s, %llu so far",
                         dvbt_muxrate_bps(bw, fec_c, gi, mod_c) / 1000, ovl_s, (unsigned long long)(ovf - mux_ovl_drops0));
                dvbt_access_log("local", "system", "system", "MUX_OVERLOAD", dt);
                fprintf(stderr, "[mux] %s\n", dt);
                mux_ovl_logged = 1;
            } else if (!ovl && mux_ovl_logged) {
                char dt[128];
                snprintf(dt, sizeof(dt), "Overload ended: %llu packets dropped", (unsigned long long)(ovf - mux_ovl_drops0));
                dvbt_access_log("local", "system", "system", "MUX_OVERLOAD_END", dt);
                fprintf(stderr, "[mux] %s\n", dt);
                mux_ovl_logged = 0;
            }
            if (!mux_ovl_logged) mux_ovl_drops0 = ovf;
        }
        if (safety_trip != 0) {
            ts_ring_reset_vox(&d->ring);
            char dt[128];
            if (safety_trip == 1) {
                snprintf(dt, sizeof(dt), "Control/browser session lost (>%ds deadman timeout) — TX muted & disarmed", safety_limit);
                dvbt_access_log("local", "system", "system", "TX_DEADMAN_MUTE", dt);
            } else {
                snprintf(dt, sizeof(dt), "Max TX time-out timer reached (%ds) — TX muted & disarmed", safety_limit);
                dvbt_access_log("local", "system", "system", "TX_TOT_MUTE", dt);
            }
        }

        // Check incoming-stream auto-key trigger if armed on RTMP/UDP/TCP.
        // Unkey when the source has been silent for unkey_idle_ms, or once a TCP
        // source closes (RTMP publisher gone) and ring + FEC interleaver + queued DMA blocks drain.
        static int eof_drain_batches = 0;
        int out_open = (use_direct_dma && tx_dma.fd >= 0) || (wfd >= 0);
        int eof_draining_now = 0;
        int should_key = 0;
        const char* unkey_why = "stop";
        double last_rx = 0.0;
        if (!want) {
            unkey_why = (safety_trip == 1) ? "deadman" :
                        (safety_trip == 2) ? "tot" :
                        disarmed ? "disarm" : (d->inhibit ? "inhibit" : "stop");
            eof_drain_batches = 0;
        } else if (freq < 70.0 || freq > 6000.0) {
            unkey_why = "no_freq";
            eof_drain_batches = 0;
        } else if (is_file || !vox) {
            should_key = 1;
            eof_drain_batches = 0;
        } else if (netmode) {
            // Netmode: keyed with or without a received signal (the multiplexer sends the tables, the aux
            // input / test card, and the input whenever it is there)
            should_key = 1;
            eof_drain_batches = 0;
        } else if (hold_t > 0.0) {
            // Stopped by the operator: stay off the air while the input that was running goes on. Once it has ended
            // or paused the board is armed as before, and the next input keys it. /api/tx/start and netmode end the hold.
            double idle_s = (d->unkey_idle_ms > 0 ? d->unkey_idle_ms : 2000) / 1000.0;
            pthread_mutex_lock(&d->ring.mtx);
            double quiet_t = d->ring.last_rx_time > hold_t ? d->ring.last_rx_time : hold_t;
            int ended = d->ring.src_eof || now_sec() - quiet_t >= idle_s;
            d->ring.rd = d->ring.wr = d->ring.count = 0;
            pthread_mutex_unlock(&d->ring.mtx);
            if (ended && !feed_key_recent(idle_s)) {
                pthread_mutex_lock(&d->lock);
                if (d->stop_hold_t == hold_t) { d->stop_hold_t = 0.0; ts_ring_reset_vox(&d->ring); }
                pthread_mutex_unlock(&d->lock);
            }
            eof_drain_batches = 0;
        } else {
            // in mux mode the ring is moved into the main source's mux queue every batch: the source is
            // drained only when that queue is empty too (read before the ring lock: no nested locking)
            int mux_main_q = 0;
            if (mux_on) {
                pthread_mutex_lock(&g_mux.src[0].lock);
                mux_main_q = g_mux.src[0].q_count;
                pthread_mutex_unlock(&g_mux.src[0].lock);
            }
            pthread_mutex_lock(&d->ring.mtx);
            double idle_s = (d->unkey_idle_ms > 0 ? d->unkey_idle_ms : 2000) / 1000.0;
            last_rx = d->ring.last_rx_time;
            double age = now_sec() - last_rx;
            int eof_empty = d->ring.src_eof && d->ring.count == 0 && mux_main_q == 0;
            int eof_drained = 0;
            if (eof_empty) {
                // Flush the 12-pkt Forney interleaver + 3 queued DMA blocks (~60 ms) before muting
                if (out_open && age < idle_s && eof_drain_batches < 4) {
                    eof_draining_now = 1;
                } else {
                    eof_drained = 1;
                    eof_drain_batches = 0;
                }
            } else {
                eof_drain_batches = 0;
            }
            int has_data = (d->ring.total_in_pkts > 0) && (age < idle_s) && !eof_drained;
            // Pre-key: right after /api/tx/start, before any input has arrived, key up anyway
            // (the TX loop sends null packets + SDT while the ring is empty)
            int prekey = (d->ring.total_in_pkts == prekey_in0) && (now_sec() < prekey_until);
            // Pre-keyed: 100 ms after the input starts, drop its start-up burst down to the pre-roll,
            // as a normal key-up does (otherwise the burst stays in the ring as added latency)
            if (d->keyup_prekey && d->prekey_trim_t >= 0.0 && d->ring.total_in_pkts != prekey_in0) {
                if (d->prekey_trim_t == 0.0) {
                    d->prekey_trim_t = now_sec() + 0.1;
                } else if (now_sec() >= d->prekey_trim_t) {
                    int n0 = d->ring.count, keep = d->prekey_keep_pkts > 0 ? d->prekey_keep_pkts : 44;
                    while (d->ring.count > keep) {
                        d->ring.rd = (d->ring.rd + 1) % TS_RING_PKTS;
                        d->ring.count--;
                    }
                    d->prekey_trim_t = -1.0;
                    fprintf(stderr, "[tx] pre-key: input started, start-up burst %d pkts, kept %d\n",
                            n0, d->ring.count);
                }
            }
            pthread_mutex_unlock(&d->ring.mtx);
            should_key = has_data || prekey;
            if (!should_key && g_tx_standard < 2 && feed_key_recent(idle_s)) {
                // A remote receiver that is allowed to key has a signal (doc/dvbt_repeater.md, "Remote
                // receivers"): its program is a service of the multiplex, so this needs mux mode.
                pthread_mutex_lock(&g_mux.lock);
                int mux_cfg_on = g_mux.enabled;
                pthread_mutex_unlock(&g_mux.lock);
                if (mux_cfg_on) should_key = 1;
            }
            // last_rx_time 0 with input seen before: /api/tx/stop cleared the ring (a stop, not an idle)
            unkey_why = eof_drained ? "eof" : (last_rx <= 0.0 ? "stop" : "idle");
        }
        if (restart && should_key) {
            unkey_why = "restart";
            eof_drain_batches = 0;
        }

        if (!should_key || (restart && out_open)) {
            if (out_open || d->on_air) {
                tx_off_air(d, unkey_why, last_rx);
                stop_tx_output(&use_direct_dma, &tx_dma, &wfd, &wpid);
                out_open = 0;
                if (f_ts) { fclose(f_ts); f_ts = NULL; }
                rf_unmuted = 0;
                pthread_mutex_lock(&d->lock);
                d->on_air = 0;
                snprintf(d->dma_mode, sizeof(d->dma_mode), "idle");
                d->dma_block_syms = 0;
                snprintf(d->status_msg, sizeof(d->status_msg),
                         d->sdr_disarmed ? (g_radio_fm ? "Radio in use by the AllStar node (FM)" : "SDR Disarmed — External SDR / Raw IQ Bypass") :
                         d->inhibit ? "TX INHIBITED (muted)" :
                         (d->safety_tripped == 1) ? "Auto-muted: browser/control session lost (deadman timeout)" :
                         (d->safety_tripped == 2) ? "Auto-muted: max TX time-out timer reached" :
                         (freq < 70.0 || freq > 6000.0) ? "Standby — set TX frequency (70–6000 MHz) to transmit" :
                         (want && vox && hold_t > 0.0) ? TX_HOLD_MSG :
                         (want && vox ? "Standby (Armed) — waiting for RTMP :1935 / UDP :5000 / TCP :5000..." : "Idle (TX muted)"));
                pthread_mutex_unlock(&d->lock);
            } else if (safety_trip != 0) {
                pthread_mutex_lock(&d->lock);
                snprintf(d->unkey_reason, sizeof(d->unkey_reason), "%s", safety_trip == 1 ? "deadman" : "tot");
                snprintf(d->status_msg, sizeof(d->status_msg),
                         safety_trip == 1
                             ? "Disarmed: browser/control session lost (deadman timeout)"
                             : "Disarmed: max TX time-out timer reached");
                pthread_mutex_unlock(&d->lock);
            } else if (!should_key && want && (freq < 70.0 || freq > 6000.0)) {
                pthread_mutex_lock(&d->lock);
                snprintf(d->status_msg, sizeof(d->status_msg),
                         "Standby — set TX frequency (70–6000 MHz) to transmit");
                pthread_mutex_unlock(&d->lock);
            } else if (!should_key && want && vox) {
                pthread_mutex_lock(&d->lock);
                snprintf(d->status_msg, sizeof(d->status_msg), "%s", hold_t > 0.0 ? TX_HOLD_MSG :
                         "Standby (Armed) — waiting for RTMP :1935 / UDP :5000 / TCP :5000...");
                pthread_mutex_unlock(&d->lock);
            }
            if (!should_key && (fm_open || fm_big)) {
                if (fm_open) fm_src_close(&fm);
                if (f_ts) { fclose(f_ts); f_ts = NULL; }
                fm_open = fm_big = 0;
                pthread_mutex_lock(&d->lock);
                memset(&g_fm_st, 0, sizeof(g_fm_st));
                pthread_mutex_unlock(&d->lock);
            }
            if (!should_key) {
                // every way off the air ends here (stop, deadman, time-out, underrun, end of input)
                if (!disarmed) rf_tx_restore_duplex_clock();
                struct timespec slp = {0, 50000000L}; // 50 ms
                nanosleep(&slp, NULL);
                continue;
            }
        }

        if (restart && !out_open) {              // other settings or another source
            if (fm_open) fm_src_close(&fm);
            if ((fm_open || fm_big) && f_ts) { fclose(f_ts); f_ts = NULL; }
            fm_open = fm_big = 0;
        }

        // Transition OFF -> ON AIR (no bare carrier: stay muted until FPGA confirms modulation!)
        if (!out_open) {
            // From here to on_air the settings are in use: /api/tx/standard is refused as it is on the air. What changed
            // since they were read above is taken now.
            pthread_mutex_lock(&d->lock);
            d->keying = 1;
            freq = d->freq_mhz;
            bw = d->bw_mhz;
            fec_c = d->fec_code;
            gi = d->gi_sel;
            mod_c = d->mod_code;
            fm_on = g_tx_standard >= 2 ? g_tx_standard - 1 : 0;       // 1 = FM ATV, 2 = AM ATV
            if (fm_on) { fm_set = g_fm; am_set = g_am; }
            pthread_mutex_unlock(&d->lock);
            if (freq < 70.0 || freq > 6000.0) continue;
            if (fm_on == 2) {
                fm_set.pal = am_set.pal;
                atv = "AM ATV";
                snprintf(atv_set, sizeof(atv_set), "%s, %s, %s", am_set.pal ? "PAL" : "NTSC", am_set.dsb ? "both sidebands" : "vestigial sideband", am_set.sound ? "with sound" : "no sound");
            } else if (fm_on) {
                atv = "FM ATV";
                snprintf(atv_set, sizeof(atv_set), "%s, %.3g MHz deviation, sound %.3g MHz", fm_set.pal ? "PAL" : "NTSC", fm_set.dev_mhz, fm_set.sound_mhz);
            }
            if (fm_open && (!fm_on || fm.pal != fm_set.pal)) {
                fm_src_close(&fm);
                fm_open = 0;
                if (f_ts) { fclose(f_ts); f_ts = NULL; }
            }
            // FM ATV: the board decodes the pictures. It keys when the first ones are there, and not at all when they
            // are too large for it. Without any input (pre-key, netmode, manual start) it sends colour bars.
            if (fm_on) {
                char why[200] = "";
                const char* bin = ffmpeg_bin();
                int fatal = 1, st = FM_WAIT;
                if (!(fm_on == 2 ? tx_fpga_has_am(d->fpga) : tx_fpga_has_fm(d->fpga))) snprintf(why, sizeof(why), "Error: this FPGA bitstream has no %s transmitter; update the bitstream", atv);
                else if (!bin) snprintf(why, sizeof(why), "Error: %s needs ffmpeg on the board", atv);
                else if (!fm_open && !fm_big && fm_src_open(&fm, bin, fm_set.pal) != 0) snprintf(why, sizeof(why), "Error: not enough memory for %s", atv);
                else {
                    if (!fm_big) fm_open = 1;
                    if (is_file && !f_ts && !fm_big) {
                        char used[540];
                        f_ts = fopen(fpath, "rb");
                        if (!f_ts) snprintf(why, sizeof(why), "Error: cannot open %.120s", fpath);
                        else if (aux_card_load_fit(&tx_card, fpath, FM_TS_BPS, used, sizeof(used)) != 0)
                            snprintf(why, sizeof(why), "Error: this test card cannot be played in %s (more than %d Mbit/s, or damaged)", atv, FM_TS_BPS / 1000000);
                        card_slot = 0;
                        fm_card_t0 = now_sec();
                    }
                    if (!why[0]) {
                        fatal = 0;
                        if (fm_big) ts_ring_trim_newest(&d->ring, 0);
                        else { fm_take_input(d, &fm, is_file ? &tx_card : NULL, fm_card_t0, &card_slot, 0); st = fm_src_state(&fm); }
                        if (st == FM_TOO_BIG) {
                            fprintf(stderr, "[fm] input %dx%d is too large: not transmitted\n", fm.in_w, fm.in_h);
                            fm_src_close(&fm);               // no processor time for it; looked at again after a pause in the input
                            fm_open = 0;
                            fm_big = 1;
                            pthread_mutex_lock(&d->lock);
                            g_fm_st.too_big = 1;
                            pthread_mutex_unlock(&d->lock);
                        }
                        pthread_mutex_lock(&d->ring.mtx);
                        int live = is_file || now_sec() - d->ring.last_rx_time < 2.0;
                        pthread_mutex_unlock(&d->ring.mtx);
                        if (fm_big) snprintf(why, sizeof(why), "%s: the pictures of the input are too large (%dx%d); send 720x%d", atv, g_fm_st.w, g_fm_st.h, fm_set.pal ? 576 : 480);
                        else if (st != FM_READY && live) snprintf(why, sizeof(why), "%s: waiting for the first picture of the input", atv);
                    }
                }
                if (why[0]) {
                    if (fatal) {
                        if (fm_open) fm_src_close(&fm);
                        fm_open = 0;
                        if (f_ts) { fclose(f_ts); f_ts = NULL; }
                        rf_tx_restore_duplex_clock();
                    }
                    pthread_mutex_lock(&d->lock);
                    if (fatal) d->want_run = 0;
                    d->keying = 0;
                    snprintf(d->status_msg, sizeof(d->status_msg), "%.159s", why);
                    pthread_mutex_unlock(&d->lock);
                    struct timespec slp = {0, fm_big ? 50000000L : 5000000L};
                    nanosleep(&slp, NULL);
                    continue;
                }
                if (!fm_words) fm_words = (uint32_t*)malloc(fm_field_words(1) * sizeof(uint32_t));
                if (!fm_words) continue;
            }
            // 3..8 MHz run the FPGA core at 1x (one iq_clk per output sample). Bitstreams without
            // CAP_VER bit 5 cannot sustain that rate (IFFT pipeline too shallow): they underrun
            // and auto-mute at once, so refuse with a clear reason instead of keying up.
            if (!fm_on && d->fpga && d->fpga->regs && !dvbt_bw_uses_interp3(bw) && !(d->fpga->cap_ver & 0x20U)) {
                rf_tx_restore_duplex_clock();
                pthread_mutex_lock(&d->lock);
                d->want_run = 0;
                snprintf(d->status_msg, sizeof(d->status_msg),
                         "Error: this FPGA bitstream cannot transmit %.0f MHz (only 1-2 MHz); update the bitstream", bw);
                pthread_mutex_unlock(&d->lock);
                continue;
            }
            // DVB-T2: the bitstream must have the symbol mode, and the settings must make a valid frame
            t2_on = (g_tx_standard == 1);
            if (t2_on) {
                dvbt2_cfg_t t2c;
                int t2rc = !tx_fpga_has_t2(d->fpga) ? -9 : !t2_bw_live(bw) ? -10 : t2_cfg_for(bw, gi, &t2c);
                if (t2rc == 0) {
                    t2c.frequency = (uint32_t)(freq * 1e6 + 0.5);
                    dvbt2_mod_close(&t2);
                    t2rc = dvbt2_mod_open(&t2, &t2c);
                }
                if (t2rc == 0) {
                    // DMA blocks of about 10 ms, a whole number of 16 words; 8 of them queue more than one T2 frame burst
                    double wps = dvbt2_mod_fs_hz(bw) * (double)t2.frame_words / (double)dvbt2_mod_cfg_frame_samples(&t2c);
                    uint32_t bw_words = ((uint32_t)(wps * 0.010) + 15U) & ~15U;
                    if (bw_words < 4096U) bw_words = 4096U;
                    uint32_t* nb = (uint32_t*)realloc(t2_batch, (size_t)bw_words * sizeof(uint32_t));
                    if (nb) { t2_batch = nb; t2_blk_words = bw_words; t2_fill = 0; } else t2rc = -4;
                }
                if (t2rc != 0) {
                    rf_tx_restore_duplex_clock();
                    pthread_mutex_lock(&d->lock);
                    d->want_run = 0;
                    if (t2rc == -9)
                        snprintf(d->status_msg, sizeof(d->status_msg), "Error: this FPGA bitstream has no DVB-T2 mode; update the bitstream");
                    else if (t2rc == -10)
                        snprintf(d->status_msg, sizeof(d->status_msg), "Error: DVB-T2 at %.3g MHz is not possible with this board and bitstream", bw);
                    else
                        snprintf(d->status_msg, sizeof(d->status_msg), "Error: DVB-T2 mode not usable (%s %s GI %s, code %d)",
                                 t2_mod_str(g_t2_mod), t2_cod_str(g_t2_cod), gi_sel_to_str(gi), t2rc);
                    pthread_mutex_unlock(&d->lock);
                    continue;
                }
            }
            pthread_mutex_lock(&d->ring.mtx);
            d->keyup_prekey = !is_file && vox && (d->ring.total_in_pkts == prekey_in0) && (now_sec() < prekey_until);
            d->prekey_trim_t = 0.0;
            d->keyup_t0 = (!is_file && vox && !d->keyup_prekey && d->ring.first_rx_time > 0.0)
                          ? d->ring.first_rx_time : now_sec();
            pthread_mutex_unlock(&d->ring.mtx);
            if (fm_on) {
                // the input is with the decoder already
            } else if (is_file) {
                f_ts = fopen(fpath, "rb");
                if (!f_ts) {
                    pthread_mutex_lock(&d->lock);
                    d->want_run = 0;
                    snprintf(d->status_msg, sizeof(d->status_msg), "Error: cannot open %.120s", fpath);
                    pthread_mutex_unlock(&d->lock);
                    continue;
                }
                // Play the card at its own speed, in a version that fits this mode. Without that a card that is
                // bigger than the channel plays too slowly, and its PCRs are wrong in every other channel.
                char used[540];
                int net = dvbt_muxrate_bps(bw, fec_c, gi, mod_c);
                int crc = aux_card_load_fit(&tx_card, fpath, net, used, sizeof(used));
                card_on = (crc >= 0);
                card_slot = 0;
                pthread_mutex_lock(&g_mux.lock);
                int mux_cfg = g_mux.enabled;
                pthread_mutex_unlock(&g_mux.lock);
                if (crc == 1 && !mux_cfg) {
                    fclose(f_ts); f_ts = NULL;
                    rf_tx_restore_duplex_clock();
                    pthread_mutex_lock(&d->lock);
                    d->want_run = 0;
                    snprintf(d->status_msg, sizeof(d->status_msg),
                             "Error: the test card needs %.2f Mbit/s, this mode carries %.2f; use a wider or faster mode or add a smaller card",
                             tx_card.kbps / 1000.0, (double)net / 1e6);
                    pthread_mutex_unlock(&d->lock);
                    fprintf(stderr, "[tx] test card %s: %.0f kbit/s does not fit %d kbit/s\n", fpath, tx_card.kbps, net / 1000);
                    continue;
                }
                if (crc < 0) fprintf(stderr, "[tx] test card %s: not played at its own speed (code %d)\n", fpath, crc);
                else fprintf(stderr, "[tx] test card %s: %.0f of %d kbit/s, loop %.2f s\n", used, tx_card.kbps, net / 1000,
                             (double)tx_card.period27 / 27e6);
            } else {
                // Pre-buffer ~20 ms of TS packets scaled to active muxrate for smooth CBR start
                int cur_mux = dvbt_muxrate_bps(bw, fec_c, gi, mod_c);
                int pre_pkts = ((cur_mux / (188 * 8)) * 20) / 1000;
                if (pre_pkts < 28)  pre_pkts = 28;
                if (pre_pkts > 400) pre_pkts = 400;
                for (int w = 0; w < 10 && !g_stop; ++w) {
                    if (ts_ring_count(&d->ring) >= pre_pkts) break;
                    struct timespec slp = {0, 10000000L}; // 10 ms
                    nanosleep(&slp, NULL);
                }
                // Discard any stale standby backlog before keying
                ts_ring_trim_newest(&d->ring, pre_pkts + 16);
                d->prekey_keep_pkts = pre_pkts + 16;
            }
            cur_sym_words = dvbt_tx_fec_sym_words(mod_c);
            dvbt_tx_fec_init_ex(&fec, fec_c, mod_c);
            batch_syms = 0;
            rf_unmuted = 0;
            retune_mute_batches = 0;
            pthread_mutex_lock(&g_mux.lock);
            mux_on = g_mux.enabled && !fm_on;      // FM ATV carries one program
            pthread_mutex_unlock(&g_mux.lock);
            mux_t0 = 0; mux_k = 0;
            if (mux_on) fprintf(stderr, "[mux] key-up in mux mode (%d services)\n", mux_enabled_count(&g_mux));

            g_ptt_wait = ptt_used();     // nobody sets the level before the amplifier is ready
            ptt_t0 = 0.0;

            // 1. Tune clock/LO while muted BEFORE enabling FPGA so divclk is stable
            g_tx_fm_live = fm_on;
            rf_tx_prepare_muted(freq, bw);

            // 2. Latch the RF port, then enable FPGA TX core (cleanly resets IFFT and loads mod_sel / fec / gi / gain)
            int use_hw_tx_fec = !t2_on && !fm_on && tx_fpga_has_hw_fec(d->fpga);
            g_tx_t2_live = t2_on;
            g_tx_port_live = tx_rf_port_active(d->fpga);
            if (fm_on) {
                if (tx_fpga_enable_fm(d->fpga, &fm_set, fm_on == 2 ? &am_set : NULL) != 0) fprintf(stderr, "[tx_fpga] the %s core does not start\n", atv);
            } else tx_fpga_enable(d->fpga, gi, dvbt_bw_uses_interp3(bw), tx_cic_bits(bw), fec_c, mod_c, gn, use_hw_tx_fec);
            und_win_base = 0;
            und_win_t0 = 0.0;
            memset(&g_tx_wd, 0, sizeof(g_tx_wd));
            // 3. Open direct zero-copy FPGA TX DMA (~15 ms per block across all 1..8 MHz BWs & QPSK/16/64-QAM!)
            static const int gi_samps[4] = { 64, 128, 256, 512 };
            double sym_rate = (bw * (8000000.0 / 7.0)) / (2048.0 + (double)gi_samps[gi & 3]);
            int want_syms = (int)(sym_rate * 0.015 + 0.5);
            if (want_syms < 8)  want_syms = 8;
            if (want_syms > 68) want_syms = 68;
            uint32_t blk_bytes;
            uint32_t dma_blocks = 3;
            if (fm_on) {
                batch_target = fm_set.pal ? 288 : 240;          // lines of a field
                blk_bytes = fm_field_words(fm_set.pal) * (uint32_t)sizeof(uint32_t);
            } else if (t2_on) {
                // DVB-T2 symbol mode: the word stream is cut into blocks wherever they fall
                batch_target = (int)(t2_blk_words / DVBT2_SYMWORD_SYM_WORDS);
                if (batch_target < 1) batch_target = 1;
                blk_bytes = t2_blk_words * (uint32_t)sizeof(uint32_t);
                dma_blocks = 8;
            } else if (use_hw_tx_fec) {
                // HW TX FEC: DMA raw 188B MPEG-TS blocks scaled to ~15 ms/blk across ALL QPSK/16/64-QAM
                // and 1..8 MHz modes (multiple of 16 pkts = 64-byte cache-aligned, 3,008 B .. 48,128 B).
                int net_bps = dvbt_muxrate_bps(bw, fec_c, gi, mod_c);
                int want_pkts = (int)(((double)net_bps / (188.0 * 8.0)) * 0.015 + 0.5);
                want_pkts = ((want_pkts + 15) / 16) * 16;
                if (want_pkts < 16)  want_pkts = 16;
                if (want_pkts > 256) want_pkts = 256;
                batch_target = want_pkts;
                blk_bytes = (uint32_t)(want_pkts * 188);
            } else {
                batch_target = want_syms;
                blk_bytes = (uint32_t)(want_syms * cur_sym_words * (int)sizeof(uint32_t));
            }
            // A narrow channel takes the packets of a T2 frame, or of a DMA block, in one go and up to seconds ahead
            mux_hold_ns = 0;
            if (!fm_on && dvbt_narrow_find(bw)) {
                double burst_s = t2_on ? (double)dvbt2_mod_cfg_frame_samples(&t2.f->cfg) / dvbt2_mod_fs_hz(bw)
                               : use_hw_tx_fec ? (double)batch_target * 1504.0 / (double)dvbt_muxrate_bps(bw, fec_c, gi, mod_c)
                               : (double)batch_target / (dvbt_bw_exact_mhz(bw) * (8000000.0 / 7.0) / (2048.0 + (double)gi_samps[gi & 3]));
                double queued = (double)dma_blocks * (t2_on ? (double)t2_blk_words / (double)t2.frame_words : 1.0);
                mux_hold_ns = (int64_t)(1e9 * (burst_s * (1.0 + queued) + MUX_NB_SI_SLOTS * 1504.0 / (double)dvbt_muxrate_bps(bw, fec_c, gi, mod_c)));
            }
            mux_set_hold(&g_mux, mux_hold_ns);
            if (iio_dma_open_ch(&tx_dma, "cf-ad9361-dds-core-lpc", 1, blk_bytes, dma_blocks,
                                g_tx_port_live == 2 ? 2 : 0) == 0) {
                use_direct_dma = 1;
                out_open = 1;
                if (fm_on) {
                    fprintf(stderr, "[tx_dma] %s line records: %u x %u B/blk, %s\n", atv, tx_dma.num_blocks, tx_dma.block_size, atv_set);
                } else if (t2_on) {
                    fprintf(stderr, "[tx_dma] DVB-T2 symbol mode DMA active: %u x %u B/blk, %s %s, %d+%d symbols and %d FEC blocks per T2 frame, TS %d bit/s\n",
                            tx_dma.num_blocks, tx_dma.block_size, t2_mod_str(t2.f->cfg.plp_mod), t2_cod_str(t2.f->cfg.plp_cod),
                            DVBT2_N_P2, t2.f->cfg.data_symbols, t2.f->cfg.fec_blocks, dvbt_muxrate_bps(bw, fec_c, gi, mod_c));
                } else if (use_hw_tx_fec) {
                    fprintf(stderr, "[tx_dma] FPGA HW-TX-FEC raw 188B TS DMA active: %u x %d pkts (%u B/blk, %s %s)\n",
                            tx_dma.num_blocks, batch_target, tx_dma.block_size, mod_code_to_str(mod_c), fec_code_to_str(fec_c));
                } else {
                    fprintf(stderr, "[tx_dma] Direct zero-copy FPGA TX DMA active: %u x %d syms (%u B/blk, %s %d w/sym)\n",
                            tx_dma.num_blocks, batch_target, tx_dma.block_size, mod_code_to_str(mod_c), cur_sym_words);
                }
            } else {
                fprintf(stderr, "[tx_dma] Direct MMAP open unavailable (errno=%d), falling back to iio_writedev\n", errno);
                use_direct_dma = 0;
                batch_target = use_hw_tx_fec ? 32 : 34;
                wfd = spawn_iio_writer(&wpid);
                if (wfd < 0) {
                    tx_fpga_disable(d->fpga);
                    if (f_ts) { fclose(f_ts); f_ts = NULL; }
                    struct timespec slp = {0, 200000000L};
                    nanosleep(&slp, NULL);
                    continue;
                }
                out_open = 1;
            }
            pthread_mutex_lock(&d->lock);
            if (!d->on_air) sess_begin_locked(d, freq, mod_c, fec_c, gi);
            d->on_air = 1;
            d->keying = 0;
            snprintf(d->dma_mode, sizeof(d->dma_mode), "%s", use_direct_dma ? "direct_mmap" : "iio_writedev");
            d->dma_block_syms = batch_target;
            if (fm_on) snprintf(d->status_msg, sizeof(d->status_msg), "ON AIR %.3f MHz (%s %s, %s)",
                                freq, atv, atv_set, is_file ? "SD Test Card" : "Live TS");
            else snprintf(d->status_msg, sizeof(d->status_msg),
                     "ON AIR %.3f MHz (%.3g MHz, %s%s %s GI %s, %s)",
                     freq, bw, t2_on ? "DVB-T2 " : "", t2_on ? t2_mod_str(t2.f->cfg.plp_mod) : mod_code_to_str(mod_c),
                     t2_on ? t2_cod_str(t2.f->cfg.plp_cod) : fec_code_to_str(fec_c), gi_sel_to_str(gi),
                     is_file ? "SD Test Card" : "Live TS");
            pthread_mutex_unlock(&d->lock);
            do_retune = 0;
        }

        // Seamless live TX LO frequency hop while on air (mutes -89 dB for ~44 ms PLL settle,
        // keeps FPGA & Direct DMA streaming continuously with 0 underruns and 0 hdr_errors!)
        if (out_open && do_retune) {
            rf_tx_set_atten(-89.0);
            char fbuf[48];
            snprintf(fbuf, sizeof(fbuf), "%lld", (long long)(freq * 1e6 + 0.5));
            (void)sysfs_write_str("out_altvoltage1_TX_LO_frequency", fbuf);
            rf_tx_calibrate(freq, g_tx_filter_hz);
            retune_mute_batches = 3; // ~45 ms PLL lock settle while muted
            pthread_mutex_lock(&d->lock);
            if (fm_on) snprintf(d->status_msg, sizeof(d->status_msg), "ON AIR %.3f MHz (%s %s, %s)",
                                freq, atv, atv_set, is_file ? "SD Test Card" : "Live TS");
            else snprintf(d->status_msg, sizeof(d->status_msg),
                     "ON AIR %.3f MHz (%.3g MHz, %s%s %s GI %s, %s)",
                     freq, bw, t2_on ? "DVB-T2 " : "", t2_on ? t2_mod_str(t2.f->cfg.plp_mod) : mod_code_to_str(mod_c),
                     t2_on ? t2_cod_str(t2.f->cfg.plp_cod) : fec_code_to_str(fec_c), gi_sel_to_str(gi),
                     is_file ? "SD Test Card" : "Live TS");
            pthread_mutex_unlock(&d->lock);
            fprintf(stderr, "[tx_rf] Seamless live TX LO retune -> %.3f MHz\n", freq);
        }

        // Grab current active TX callsign snapshot for SDT stamping; bump SDT version_number on change
        char cur_call[32];
        pthread_mutex_lock(&d->lock);
        snprintf(cur_call, sizeof(cur_call), "%.31s",
                 d->active_tx_callsign[0] ? d->active_tx_callsign : d->callsign);
        pthread_mutex_unlock(&d->lock);
        if (mux_on) {
            pthread_mutex_lock(&g_mux.lock);
            g_mux.muxrate_bps = dvbt_muxrate_bps(bw, fec_c, gi, mod_c);
            g_mux.dv.freq_hz = (uint32_t)(freq * 1e6 + 0.5);
            g_mux.dv.bw_mhz = bw; g_mux.dv.mod_code = mod_c; g_mux.dv.fec_code = fec_c; g_mux.dv.gi_sel = gi;
            g_mux.dv.t2 = 0;
            if (t2_on && t2.f) {
                // DVB-T2: the NIT carries the T2 delivery descriptor, with the values of the L1 signalling on air
                const dvbt2_cfg_t* tc = &t2.f->cfg;
                si_delivery_set_t2(&g_mux.dv, tc->frequency, bw, tc->gi, tc->plp_id, tc->t2_system_id, tc->cell_id, tc->network_id);
            }
            snprintf(g_mux.callsign, sizeof(g_mux.callsign), "%s", cur_call);
            pthread_mutex_unlock(&g_mux.lock);
        }
        if (strcmp(cur_call, last_sdt_call) != 0) {
            if (last_sdt_call[0]) sdt_ver = (uint8_t)((sdt_ver + 1) & 0x1F);
            snprintf(last_sdt_call, sizeof(last_sdt_call), "%.31s", cur_call);
            pkts_since_sdt = 400; // emit updated SDT right away
        }

        // Fill ONE batch (FM ATV: a field) (16 syms = 14.8 ms direct DMA @ 2 MHz, or 34 syms @ 6 MHz/fallback) and push
        uint8_t pkt[188];
        int frame_done = 0;
        while (!frame_done && !g_stop) {
            int got_pkt = 0;
            ptt_keep();
            if (fm_on) {
                // the packets go to the picture decoder, below
            } else if (mux_on) {
                // CBR slot clock (re-anchored if it ever drifts far from real time)
                int mr = dvbt_muxrate_bps(bw, fec_c, gi, mod_c);
                int64_t now_ns = mux_now_ns();
                if (!mux_t0) { mux_t0 = now_ns + 30000000LL; mux_k = 0; }
                int64_t t_slot = mux_t0 + (int64_t)((double)mux_k * 1504.0e9 / (double)(mr > 0 ? mr : 1));
                if (t_slot < now_ns - 300000000LL || t_slot > now_ns + 1000000000LL + mux_hold_ns) {
                    fprintf(stderr, "[mux] slot clock re-anchored (%.0f ms off)\n", (double)(t_slot - now_ns) / 1e6);
                    mux_t0 = now_ns + 30000000LL; mux_k = 0; t_slot = mux_t0;
                }
                mux_k++;
                if (is_file) {                      // test card: at its own speed into source 0
                    if (card_on) aux_card_pump_src(&tx_card, &g_mux, now_ns, 0);
                } else {                            // live main input: the ring, with arrival times
                    uint8_t ip[188];
                    int64_t ti;
                    while (ts_ring_pop_t(&d->ring, ip, &ti)) mux_source_push(&g_mux, 0, ip, 1, ti);
                }
                mux_next(&g_mux, pkt, t_slot, time(NULL));
                if (pkt[1] == 0x1F && pkt[2] == 0xFF) d->ring.total_null_pkts++;
                got_pkt = 2;                        // already final: skip the legacy PAT sniff / SDT rewrite
            } else if (is_file && card_on) {
                got_pkt = aux_card_slot(&tx_card, card_slot++, dvbt_muxrate_bps(bw, fec_c, gi, mod_c), pkt);
            } else if (is_file && f_ts) {
                if (fread(pkt, 1, 188, f_ts) != 188) {
                    fseek(f_ts, 0, SEEK_SET);
                    if (fread(pkt, 1, 188, f_ts) == 188) got_pkt = 1;
                } else {
                    got_pkt = 1;
                }
            } else {
                got_pkt = ts_ring_pop(&d->ring, pkt);
            }
            if (fm_on || got_pkt == 2) {
                // mux mode: the multiplexer produced this packet (PSI/SI, media or null)
            } else if (got_pkt && pkt[0] == 0x47) {
                uint16_t pid = (uint16_t)(((pkt[1] & 0x1F) << 8) | pkt[2]);
                if (pid == 0x0000) {
                    sniff_pat_ids(pkt, &cur_tsid, &cur_sid);
                } else if (pid == 0x0011) {
                    build_nul_padded_sdt_packet(pkt, cur_call, cur_sid, cur_tsid, cur_tsid, sdt_cc++, sdt_ver);
                    pkts_since_sdt = 0;
                }
                pkts_since_sdt++;
            } else {
                if (pkts_since_sdt >= 400) {
                    build_nul_padded_sdt_packet(pkt, cur_call, cur_sid, cur_tsid, cur_tsid, sdt_cc++, sdt_ver);
                    pkts_since_sdt = 0;
                } else {
                    memcpy(pkt, null_pkt, 188);
                    pthread_mutex_lock(&d->ring.mtx);
                    d->ring.total_null_pkts++;
                    pthread_mutex_unlock(&d->ring.mtx);
                    pkts_since_sdt++;
                }
            }
            if (!fm_on) {
                tap_push(pkt);                      // GET /stream.ts: the output as transmitted
                codec_sniff_pkt(&g_tx_codec, pkt);  // status: video codec of the program(s) on air
            }
            int use_hw_tx_fec = !t2_on && !fm_on && tx_fpga_has_hw_fec(d->fpga);
            int push_ready = 0;
            uint32_t push_bytes = 0;
            const void* push_buf = batch;
            int ns = 0;
            if (fm_on) {
                fm_take_input(d, &fm, is_file ? &tx_card : NULL, fm_card_t0, &card_slot, 1);
                fm_src_field(&fm, fm_words);
                push_buf = fm_words;
                push_bytes = fm_field_words(fm_set.pal) * (uint32_t)sizeof(uint32_t);
                push_ready = 1;
                ns = 1;
            } else if (t2_on) {
                // DVB-T2: nothing until the packet that completes a T2 frame, then the whole frame.
                // One pass of the loop below per DMA block it fills; the rest waits in t2_batch.
                if (dvbt2_mod_feed_ts(&t2, pkt)) ns = (int)((t2_fill + dvbt2_mod_avail(&t2)) / t2_blk_words);
                push_buf = t2_batch;
            } else if (use_hw_tx_fec) {
                // HW TX FEC: copy raw 188B TS packet straight into DMA batch (0 ARM FEC CPU!)
                uint8_t* ts_batch = (uint8_t*)batch;
                memcpy(ts_batch + batch_syms * 188, pkt, 188);
                batch_syms++;
                if (batch_syms >= batch_target) {
                    push_ready = 1;
                    push_bytes = (uint32_t)(batch_target * 188);
                }
                ns = 1; // single iteration below
            } else {
                ns = dvbt_tx_fec_feed_ts(&fec, pkt, sym_tmp);
            }
            for (int s = 0; s < ns; ++s) {
                if (t2_on && t2_fill == 0 && (push_buf = dvbt2_mod_take(&t2, t2_blk_words)) != NULL) {
                    push_ready = 1;             // a whole block: straight from the frame to the DMA memory
                    push_bytes = t2_blk_words * (uint32_t)sizeof(uint32_t);
                } else if (t2_on) {
                    push_buf = t2_batch;
                    t2_fill += dvbt2_mod_read(&t2, t2_batch + t2_fill, t2_blk_words - t2_fill);
                    if (t2_fill >= t2_blk_words) {
                        push_ready = 1;
                        push_bytes = t2_blk_words * (uint32_t)sizeof(uint32_t);
                        t2_fill = 0;
                    }
                } else if (!use_hw_tx_fec && !fm_on) {
                    memcpy(&batch[batch_syms * cur_sym_words],
                           &sym_tmp[s * cur_sym_words],
                           (size_t)cur_sym_words * sizeof(uint32_t));
                    batch_syms++;
                    if (batch_syms >= batch_target) {
                        push_ready = 1;
                        push_bytes = (uint32_t)(batch_target * cur_sym_words * (int)sizeof(uint32_t));
                    }
                }
                if (push_ready) {
                    push_ready = 0;
                    int wrc = use_direct_dma
                        ? tx_dma_push_checked(&tx_dma, push_buf, push_bytes, d)
                        : write_all_checked(wfd, push_buf, push_bytes, d);
                    if (wrc == 0) __atomic_fetch_add(&g_perf_tx_dma_bytes, (uint64_t)push_bytes, __ATOMIC_RELAXED);
                    batch_syms = 0;
                    frame_done = 1;
                    if (eof_draining_now) eof_drain_batches++;
                    if (wrc != 0) {
                        rf_tx_mute();
                        int is_dm = (wrc == -3);
                        int is_tot = (wrc == -4);
                        int is_stall = (wrc == -5), stall_quit = 0;
                        if (is_stall) {
                            // restarted by the next pass of the main loop, unless it keeps happening
                            double t_now = now_sec();
                            if (stall_n == 0 || t_now - stall_t0 > TX_STALL_WINDOW_S) { stall_t0 = t_now; stall_n = 0; }
                            stall_quit = (++stall_n > TX_STALL_MAX);
                            volatile uint32_t* r = d->fpga->regs;
                            char dt[200];
                            snprintf(dt, sizeof(dt), "No signal from the modulator for %.1f s (%u symbols sent, %u underruns, status 0x%08x, %u blocks queued): %s",
                                     t_now - g_tx_wd.t, tx_fpga_sent(d->fpga), tx_fpga_underruns(d->fpga), fm_on && d->fpga->fm ? d->fpga->fm[FMTX_REG_STATUS / 4] : r[TX_REG_STATUS], tx_dma.tx_queued,
                                     stall_quit ? "stopped" : "restarting");
                            fprintf(stderr, "[tx] %s\n", dt);
                            dvbt_access_log("local", "system", "system", "TX_STALL", dt);
                        }
                        pthread_mutex_lock(&d->lock);
                        int dm_lim = tx_eff_deadman_sec_locked(d);
                        int tot_lim = tx_eff_tot_sec_locked(d);
                        if (is_dm || is_tot) {
                            d->want_run = 0;
                            d->auto_key = 0;
                            d->ctrl_hb_required = 0;
                            d->safety_tripped = is_dm ? 1 : 2;
                            netmode_leave_locked(d, "safety");
                        }
                        if (is_stall) d->tx_stalls++;
                        if (stall_quit) d->want_run = 0;
                        // a stop sets restart_req as well (to get here at once): only without one is it a restart
                        const char* why = is_dm ? "deadman" : is_tot ? "tot" : is_stall ? "stall" :
                                          wrc != -2 ? "dma_error" : d->sdr_disarmed ? "disarm" :
                                          d->inhibit ? "inhibit" : d->stop_hold_t > 0.0 ? "stop" :
                                          d->restart_req ? "restart" : "stop";
                        pthread_mutex_unlock(&d->lock);
                        if (is_dm || is_tot) {
                            ts_ring_reset_vox(&d->ring);
                            char dt[128];
                            if (is_dm) {
                                snprintf(dt, sizeof(dt), "Control/browser session lost (>%ds deadman timeout) — TX muted & disarmed", dm_lim);
                                dvbt_access_log("local", "system", "system", "TX_DEADMAN_MUTE", dt);
                            } else {
                                snprintf(dt, sizeof(dt), "Max TX time-out timer reached (%ds) — TX muted & disarmed", tot_lim);
                                dvbt_access_log("local", "system", "system", "TX_TOT_MUTE", dt);
                            }
                        }
                        pthread_mutex_lock(&d->ring.mtx);
                        double lr = d->ring.last_rx_time;
                        pthread_mutex_unlock(&d->ring.mtx);
                        double hold_t0 = d->tot_hold_t0 > 0.0 ? d->tot_hold_t0 : d->sess.t0;
                        tx_off_air(d, why, is_file ? 0.0 : lr);
                        stop_tx_output(&use_direct_dma, &tx_dma, &wfd, &wpid);
                        out_open = 0;
                        if (f_ts) { fclose(f_ts); f_ts = NULL; }
                        rf_unmuted = 0;
                        pthread_mutex_lock(&d->lock);
                        if (is_stall && !stall_quit) d->tot_hold_t0 = hold_t0;
                        d->on_air = 0;
                        snprintf(d->dma_mode, sizeof(d->dma_mode), "idle");
                        d->dma_block_syms = 0;
                        snprintf(d->status_msg, sizeof(d->status_msg),
                                 is_dm ? "Auto-muted: browser/control session lost (deadman timeout)" :
                                 is_tot ? "Auto-muted: max TX time-out timer reached" :
                                 stall_quit ? "Auto-muted: the modulator keeps stopping (no signal); see the access log" :
                                 is_stall ? "Muted: the modulator stopped, restarting" :
                                 d->sdr_disarmed ? (g_radio_fm ? "Radio in use by the AllStar node (FM)" : "SDR Disarmed — External SDR / Raw IQ Bypass") :
                                 d->inhibit ? "TX INHIBITED (muted)" : "Idle (TX muted)");
                        pthread_mutex_unlock(&d->lock);
                        break;
                    }
                    pthread_mutex_lock(&d->lock);
                    if (use_hw_tx_fec && d->fpga && d->fpga->regs) {
                        d->syms_pushed = (uint64_t)d->fpga->regs[TX_REG_SYM_COUNT];
                    } else {
                        d->syms_pushed += (uint64_t)batch_target;
                    }
                    int still_ok = d->want_run && !d->inhibit && !d->sdr_disarmed && !d->restart_req;   // a stop sets restart_req
                    double cur_att = d->atten_db;
                    pthread_mutex_unlock(&d->lock);

                    // The FPGA let go of the amplifier (this loop was held up for 0.5 s): no RF into it, key it again
                    if (still_ok && ptt_used() && ptt_t0 > 0.0 && !ptt_is_on()) {
                        g_ptt_wait = 1;
                        rf_tx_set_atten(-89.0);
                        rf_unmuted = 0;
                        ptt_t0 = 0.0;
                        fprintf(stderr, "[tx] amplifier keying lost, muted\n");
                        dvbt_access_log("local", "system", "system", "PTT_LOST", "The transmit loop was held up: amplifier keying ended, RF muted, keyed again");
                    }

                    // Unmute RF only after FPGA confirms modulated symbols are active (no bare carrier!)
                    if (!rf_unmuted && still_ok) {
                        int fpga_mod = (!d->fpga || !d->fpga->regs) || tx_fpga_modulating(d->fpga);
                        if (fpga_mod && ptt_used() && ptt_t0 <= 0.0) {
                            ptt_arm();
                            ptt_t0 = now_sec();
                        }
                        // the modulator runs on, muted, until the amplifier is ready
                        if (fpga_mod && (ptt_t0 <= 0.0 || now_sec() - ptt_t0 >= g_ptt_lead_ms / 1000.0)) {
                            g_ptt_wait = 0;
                            rf_tx_set_atten(cur_att);
                            rf_unmuted = 1;
                            pthread_mutex_lock(&d->lock);
                            d->keyup_ms = (now_sec() - d->keyup_t0) * 1000.0;
                            pthread_mutex_unlock(&d->lock);
                            fprintf(stderr, "[tx] key-up at t=%.3f: RF unmuted %.0f ms after %s (input so far: %llu pkts)\n",
                                    now_sec(), d->keyup_ms, d->keyup_prekey ? "pre-key start" : "first input",
                                    (unsigned long long)(d->ring.total_in_pkts - prekey_in0));
                            if (ptt_t0 > 0.0) fprintf(stderr, "[tx] amplifier keyed %.1f ms before the RF\n", (now_sec() - ptt_t0) * 1000.0);
                            retune_mute_batches = 0;
                            und_win_base = (d->fpga && d->fpga->regs) ? tx_fpga_underruns(d->fpga) : 0;
                            und_win_t0 = now_sec();
                        }
                    } else if (retune_mute_batches > 0 && still_ok) {
                        if (--retune_mute_batches == 0) {
                            rf_tx_set_atten(cur_att);
                        }
                    }

                    // Sustained FPGA underrun auto-mute safety interlock (sliding 10 s window: >=15 underruns)
                    if (rf_unmuted && d->fpga && d->fpga->regs) {
                        uint32_t u_now = tx_fpga_underruns(d->fpga);
                        double t_now = now_sec();
                        if ((t_now - und_win_t0) >= 10.0) {
                            und_win_base = u_now;
                            und_win_t0 = t_now;
                        } else if ((uint32_t)(u_now - und_win_base) >= 15U) {
                            rf_tx_mute();
                            pthread_mutex_lock(&d->ring.mtx);
                            double lr = d->ring.last_rx_time;
                            pthread_mutex_unlock(&d->ring.mtx);
                            tx_off_air(d, "underrun", lr);
                            stop_tx_output(&use_direct_dma, &tx_dma, &wfd, &wpid);
                            out_open = 0;
                            if (f_ts) { fclose(f_ts); f_ts = NULL; }
                            rf_unmuted = 0;
                            pthread_mutex_lock(&d->lock);
                            d->on_air = 0;
                            d->want_run = 0;
                            snprintf(d->dma_mode, sizeof(d->dma_mode), "idle");
                            d->dma_block_syms = 0;
                            snprintf(d->status_msg, sizeof(d->status_msg), "%s",
                                     t2_on ? "Auto-muted: the processor could not keep up with this DVB-T2 mode; use a lower constellation or a narrower channel"
                                           : "Auto-muted: sustained FPGA TX underruns");
                            pthread_mutex_unlock(&d->lock);
                            dvbt_access_log("local", "system", "system", "TX_UNDERRUN_MUTE", "Auto-muted after >=15 FPGA TX underruns in 10s");
                            break;
                        }
                    }
                }
            }
            if (!out_open) break;
            if (t2_on && dvbt2_mod_avail(&t2))
                t2_fill += dvbt2_mod_read(&t2, t2_batch + t2_fill, t2_blk_words - t2_fill);
        }
    }

    rf_tx_mute();
    tx_fpga_disable(d->fpga);
    stop_tx_output(&use_direct_dma, &tx_dma, &wfd, &wpid);
    if (f_ts) fclose(f_ts);
    if (fm_open) fm_src_close(&fm);
    return NULL;
}

static void sanitize_callsign(const char* in, char* out, size_t sz) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < sz && j < 31; ++i) {
        unsigned char c = (unsigned char)in[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ' ') {
            if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
            out[j++] = (char)c;
        }
    }
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = '\0';
    if (j == 0) snprintf(out, sz, "TEZUKA");
}

static void sanitize_safe_text(const char* in, char* out, size_t sz) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < sz; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (c >= 0x20 && c <= 0x7E && c != '"' && c != '\\' && c != '<' && c != '>') {
            out[j++] = (char)c;
        }
    }
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = '\0';
}

static void save_callsign(const char* cs) {
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%s\n", cs);
    if (n > 0 && (size_t)n < sizeof(buf)) {
        (void)dvbt_atomic_write_file("/boot/dvbt/tx_callsign.txt", 0644, buf, (size_t)n);
    }
}

static void save_operator_profile(const TxDaemon* d) {
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "{\"configured\":%s,\"name\":\"%s\",\"callsign\":\"%s\",\"locator\":\"%s\"}\n",
                     d->op_configured ? "true" : "false",
                     d->op_name,
                     d->op_configured ? d->callsign : "",
                     d->op_locator);
    if (n > 0 && (size_t)n < sizeof(buf)) {
        (void)dvbt_atomic_write_file("/boot/dvbt/operator.json", 0644, buf, (size_t)n);
    }
}

static int json_get_bool(const char* b, const char* k, int* out);
static int json_get_str(const char* b, const char* k, char* out, size_t len);

static void load_operator_profile(TxDaemon* d) {
    snprintf(d->callsign, sizeof(d->callsign), "TEZUKA");
    d->op_name[0] = '\0';
    d->op_locator[0] = '\0';
    d->op_configured = 0;

    FILE* jf = fopen("/boot/dvbt/operator.json", "r");
    if (jf) {
        char buf[512] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, jf);
        fclose(jf);
        buf[n] = '\0';
        int cfg = 0;
        char nm[64] = "", cs[32] = "", loc[16] = "";
        if (json_get_bool(buf, "configured", &cfg) == 0) d->op_configured = cfg ? 1 : 0;
        if (json_get_str(buf, "name", nm, sizeof(nm)) == 0) sanitize_safe_text(nm, d->op_name, sizeof(d->op_name));
        if (json_get_str(buf, "locator", loc, sizeof(loc)) == 0) sanitize_safe_text(loc, d->op_locator, sizeof(d->op_locator));
        if (json_get_str(buf, "callsign", cs, sizeof(cs)) == 0 && cs[0]) {
            sanitize_callsign(cs, d->callsign, sizeof(d->callsign));
            d->op_configured = 1;
        }
        return;
    }

    FILE* f = fopen("/boot/dvbt/tx_callsign.txt", "r");
    if (!f) return;
    char tmp[64] = {0};
    if (fgets(tmp, sizeof(tmp), f)) {
        size_t n = strlen(tmp);
        while (n > 0 && (tmp[n - 1] == '\n' || tmp[n - 1] == '\r' || tmp[n - 1] == ' ')) tmp[--n] = '\0';
        if (n > 0) {
            sanitize_callsign(tmp, d->callsign, sizeof(d->callsign));
            d->op_configured = 1;
        }
    }
    fclose(f);
}

static void build_operator_json(TxDaemon* d, char* out, size_t sz) {
    pthread_mutex_lock(&d->lock);
    snprintf(out, sz,
             "{\"ok\":true,\"configured\":%s,\"name\":\"%s\",\"callsign\":\"%s\",\"locator\":\"%s\",\"tx_callsign\":\"%s\"}",
             d->op_configured ? "true" : "false",
             d->op_name,
             d->op_configured ? d->callsign : "",
             d->op_locator,
             d->callsign);
    pthread_mutex_unlock(&d->lock);
}

static int json_get_double(const char* b, const char* k, double* out);

static const char* tx_rf_prefs_path(void) {
    return (dvbt_boot_sd_mounted() && access("/boot/dvbt", W_OK) == 0) ? "/boot/dvbt/tx_rf.json" : "/tmp/dvbt_tx_rf.json";
}

static void sanitize_rtmp_key(const char* in, char* out, size_t out_sz) {
    size_t j = 0;
    if (in && out && out_sz > 0) {
        for (size_t i = 0; in[i] && j + 1 < out_sz && j < 32; ++i) {
            unsigned char c = (unsigned char)in[i];
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-') {
                out[j++] = (char)c;
            }
        }
    }
    if (out && out_sz > 0) out[j] = '\0';
}

// d->lock held. The end of a transmission that was started with more IQ gain than the saved one
static void iq_gain_restore_locked(TxDaemon* d) {
    if (d->iq_gain_db == d->iq_gain_saved) return;
    d->iq_gain_db  = d->iq_gain_saved;
    d->tx_gain_q12 = iq_gain_db_to_q12(d->iq_gain_db); fm_att_from_gain(d->iq_gain_db);
}

static void tx_rf_prefs_save(const TxDaemon* d) {
    char buf[768];
    const char* rk = d->rtmp_key;
    int n = snprintf(buf, sizeof(buf),
                     "{\"atten_db\":%.2f,\"iq_gain_db\":%.2f,\"rtmp_key\":\"%s\",\"rf_port\":%d,\"freq_mhz\":%.3f,\"deadman_sec\":%d,\"max_tx_sec\":%d,"
                     "\"standard\":\"%s\",\"t2_mod\":%d,\"t2_cod\":%d,\"t2_pp\":%d,\"t2_frame_ms\":%d,\"t2_ti\":%d,\"bw_mhz\":%.3g,"
                     "\"fm_pal\":%d,\"fm_emphasis\":%d,\"fm_inverted\":%d,\"fm_dev\":%.3f,\"fm_sound\":%.3f,\"fm_sound_dev\":%.1f,\"am_pal\":%d,\"am_dsb\":%d,\"am_sound\":%d,\"ptt\":%d,\"ptt_lead_ms\":%d}\n",
                     d->atten_db, d->iq_gain_saved, rk,
                     g_tx_rf_port == 2 ? 2 : 1,
                     (d->freq_mhz >= 70.0 && d->freq_mhz <= 6000.0) ? d->freq_mhz : 0.0,
                     d->deadman_sec, d->max_tx_sec,
                     tx_std_str(g_tx_standard), g_t2_mod, g_t2_cod, g_t2_pp, g_t2_frame_ms, g_t2_ti, d->bw_mhz,
                     g_fm.pal, g_fm.emphasis, g_fm.inverted, g_fm.dev_mhz, g_fm.sound_mhz, g_fm.sound_dev_khz, g_am.pal, g_am.dsb, g_am.sound, g_ptt_use, g_ptt_lead_ms);
    if (n > 0 && (size_t)n < sizeof(buf)) {
        (void)dvbt_atomic_write_file(tx_rf_prefs_path(), 0600, buf, (size_t)n);
    }
}

static void tx_rf_prefs_load(TxDaemon* d) {
    FILE* f = fopen("/boot/dvbt/tx_rf.json", "r");
    if (!f) f = fopen("/tmp/dvbt_tx_rf.json", "r");
    if (!f) return;
    char buf[768] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    {
        char std_s[12] = "";
        double v;
        if (json_get_str(buf, "standard", std_s, sizeof(std_s)) == 0) g_tx_standard = !strcmp(std_s, "dvbt2") ? 1 : !strcmp(std_s, "fmatv") ? 2 : !strcmp(std_s, "amatv") ? 3 : 0;
        if ((g_tx_standard == 2 && !tx_fpga_has_fm(d->fpga)) || (g_tx_standard == 3 && !tx_fpga_has_am(d->fpga))) {
            fprintf(stderr, "[tx] %s ATV is saved, but this FPGA bitstream does not have it: DVB-T\n", g_tx_standard == 3 ? "AM" : "FM");
            g_tx_standard = 0;
        }
        FmSet fs = g_fm;
        if (json_get_double(buf, "fm_pal", &v) == 0) fs.pal = v == 1.0;
        if (json_get_double(buf, "fm_emphasis", &v) == 0) fs.emphasis = v == 1.0;
        if (json_get_double(buf, "fm_inverted", &v) == 0) fs.inverted = v == 1.0;
        if (json_get_double(buf, "fm_dev", &v) == 0) fs.dev_mhz = v;
        if (json_get_double(buf, "fm_sound", &v) == 0) fs.sound_mhz = v;
        if (json_get_double(buf, "fm_sound_dev", &v) == 0) fs.sound_dev_khz = v;
        if (fm_set_valid(&fs)) g_fm = fs;
        if (json_get_double(buf, "am_pal", &v) == 0) g_am.pal = v == 1.0;
        if (json_get_double(buf, "am_dsb", &v) == 0) g_am.dsb = v == 1.0;
        if (json_get_double(buf, "am_sound", &v) == 0) g_am.sound = v == 1.0;
        if (g_tx_standard == 1 && !tx_fpga_has_t2(d->fpga)) {
            fprintf(stderr, "[tx] DVB-T2 is saved, but this FPGA bitstream does not have it: DVB-T\n");
            g_tx_standard = 0;
        }
        // DVB-T starts at 2 MHz, as it always has
        if (g_tx_standard == 1 && json_get_double(buf, "bw_mhz", &v) == 0 && t2_bw_live(v = dvbt_narrow_saved(v))) d->bw_mhz = normalize_bw_mhz(v);
        if (json_get_double(buf, "t2_mod", &v) == 0 && v >= 0.0 && v <= 3.0) g_t2_mod = (int)v;
        if (json_get_double(buf, "t2_cod", &v) == 0 && v >= 0.0 && v <= 7.0) g_t2_cod = (int)v;
        if (json_get_double(buf, "t2_pp", &v) == 0 && v >= 0.0 && v <= 7.0 && v != 6.0) g_t2_pp = (int)v;
        if (json_get_double(buf, "t2_frame_ms", &v) == 0 && v >= 10.0 && v <= 250.0) g_t2_frame_ms = (int)v;
        if (json_get_double(buf, "t2_ti", &v) == 0) g_t2_ti = v == 1.0;
        if (json_get_double(buf, "ptt", &v) == 0) g_ptt_use = v == 1.0;
        if (json_get_double(buf, "ptt_lead_ms", &v) == 0 && v >= 10.0 && v <= 1000.0) g_ptt_lead_ms = (int)v;
    }
    double att = d->atten_db, iqg = d->iq_gain_db;
    char rk[48] = "";
    if (json_get_double(buf, "atten_db", &att) == 0) {
        if (att > 0.0) att = -att;
        if (att < -89.0) att = -89.0;
        d->atten_db = att;
    }
    if (json_get_double(buf, "iq_gain_db", &iqg) == 0) {
        if (iqg < -12.0) iqg = -12.0;
        if (iqg > 20.0)  iqg = 20.0;
        d->iq_gain_db  = d->iq_gain_saved = iqg;
        d->tx_gain_q12 = iq_gain_db_to_q12(iqg); fm_att_from_gain(iqg);
    }
    if (json_get_str(buf, "rtmp_key", rk, sizeof(rk)) == 0 && rk[0]) {
        sanitize_rtmp_key(rk, d->rtmp_key, sizeof(d->rtmp_key));
    }
    double port_d = 0.0;
    if (json_get_double(buf, "rf_port", &port_d) == 0 && (port_d == 1.0 || port_d == 2.0)) {
        g_tx_rf_port = (int)port_d;
    }
    double fm = 0.0;
    if (json_get_double(buf, "freq_mhz", &fm) == 0 && fm >= 70.0 && fm <= 6000.0) {
        d->freq_mhz = fm;
    }
    double dm = 0.0;
    if (json_get_double(buf, "deadman_sec", &dm) == 0) {
        int idm = (int)(dm + 0.5);
        if (idm == 0 || (idm >= 5 && idm <= 180)) d->deadman_sec = idm;
    }
    double tot = 0.0;
    if (json_get_double(buf, "max_tx_sec", &tot) == 0) {
        int itot = (int)(tot + 0.5);
        if (itot == 0 || (itot >= 10 && itot <= 3600)) d->max_tx_sec = itot;
    }
}

// ============================================================================
// Persistent RX & TX Frequency Preset Pills (/boot/dvbt/presets.json)
// Shared across RX, TX, Browser Webcam, and desktop dvbt-cam apps.
// Starts empty by default — no hardcoded repeater/regional frequencies.
// ============================================================================
#define DVBT_MAX_PRESETS 24
typedef struct {
    char   label[48];
    double freq_mhz;
    double bw_mhz;
    char   fec_rate[8];
    int    gi_sel;
    char   modulation[12];
    int    t2;                 // TX presets: 1 = DVB-T2 ("standard":"dvbt2"); absent in a stored preset = DVB-T
    char   t2_modulation[8];   // DVB-T2 constellation and LDPC rate ("t2_modulation", "t2_rate"), kept in DVB-T
    char   t2_rate[4];         // presets too when given; "" = not given
} DvbtPreset;

static DvbtPreset g_rx_presets[DVBT_MAX_PRESETS];
static int        g_rx_preset_cnt = 0;
static DvbtPreset g_tx_presets[DVBT_MAX_PRESETS];
static int        g_tx_preset_cnt = 0;

static const char* presets_store_path(void) {
    struct stat st;
    if (stat("/boot/dvbt", &st) == 0 && S_ISDIR(st.st_mode)) return "/boot/dvbt/presets.json";
    return "/tmp/dvbt_presets.json";
}

static int presets_parse_array(const char* body, const char* key, DvbtPreset* dst, int* out_cnt) {
    if (!body || !key || !dst || !out_cnt) return 0;
    char pat[32];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = strstr(body, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '[') return 0;
    p++;

    int cnt = 0;
    while (*p && cnt < DVBT_MAX_PRESETS) {
        while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',')) p++;
        if (*p == ']' || *p == '\0') break;
        if (*p != '{') break;
        const char* obj_start = p;
        int depth = 0, in_str = 0, esc = 0;
        while (*p) {
            char c = *p++;
            if (in_str) {
                if (esc) { esc = 0; }
                else if (c == '\\') { esc = 1; }
                else if (c == '"') { in_str = 0; }
            } else {
                if (c == '"') in_str = 1;
                else if (c == '{') depth++;
                else if (c == '}') { depth--; if (depth == 0) break; }
            }
        }
        size_t olen = (size_t)(p - obj_start);
        if (olen < 2 || olen >= 512) continue;
        char obuf[512];
        memcpy(obuf, obj_start, olen);
        obuf[olen] = '\0';

        double fm = 0.0;
        if (json_get_double(obuf, "freq_mhz", &fm) != 0 || fm < 70.0 || fm > 6000.0) continue;

        DvbtPreset pr;
        memset(&pr, 0, sizeof(pr));
        pr.freq_mhz = fm;

        double bw = 2.0;
        if (json_get_double(obuf, "bw_mhz", &bw) == 0 && ((bw = dvbt_narrow_saved(bw)) >= 1.0 || tx_bw_narrow_ok(bw)) && bw <= 8.0) pr.bw_mhz = normalize_bw_mhz(bw);
        else pr.bw_mhz = (strcmp(key, "rx") == 0) ? 6.0 : 2.0;

        char fec_raw[16] = "";
        if (json_get_str(obuf, "fec_rate", fec_raw, sizeof(fec_raw)) == 0 && fec_raw[0]) {
            int fc = parse_fec_code(fec_raw, (strcmp(key, "rx") == 0) ? DVBT_FEC_12 : DVBT_FEC_23);
            snprintf(pr.fec_rate, sizeof(pr.fec_rate), "%s", fec_code_to_str(fc));
        } else {
            snprintf(pr.fec_rate, sizeof(pr.fec_rate), "%s", (strcmp(key, "rx") == 0) ? "1/2" : "2/3");
        }

        double gi_d = 0.0;
        if (json_get_double(obuf, "gi_sel", &gi_d) == 0) pr.gi_sel = ((int)gi_d) & 3;
        else pr.gi_sel = 0;

        char mod_raw[16] = "";
        if (json_get_str(obuf, "modulation", mod_raw, sizeof(mod_raw)) == 0 && mod_raw[0]) {
            int mc = parse_mod_code(mod_raw, DVBT_MOD_QPSK);
            snprintf(pr.modulation, sizeof(pr.modulation), "%s", mod_code_to_str(mc));
        } else {
            snprintf(pr.modulation, sizeof(pr.modulation), "QPSK");
        }

        if (strcmp(key, "tx") == 0) {
            // DVB-T2 fields; a preset without "standard" (saved before DVB-T2) is a DVB-T preset
            char t2_raw[16] = "";
            if (json_get_str(obuf, "standard", t2_raw, sizeof(t2_raw)) == 0)
                pr.t2 = (!strcasecmp(t2_raw, "dvbt2") || !strcasecmp(t2_raw, "dvb-t2")) ? 1 : 0;
            if (json_get_str(obuf, "t2_modulation", t2_raw, sizeof(t2_raw)) == 0 && t2_parse_mod(t2_raw) >= 0)
                snprintf(pr.t2_modulation, sizeof(pr.t2_modulation), "%s", t2_mod_str(t2_parse_mod(t2_raw)));
            if (json_get_str(obuf, "t2_rate", t2_raw, sizeof(t2_raw)) == 0 && t2_parse_cod(t2_raw) >= 0)
                snprintf(pr.t2_rate, sizeof(pr.t2_rate), "%s", t2_cod_str(t2_parse_cod(t2_raw)));
            if (pr.t2) {   // a T2 preset always names its mode
                if (!pr.t2_modulation[0]) snprintf(pr.t2_modulation, sizeof(pr.t2_modulation), "16QAM");
                if (!pr.t2_rate[0]) snprintf(pr.t2_rate, sizeof(pr.t2_rate), "2/3");
            }
        }

        char lbl_raw[64] = "";
        if (json_get_str(obuf, "label", lbl_raw, sizeof(lbl_raw)) == 0 && lbl_raw[0]) {
            sanitize_safe_text(lbl_raw, pr.label, sizeof(pr.label));
        }
        if (!pr.label[0]) {
            snprintf(pr.label, sizeof(pr.label), "%.2f MHz", pr.freq_mhz);
        }
        dst[cnt++] = pr;
    }
    *out_cnt = cnt;
    return 1;
}

static size_t presets_build_json_locked(char* out, size_t sz) {
    size_t pos = (size_t)snprintf(out, sz, "{\"ok\":true,\"rx\":[");
    for (int i = 0; i < g_rx_preset_cnt && pos + 200 < sz; ++i) {
        const DvbtPreset* p = &g_rx_presets[i];
        pos += (size_t)snprintf(out + pos, sz - pos,
                                "%s{\"label\":\"%s\",\"freq_mhz\":%.3f,\"bw_mhz\":%.3g,\"fec_rate\":\"%s\",\"gi_sel\":%d}",
                                (i > 0) ? "," : "", p->label, p->freq_mhz, p->bw_mhz, p->fec_rate, p->gi_sel);
    }
    pos += (size_t)snprintf(out + pos, sz - pos, "],\"tx\":[");
    for (int i = 0; i < g_tx_preset_cnt && pos + 320 < sz; ++i) {
        const DvbtPreset* p = &g_tx_presets[i];
        pos += (size_t)snprintf(out + pos, sz - pos,
                                "%s{\"label\":\"%s\",\"freq_mhz\":%.3f,\"bw_mhz\":%.3g,\"fec_rate\":\"%s\",\"gi_sel\":%d,\"modulation\":\"%s\","
                                "\"standard\":\"%s\"",
                                (i > 0) ? "," : "", p->label, p->freq_mhz, p->bw_mhz, p->fec_rate, p->gi_sel,
                                p->modulation[0] ? p->modulation : "QPSK", p->t2 ? "dvbt2" : "dvbt");
        if (p->t2_modulation[0]) pos += (size_t)snprintf(out + pos, sz - pos, ",\"t2_modulation\":\"%s\"", p->t2_modulation);
        if (p->t2_rate[0]) pos += (size_t)snprintf(out + pos, sz - pos, ",\"t2_rate\":\"%s\"", p->t2_rate);
        pos += (size_t)snprintf(out + pos, sz - pos, "}");
    }
    pos += (size_t)snprintf(out + pos, sz - pos, "]}");
    return pos;
}

static void presets_save_locked(void) {
    char* buf = (char*)malloc(16384);
    if (!buf) return;
    size_t n = presets_build_json_locked(buf, 16384);
    if (n > 0 && n + 1 < 16384) {
        buf[n++] = '\n';
        buf[n] = '\0';
        (void)dvbt_atomic_write_file(presets_store_path(), 0644, buf, n);
    }
    free(buf);
}

static void presets_load(void) {
    FILE* f = fopen("/boot/dvbt/presets.json", "r");
    if (!f) f = fopen("/tmp/dvbt_presets.json", "r");
    if (!f) return;
    char* buf = (char*)malloc(16384);
    if (!buf) { fclose(f); return; }
    size_t n = fread(buf, 1, 16383, f);
    fclose(f);
    buf[n] = '\0';
    pthread_mutex_lock(&g_tx.lock);
    (void)presets_parse_array(buf, "rx", g_rx_presets, &g_rx_preset_cnt);
    (void)presets_parse_array(buf, "tx", g_tx_presets, &g_tx_preset_cnt);
    pthread_mutex_unlock(&g_tx.lock);
    free(buf);
}

// ============================================================================
// Pure-C Static-Safe DNS A-Record Lookup + RFC 4330 SNTP Client (Port 123)
// Avoids glibc NSS getaddrinfo() issues in static ARM binaries!
// ============================================================================
static int validate_ntp_server(const char* in, char* out, size_t out_sz) {
    if (!in || !out || out_sz < 4) return 0;
    size_t j = 0;
    int has_alnum = 0;
    for (size_t i = 0; in[i]; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (c == ' ' || c == '\t') continue;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            has_alnum = 1;
        } else if (c != '.' && c != '-') {
            return 0;
        }
        if (j + 1 >= out_sz || j >= 92) return 0;
        out[j++] = (char)c;
    }
    out[j] = '\0';
    return (j >= 3 && has_alnum && out[0] != '-' && out[0] != '.' && out[j - 1] != '-') ? 1 : 0;
}

static void ntp_config_load(TxDaemon* d) {
    d->ntp_enabled = 1;
    snprintf(d->ntp_server, sizeof(d->ntp_server), "pool.ntp.org");
    d->ntp_synced = (time(NULL) >= 1700000000L) ? 1 : 0;
    d->ntp_last_sync = 0;
    snprintf(d->ntp_status, sizeof(d->ntp_status), "%s", d->ntp_synced ? "System clock valid" : "Waiting for NTP sync");

    FILE* f = fopen(dvbt_ntp_file_path(), "r");
    if (!f) return;
    char buf[512] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    int en = 1;
    char srv[96] = "", clean[96] = "";
    if (dvbt_auth_jbool(buf, "enabled", &en) == 0) d->ntp_enabled = en ? 1 : 0;
    if (dvbt_auth_jstr(buf, "server", srv, sizeof(srv)) == 0 && validate_ntp_server(srv, clean, sizeof(clean))) {
        snprintf(d->ntp_server, sizeof(d->ntp_server), "%s", clean);
    }
}

static int ntp_config_save(int enabled, const char* server) {
    char buf[192];
    int n = snprintf(buf, sizeof(buf), "{\"enabled\":%s,\"server\":\"%s\"}\n", enabled ? "true" : "false", server);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return -1;
    return dvbt_atomic_write_file(dvbt_ntp_file_path(), 0644, buf, (size_t)n);
}

static int dns_resolve_ipv4_single(const char* dns_ip, const char* host, struct in_addr* out_addr) {
    uint8_t q[512];
    memset(q, 0, sizeof(q));
    uint16_t txid = (uint16_t)((time(NULL) ^ getpid() ^ 0x5A3CU) & 0xFFFFU);
    q[0] = (uint8_t)(txid >> 8); q[1] = (uint8_t)(txid & 0xFF);
    q[2] = 0x01; q[3] = 0x00;
    q[4] = 0x00; q[5] = 0x01;
    size_t pos = 12;
    const char* p = host;
    while (*p) {
        const char* dot = strchr(p, '.');
        size_t lab = dot ? (size_t)(dot - p) : strlen(p);
        if (lab == 0 || lab > 63 || pos + lab + 6 >= sizeof(q)) return -1;
        q[pos++] = (uint8_t)lab;
        memcpy(q + pos, p, lab);
        pos += lab;
        p = dot ? (dot + 1) : (p + lab);
    }
    q[pos++] = 0x00;
    q[pos++] = 0x00; q[pos++] = 0x01;
    q[pos++] = 0x00; q[pos++] = 0x01;

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct timeval tv = {2, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in da = {0};
    da.sin_family = AF_INET;
    da.sin_port = htons(53);
    if (inet_pton(AF_INET, dns_ip, &da.sin_addr) != 1) { close(s); return -1; }
    if (sendto(s, q, pos, 0, (struct sockaddr*)&da, sizeof(da)) < 0) { close(s); return -1; }

    uint8_t resp[512];
    ssize_t rn = recvfrom(s, resp, sizeof(resp), 0, NULL, NULL);
    close(s);
    if (rn < 12 || resp[0] != q[0] || resp[1] != q[1]) return -1;
    uint16_t ancount = (uint16_t)((resp[6] << 8) | resp[7]);
    if (ancount == 0) return -1;

    size_t off = 12;
    while (off < (size_t)rn && resp[off] != 0) {
        if ((resp[off] & 0xC0) == 0xC0) { off += 2; goto q_done; }
        off += 1 + resp[off];
    }
    if (off >= (size_t)rn) return -1;
    off++;
q_done:
    off += 4;

    for (uint16_t i = 0; i < ancount && off + 10 <= (size_t)rn; ++i) {
        while (off < (size_t)rn && resp[off] != 0) {
            if ((resp[off] & 0xC0) == 0xC0) { off += 2; goto name_done; }
            off += 1 + resp[off];
        }
        if (off < (size_t)rn) off++;
name_done:
        if (off + 10 > (size_t)rn) break;
        uint16_t rtype  = (uint16_t)((resp[off] << 8) | resp[off + 1]);
        uint16_t rclass = (uint16_t)((resp[off + 2] << 8) | resp[off + 3]);
        uint16_t rdlen  = (uint16_t)((resp[off + 8] << 8) | resp[off + 9]);
        off += 10;
        if (off + rdlen > (size_t)rn) break;
        if (rtype == 1 && rclass == 1 && rdlen == 4) {
            memcpy(&out_addr->s_addr, resp + off, 4);
            return 0;
        }
        off += rdlen;
    }
    return -1;
}

static void get_dns_and_gw_info(char* dns_out, size_t dns_sz, char* gw_out, size_t gw_sz, int* has_gw) {
    dns_out[0] = '\0';
    gw_out[0] = '\0';
    *has_gw = 0;
    FILE* f = fopen("/etc/resolv.conf", "r");
    if (f) {
        char line[160];
        size_t pos = 0;
        while (fgets(line, sizeof(line), f)) {
            char ip[48] = "";
            if (sscanf(line, "nameserver %47s", ip) == 1) {
                struct in_addr tmp;
                if (inet_pton(AF_INET, ip, &tmp) == 1) {
                    pos += (size_t)snprintf(dns_out + pos, dns_sz - pos, "%s%s", pos ? ", " : "", ip);
                    if (pos + 2 >= dns_sz) break;
                }
            }
        }
        fclose(f);
    }
    FILE* rf = fopen("/proc/net/route", "r");
    if (rf) {
        char line[256];
        if (fgets(line, sizeof(line), rf)) {
            while (fgets(line, sizeof(line), rf)) {
                char iface[32];
                unsigned long dest = 1, gw = 0;
                if (sscanf(line, "%31s %lx %lx", iface, &dest, &gw) == 3 && dest == 0 && gw != 0) {
                    struct in_addr ga;
                    ga.s_addr = (in_addr_t)gw;
                    inet_ntop(AF_INET, &ga, gw_out, (socklen_t)gw_sz);
                    *has_gw = 1;
                    break;
                }
            }
        }
        fclose(rf);
    }
}

static int resolve_host_ipv4(const char* host, struct in_addr* out_addr) {
    if (inet_pton(AF_INET, host, out_addr) == 1) return 0;
    char ns_list[6][48];
    int ns_cnt = 0;
    FILE* f = fopen("/etc/resolv.conf", "r");
    if (f) {
        char line[160];
        while (fgets(line, sizeof(line), f) && ns_cnt < 3) {
            char ip[48] = "";
            if (sscanf(line, "nameserver %47s", ip) == 1) {
                struct in_addr tmp;
                if (inet_pton(AF_INET, ip, &tmp) == 1) {
                    snprintf(ns_list[ns_cnt++], sizeof(ns_list[0]), "%s", ip);
                }
            }
        }
        fclose(f);
    }
    // Always append public DNS fallbacks in case /etc/resolv.conf is empty or points to an unreachable server
    const char* fallbacks[2] = {"1.1.1.1", "8.8.8.8"};
    for (int j = 0; j < 2 && ns_cnt < 6; ++j) {
        int dup = 0;
        for (int i = 0; i < ns_cnt; ++i) if (strcmp(ns_list[i], fallbacks[j]) == 0) dup = 1;
        if (!dup) snprintf(ns_list[ns_cnt++], sizeof(ns_list[0]), "%s", fallbacks[j]);
    }
    for (int i = 0; i < ns_cnt; ++i) {
        if (dns_resolve_ipv4_single(ns_list[i], host, out_addr) == 0) return 0;
    }
    return -1;
}

static int sntp_apply_epoch(TxDaemon* d, time_t unix_sec, long unix_nsec, const char* source_label) {
    struct timespec ts = {.tv_sec = unix_sec, .tv_nsec = unix_nsec};
    int set_rc = clock_settime(CLOCK_REALTIME, &ts);
    int set_err = errno;
    pthread_mutex_lock(&d->lock);
    d->ntp_synced = (set_rc == 0 || time(NULL) >= 1700000000L) ? 1 : 0;
    d->ntp_last_sync = (long long)unix_sec;
    if (set_rc == 0) {
        snprintf(d->ntp_status, sizeof(d->ntp_status), "Synced with %.96s", source_label);
    } else if (set_err == EPERM) {
        snprintf(d->ntp_status, sizeof(d->ntp_status), "Reached %.72s — clock unchanged", source_label);
    } else {
        snprintf(d->ntp_status, sizeof(d->ntp_status), "Clock set failed (%d)", set_err);
    }
    pthread_mutex_unlock(&d->lock);
    return (set_rc == 0 || set_err == EPERM) ? 0 : -1;
}

static int sntp_query_ip(TxDaemon* d, struct in_addr dst_ip, const char* label, char* err_out, size_t err_sz) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        if (err_out) snprintf(err_out, err_sz, "UDP socket error");
        return -1;
    }
    struct timeval tv = {2, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    uint8_t pkt[48];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x23;

    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(123);
    sa.sin_addr = dst_ip;
    if (sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr*)&sa, sizeof(sa)) != (ssize_t)sizeof(pkt)) {
        close(s);
        if (err_out) snprintf(err_out, err_sz, "No route to %.64s:123", label);
        return -1;
    }
    uint8_t resp[48];
    ssize_t rn = recvfrom(s, resp, sizeof(resp), 0, NULL, NULL);
    close(s);
    if (rn < 48) {
        if (err_out) snprintf(err_out, err_sz, "No NTP response from %.64s", label);
        return -1;
    }
    uint8_t mode = resp[0] & 0x07;
    uint8_t stratum = resp[1];
    if ((mode != 4 && mode != 5) || stratum == 0 || stratum > 15) {
        if (err_out) snprintf(err_out, err_sz, "Invalid NTP reply from %.64s", label);
        return -1;
    }
    uint32_t tx_sec = ((uint32_t)resp[40] << 24) | ((uint32_t)resp[41] << 16) |
                      ((uint32_t)resp[42] << 8)  |  (uint32_t)resp[43];
    uint32_t tx_frc = ((uint32_t)resp[44] << 24) | ((uint32_t)resp[45] << 16) |
                      ((uint32_t)resp[46] << 8)  |  (uint32_t)resp[47];
    const uint32_t NTP_EPOCH_DELTA = 2208988800U;
    if (tx_sec < NTP_EPOCH_DELTA + 1700000000U) {
        if (err_out) snprintf(err_out, err_sz, "Out-of-range NTP timestamp from %.64s", label);
        return -1;
    }
    time_t unix_sec = (time_t)(tx_sec - NTP_EPOCH_DELTA);
    long unix_nsec = (long)(((uint64_t)tx_frc * 1000000000ULL) >> 32);

    char ip_str[48] = "", src_lbl[112];
    inet_ntop(AF_INET, &dst_ip, ip_str, sizeof(ip_str));
    snprintf(src_lbl, sizeof(src_lbl), "%.60s (%.40s)", label, ip_str);
    return sntp_apply_epoch(d, unix_sec, unix_nsec, src_lbl);
}

static int sntp_sync_once(TxDaemon* d, const char* server, char* err_out, size_t err_sz) {
    if (err_out && err_sz > 0) err_out[0] = '\0';
    struct in_addr dst_ip;
    int resolved = (resolve_host_ipv4(server, &dst_ip) == 0);
    if (resolved) {
        if (sntp_query_ip(d, dst_ip, server, err_out, err_sz) == 0) return 0;
    } else if (err_out) {
        snprintf(err_out, err_sz, "DNS lookup failed for %.64s", server);
    }

    // Direct IPv4 anycast NTP fallbacks (works with zero DNS when using default pool.ntp.org or DNS failure)
    if (strcasecmp(server, "pool.ntp.org") == 0 || !resolved) {
        static const char* fallback_ips[4] = {
            "216.239.35.4",    // Google Public NTP 2
            "216.239.35.0",    // Google Public NTP
            "129.6.15.29",     // NIST NTP 2
            "129.6.15.28"      // NIST NTP
        };
        for (int i = 0; i < 4; ++i) {
            struct in_addr fb_ip;
            if (inet_pton(AF_INET, fallback_ips[i], &fb_ip) == 1) {
                char fb_err[128] = "";
                if (sntp_query_ip(d, fb_ip, fallback_ips[i], fb_err, sizeof(fb_err)) == 0) return 0;
            }
        }
        char dns_s[96], gw_s[48];
        int has_gw = 0;
        get_dns_and_gw_info(dns_s, sizeof(dns_s), gw_s, sizeof(gw_s), &has_gw);
        if (!has_gw && err_out) {
            snprintf(err_out, err_sz, "No default gateway on SDR — use LAN NTP IP or Sync from Browser");
        } else if (err_out) {
            snprintf(err_out, err_sz, "NTP unreachable (UDP 123 blocked or offline) — try LAN NTP IP or Sync from Browser");
        }
    }
    return -1;
}

static void* ntp_sync_thread(void* arg) {
    TxDaemon* d = (TxDaemon*)arg;
    for (int i = 0; i < 15 && !g_stop; ++i) {
        struct timespec sl = {0, 100000000L};
        nanosleep(&sl, NULL);
    }
    while (!g_stop) {
        int en = 0;
        char srv[96] = "";
        pthread_mutex_lock(&d->lock);
        en = d->ntp_enabled;
        snprintf(srv, sizeof(srv), "%s", d->ntp_server);
        pthread_mutex_unlock(&d->lock);

        int wait_sec = 21600;
        if (en && srv[0]) {
            char err[128] = "";
            if (sntp_sync_once(d, srv, err, sizeof(err)) == 0) {
                char dt[128];
                snprintf(dt, sizeof(dt), "Time synced with %.80s", srv);
                dvbt_access_log("system", "ntp", "system", "NTP_SYNC", dt);
                fprintf(stderr, "[ntp] %s\n", d->ntp_status);
            } else {
                pthread_mutex_lock(&d->lock);
                snprintf(d->ntp_status, sizeof(d->ntp_status), "%s", err[0] ? err : "NTP sync failed");
                pthread_mutex_unlock(&d->lock);
                wait_sec = (time(NULL) < 1700000000L) ? 15 : 300;
            }
        } else {
            wait_sec = 30;
        }
        for (int s = 0; s < wait_sec && !g_stop; ++s) {
            struct timespec sl = {1, 0};
            nanosleep(&sl, NULL);
        }
    }
    return NULL;
}

static void build_ntp_json(TxDaemon* d, char* out, size_t sz) {
    char dns_s[96], gw_s[48];
    int has_gw = 0;
    get_dns_and_gw_info(dns_s, sizeof(dns_s), gw_s, sizeof(gw_s), &has_gw);
    pthread_mutex_lock(&d->lock);
    int en = d->ntp_enabled;
    int synced = d->ntp_synced || (time(NULL) >= 1700000000L);
    long long last_s = d->ntp_last_sync;
    char srv[96], st[128];
    snprintf(srv, sizeof(srv), "%s", d->ntp_server);
    snprintf(st, sizeof(st), "%s", d->ntp_status);
    pthread_mutex_unlock(&d->lock);
    snprintf(out, sz,
             "{\"ok\":true,\"enabled\":%s,\"server\":\"%s\",\"synced\":%s,"
             "\"last_sync\":%lld,\"device_time\":%lld,\"status\":\"%s\","
             "\"dns_servers\":\"%s\",\"has_gateway\":%s,\"gateway\":\"%s\"}",
             en ? "true" : "false", srv, synced ? "true" : "false",
             last_s, (long long)time(NULL), st,
             dns_s, has_gw ? "true" : "false", gw_s);
}

// The RTMP port is served by dvbt_rtmp_front.h; ffmpeg listens behind it, on this machine only
static RtmpFront g_rtmp_front;
static int rtmp_front_enabled(void* arg) {
    TxDaemon* d = (TxDaemon*)arg;
    pthread_mutex_lock(&d->lock);
    int en = !d->sdr_disarmed;
    pthread_mutex_unlock(&d->lock);
    return en;
}

// Lightweight zero-transcode CBR RTMP (:1935) -> local TCP (:5000) MPEG-TS remux supervisor
static void* rtmp_remux_thread(void* arg) {
    TxDaemon* d = (TxDaemon*)arg;
    const char* bin = NULL;
    if (access("/usr/bin/ffmpeg_remux", X_OK) == 0) bin = "/usr/bin/ffmpeg_remux";
    else if (access("/boot/dvbt/ffmpeg_remux", X_OK) == 0) bin = "/boot/dvbt/ffmpeg_remux";
    if (!bin) {
        fprintf(stderr, "[rtmp] ffmpeg_remux not found; RTMP :1935 listener disabled (UDP :%d / TCP :%d active)\n",
                d->udp_port, d->tcp_port);
        return NULL;
    }

    char rtmp_url[160], tcp_url[128], cur_key[48];
    snprintf(tcp_url, sizeof(tcp_url), "tcp://127.0.0.1:%d", d->tcp_port);

    pthread_mutex_lock(&d->lock);
    d->rtmp_ready = 1;
    if (!d->rtmp_key[0]) {
        dvbt_stream_key_generate(d->rtmp_key, sizeof(d->rtmp_key));
        d->rtmp_key_generated = 1;
        tx_rf_prefs_save(d);
    }
    snprintf(cur_key, sizeof(cur_key), "%s", d->rtmp_key);
    pthread_mutex_unlock(&d->lock);
    fprintf(stderr, "[rtmp] Onboard zero-transcode CBR RTMP remuxer listening on rtmp://0.0.0.0:%d/live/<key> -> %s\n",
            d->rtmp_port, tcp_url);

    g_rtmp_front.port = d->rtmp_port;
    g_rtmp_front.up_port = d->rtmp_port + 10000;
    g_rtmp_front.enabled = rtmp_front_enabled;
    g_rtmp_front.arg = d;
    g_rtmp_front.stop = &g_stop;
    pthread_t front_tid;
    if (pthread_create(&front_tid, NULL, rtmp_front_thread, &g_rtmp_front) != 0) {
        fprintf(stderr, "[rtmp] cannot start the RTMP input\n");
        return NULL;
    }

    int bsf_level = 0;   // how much of the H.264 timing ffmpeg is asked to change, see codec_rtmp_bsf_level()
    while (!g_stop) {
        pthread_mutex_lock(&d->lock);
        int disarmed = d->sdr_disarmed;
        int cur_mux = dvbt_muxrate_bps(d->bw_mhz, d->fec_code, d->gi_sel, d->mod_code);
        snprintf(cur_key, sizeof(cur_key), "%s", d->rtmp_key);
        d->rtmp_ready = disarmed ? 0 : 1;
        pthread_mutex_unlock(&d->lock);
        if (disarmed) {
            struct timespec slp = {0, 100000000L}; // 100 ms idle while SDR disarmed
            nanosleep(&slp, NULL);
            continue;
        }
        snprintf(rtmp_url, sizeof(rtmp_url), "rtmp://127.0.0.1:%d/live/%s", g_rtmp_front.up_port, cur_key);
        int cur_mux_mode = g_mux.enabled;
        char mux_str[32];
        snprintf(mux_str, sizeof(mux_str), "%d", cur_mux);
        // Bitstream filters are per codec and ffmpeg wants them before it has seen the publisher: start
        // with the codec of the last publisher (H.264 at boot), read ffmpeg's log through a pipe, and when
        // it names another codec start again with that codec's filters. The publisher does not notice: the
        // front end keeps its connection and sends the new ffmpeg the stream from its start.
        int cur_codec = __atomic_load_n(&g_rtmp_codec, __ATOMIC_RELAXED);
        const char* bsf_v = codec_rtmp_bsf_level(cur_codec, bsf_level);
        CodecLogScan log_scan;
        codec_log_start(&log_scan, cur_key);
        int log_fd[2] = {-1, -1};
        if (pipe2(log_fd, O_CLOEXEC) != 0) { log_fd[0] = log_fd[1] = -1; }
        else (void)fcntl(log_fd[0], F_SETFL, fcntl(log_fd[0], F_GETFL) | O_NONBLOCK);

        __atomic_store_n(&g_rtmp_front.output_open, 0, __ATOMIC_RELEASE);
        pid_t pid = fork();
        if (pid == 0) {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
            int dnw = open("/dev/null", O_WRONLY);
            if (dnw >= 0) { dup2(dnw, STDOUT_FILENO); dup2(dnw, STDERR_FILENO); close(dnw); }   // no log without the pipe: it has the key
            if (log_fd[1] >= 0) { dup2(log_fd[1], STDERR_FILENO); close(log_fd[1]); close(log_fd[0]); }
            execl(bin, "ffmpeg_remux",
                  "-hide_banner", "-nostats", "-loglevel", "info",
                  "-listen", "1", "-fflags", "+nobuffer+genpts+discardcorrupt", "-flags", "low_delay",
                  "-probesize", "131072", "-analyzeduration", "200000",
                  "-i", rtmp_url,
                  "-map", "0:v:0", "-map", "0:a:0?",
                  "-c:v", "copy", "-c:a", "copy",
                  "-bsf:v", bsf_v,
                  "-flush_packets", "1", "-muxdelay", "0.35", "-muxpreload", "0.35", "-max_interleave_delta", "200000",
                  "-f", "mpegts", "-mpegts_flags", "+resend_headers",
                  "-mpegts_transport_stream_id", "435",
                  "-mpegts_original_network_id", "435",
                  "-mpegts_service_id", "435",
                  "-mpegts_pmt_start_pid", "0x0640",
                  "-mpegts_start_pid", "0x0641",
                  // mux mode: VBR (the multiplexer schedules the channel; CBR null padding would fill it)
                  cur_mux_mode ? "-pcr_period" : "-muxrate", cur_mux_mode ? "20" : mux_str,
                  "-pcr_period", "20", "-pat_period", "0.08", "-sdt_period", "0.20",
                  tcp_url, (char*)NULL);
            _exit(127);
        }
        if (log_fd[1] >= 0) { close(log_fd[1]); log_fd[1] = -1; }
        if (pid > 0) {
            pthread_mutex_lock(&d->lock);
            d->rtmp_pid = pid;
            pthread_mutex_unlock(&d->lock);
            int st = 0;
            while (!g_stop) {
                int seen = codec_log_pump(log_fd[0], &log_scan);
                if (log_scan.output) __atomic_store_n(&g_rtmp_front.output_open, 1, __ATOMIC_RELEASE);
                if (codec_rtmp_supported(seen) && seen != cur_codec) {
                    fprintf(stderr, "[rtmp] publisher sends %s, remuxer was started for %s: restarting with %s filters\n",
                            codec_name(seen), codec_name(cur_codec), codec_name(seen));
                    __atomic_store_n(&g_rtmp_codec, seen, __ATOMIC_RELAXED);
                    kill(pid, SIGTERM);
                    waitpid(pid, &st, 0);
                    break;
                }
                pid_t r = waitpid(pid, &st, WNOHANG);
                if (r == pid || r < 0) break;
                pthread_mutex_lock(&d->lock);
                int disarmed_now = d->sdr_disarmed;
                int want_mux = dvbt_muxrate_bps(d->bw_mhz, d->fec_code, d->gi_sel, d->mod_code);
                int key_changed = (strcmp(cur_key, d->rtmp_key) != 0);
                pthread_mutex_unlock(&d->lock);
                if (disarmed_now || want_mux != cur_mux || key_changed || g_mux.enabled != cur_mux_mode) {
                    kill(pid, SIGTERM);
                    waitpid(pid, &st, 0);
                    break;
                }
                struct timespec slp = {0, 100000000L}; // 100 ms
                nanosleep(&slp, NULL);
            }
            if (g_stop) {
                kill(pid, SIGTERM);
                waitpid(pid, &st, 0);
            }
            pthread_mutex_lock(&d->lock);
            d->rtmp_pid = -1;
            pthread_mutex_unlock(&d->lock);
            // what ffmpeg wrote before it exited (a wrong-codec start fails as soon as the output is set up)
            int seen = codec_log_pump(log_fd[0], &log_scan);
            int tail = codec_log_feed(&log_scan, "\n", 1);   // a last line without its end
            if (tail) seen = tail;
            if (codec_rtmp_supported(seen) && seen != cur_codec) {
                fprintf(stderr, "[rtmp] publisher sent %s, remuxer was started for %s: next start uses %s filters\n",
                        codec_name(seen), codec_name(cur_codec), codec_name(seen));
                __atomic_store_n(&g_rtmp_codec, seen, __ATOMIC_RELAXED);
            }
            if (log_scan.refused && cur_codec == VC_H264 && bsf_level < CODEC_RTMP_BSF_LEVELS - 1) {
                bsf_level++;
                fprintf(stderr, "[rtmp] ffmpeg cannot change the timing in this H.264 stream: next start uses %s\n",
                        codec_rtmp_bsf_level(VC_H264, bsf_level));
            }
        }
        if (log_fd[0] >= 0) close(log_fd[0]);
        if (!g_stop) {
            struct timespec slp = {0, 200000000L}; // 200 ms before re-arming RTMP listener
            nanosleep(&slp, NULL);
        }
    }
    return NULL;
}

// ============================================================================
// Lightweight HTTP Control Server on :8089 (Standalone Onboard TX Web UI)
// ============================================================================
static void send_all(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) break;
        p += n; len -= (size_t)n;
    }
}

static int json_get_double(const char* b, const char* k, double* out) {
    char pat[64]; snprintf(pat, sizeof(pat), "\"%s\"", k);
    const char* p = strstr(b, pat); if (!p) return -1;
    p = strchr(p + strlen(pat), ':'); if (!p) return -1;
    *out = strtod(p + 1, NULL); return 0;
}

static int json_get_bool(const char* b, const char* k, int* out) {
    char pat[64]; snprintf(pat, sizeof(pat), "\"%s\"", k);
    const char* p = strstr(b, pat); if (!p) return -1;
    p = strchr(p + strlen(pat), ':'); if (!p) return -1;
    while (*p == ':' || *p == ' ') p++;
    if (strncmp(p, "true", 4) == 0 || *p == '1') { *out = 1; return 0; }
    if (strncmp(p, "false", 5) == 0 || *p == '0') { *out = 0; return 0; }
    return -1;
}

static int json_get_str(const char* b, const char* k, char* out, size_t len) {
    char pat[64]; snprintf(pat, sizeof(pat), "\"%s\"", k);
    const char* p = strstr(b, pat); if (!p) return -1;
    p = strchr(p + strlen(pat), ':'); if (!p) return -1;
    p = strchr(p, '"'); if (!p) return -1; p++;
    const char* q = strchr(p, '"'); if (!q) return -1;
    size_t n = (size_t)(q - p); if (n >= len) n = len - 1;
    memcpy(out, p, n); out[n] = '\0'; return 0;
}

// Like json_get_str, but finds the real closing quote and decodes the JSON escapes (\" \\ \/ \b \f \n \r
// \t, \uXXXX: ASCII kept, anything else becomes '?'). Control characters are dropped. Used for free text.
static int json_get_str_dec(const char* b, const char* k, char* out, size_t len) {
    char pat[64]; snprintf(pat, sizeof(pat), "\"%s\"", k);
    const char* p = strstr(b, pat); if (!p) return -1;
    p = strchr(p + strlen(pat), ':'); if (!p) return -1;
    p = strchr(p, '"'); if (!p) return -1; p++;
    size_t o = 0;
    for (; *p && *p != '"'; ++p) {
        char c = *p;
        if (c == '\\') {
            ++p;
            switch (*p) {
            case '"': c = '"'; break;   case '\\': c = '\\'; break; case '/': c = '/'; break;
            case 'b': case 'f': case 'n': case 'r': case 't': c = ' '; break;
            case 'u': {
                unsigned v = 0; int ok = 1;
                for (int i = 1; i <= 4; ++i) {
                    char h = p[i];
                    if (h >= '0' && h <= '9') v = v * 16 + (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') v = v * 16 + (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') v = v * 16 + (unsigned)(h - 'A' + 10);
                    else { ok = 0; break; }
                }
                if (!ok) return -1;
                p += 4;
                c = (v >= 0x20 && v < 0x7F) ? (char)v : '?';
                break;
            }
            default: return -1;
            }
        }
        if ((unsigned char)c < 0x20) continue;
        if (o + 1 < len) out[o++] = c;
    }
    if (*p != '"') return -1;
    out[o] = '\0';
    return 0;
}


// ============================================================================
// Repeater multiplexer: configuration, persistence and extra-source ingest
// ============================================================================
// Flat JSON keys (POST /api/mux/config merges only the keys it gets):
//   enabled, default_service (0..3), default_audio, network_name,
//   s<i>_enabled, s<i>_port (UDP, sources 1..3), s<i>_name, s<i>_provider, s<i>_lcn, s<i>_cap_kbps,
//   s<i>_lang, s<i>_label (first audio), s<i>_event, s<i>_event_text,
//   aux_enabled, aux_port, aux_group, aux_testcard, aux_testcard_codec (h264 | hevc), aux_lang, aux_label, aux_cap_kbps, default_audio_pid
//   (repeater aux input and default audio; also set by POST /api/repeater/config, see doc/dvbt_repeater_dev.md)
static void mux_defaults(Mux* m) {
    m->n_src = MUX_MAX_SRC;
    m->enabled = 0;
    m->default_src = 0;
    m->default_audio = 0;
    for (int i = 0; i < MUX_MAX_SRC; ++i) {
        MuxSource* s = &m->src[i];
        s->enabled = (i <= 1);
        snprintf(s->kind, sizeof(s->kind), "%s", i == 0 ? "main" : "udp");
        s->port = (i == 0) ? 0 : 5001 + i;              // 5002, 5003, 5004
        s->cap_kbps = (i == 0) ? 0 : 800;
        snprintf(s->audio_lang[0], sizeof(s->audio_lang[0]), "eng");
        snprintf(s->audio_label[0], sizeof(s->audio_label[0]), "%s", i == 0 ? "RTMP" : (i == 1 ? "IAX" : ""));
    }
}

// A PID value: 1605, "1605" or "0x645". Returns it if 0 (= automatic) or 0x20..0x1FFE, else -1.
static int json_get_pid(const char* b, const char* key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* k = strstr(b, pat);
    if (!k || (k = strchr(k + strlen(pat), ':')) == NULL) return -1;
    while (*k == ':' || *k == ' ') k++;
    const char* v = (*k == '"') ? k + 1 : k;
    char* e = NULL;
    long pid = strtol(v, &e, 0);
    if (!e || e == v) return -1;
    return (pid == 0 || (pid >= 0x20 && pid < 0x1FFF)) ? (int)pid : -1;
}

// Repeater keys (also accepted by POST /api/mux/config): aux_enabled, aux_port, aux_group, aux_testcard, aux_testcard_codec,
// aux_lang, aux_label, aux_cap_kbps, default_audio_pid. Caller holds m->lock.
static void mux_aux_config_apply_locked(Mux* m, const char* b) {
    int iv;
    double dv;
    char sv[96];
    if (json_get_bool(b, "aux_enabled", &iv) == 0) m->aux.enabled = iv;
    if (json_get_double(b, "aux_port", &dv) == 0 && (dv == 0 || (dv >= 1024 && dv < 65536 && dv != 5000))) m->aux.port = (int)dv;
    if (json_get_str_dec(b, "aux_group", sv, sizeof(sv)) == 0) {
        struct in_addr ga;
        if (!sv[0]) m->aux.group[0] = '\0';
        else if (inet_pton(AF_INET, sv, &ga) == 1 && IN_MULTICAST(ntohl(ga.s_addr)))
            snprintf(m->aux.group, sizeof(m->aux.group), "%.15s", sv);
    }
    if (json_get_bool(b, "aux_testcard", &iv) == 0) m->aux.testcard = iv;
    if (json_get_str_dec(b, "aux_testcard_codec", sv, sizeof(sv)) == 0 && (!strcmp(sv, "h264") || !strcmp(sv, "hevc")))
        m->aux.card_hevc = sv[0] == 'h' && sv[1] == 'e';
    if (json_get_str_dec(b, "aux_lang", sv, sizeof(sv)) == 0) snprintf(m->aux.lang, sizeof(m->aux.lang), "%.3s", sv);
    if (json_get_str_dec(b, "aux_label", sv, sizeof(sv)) == 0) snprintf(m->aux.label, sizeof(m->aux.label), "%.12s", sv);
    if (json_get_double(b, "aux_cap_kbps", &dv) == 0 && dv >= 0 && dv <= 20000) m->aux.cap_kbps = (int)dv;
    {
        int pid = json_get_pid(b, "default_audio_pid");
        if (pid >= 0) m->default_audio_pid = (uint16_t)pid;
    }
    {
        MuxSource* a = &m->aux.s;
        pthread_mutex_lock(&a->lock);
        a->cap_kbps = m->aux.cap_kbps;
        pthread_mutex_unlock(&a->lock);
        mux_reserve_aux(m);                          // the input's audio PIDs step around 0x644 / 0x645
    }
}


static void mux_config_apply(Mux* m, const char* b) {
    int iv;
    double dv;
    char sv[96], key[32];
    pthread_mutex_lock(&m->lock);
    if (json_get_bool(b, "enabled", &iv) == 0) m->enabled = iv;
    if (json_get_double(b, "default_service", &dv) == 0 && dv >= 0 && dv < MUX_MAX_SRC) m->default_src = (int)dv;
    if (json_get_double(b, "default_audio", &dv) == 0 && dv >= 0 && dv < 4) m->default_audio = (int)dv;
    if (json_get_str_dec(b, "network_name", sv, sizeof(sv)) == 0) snprintf(m->network_name, sizeof(m->network_name), "%.32s", sv);
    for (int i = 0; i < MUX_MAX_SRC; ++i) {
        MuxSource* s = &m->src[i];
        pthread_mutex_lock(&s->lock);
#define MUXK(name) (snprintf(key, sizeof(key), "s%d_" name, i), key)
        if (json_get_bool(b, MUXK("enabled"), &iv) == 0) s->enabled = iv;
        if (i > 0 && json_get_double(b, MUXK("port"), &dv) == 0 && dv >= 1024 && dv < 65536) s->port = (int)dv;
        if (json_get_str_dec(b, MUXK("name"), sv, sizeof(sv)) == 0) snprintf(s->name, sizeof(s->name), "%.48s", sv);
        if (json_get_str_dec(b, MUXK("provider"), sv, sizeof(sv)) == 0) snprintf(s->provider, sizeof(s->provider), "%.32s", sv);
        if (json_get_double(b, MUXK("lcn"), &dv) == 0 && dv >= 1 && dv <= 999) s->lcn = (uint16_t)dv;
        if (json_get_double(b, MUXK("cap_kbps"), &dv) == 0 && dv >= 0 && dv <= 20000) s->cap_kbps = (int)dv;
        if (json_get_str_dec(b, MUXK("lang"), sv, sizeof(sv)) == 0) snprintf(s->audio_lang[0], sizeof(s->audio_lang[0]), "%.3s", sv);
        if (json_get_str_dec(b, MUXK("label"), sv, sizeof(sv)) == 0) snprintf(s->audio_label[0], sizeof(s->audio_label[0]), "%.12s", sv);
        if (json_get_str_dec(b, MUXK("event"), sv, sizeof(sv)) == 0) snprintf(s->ev_name, sizeof(s->ev_name), "%.47s", sv);
        if (json_get_str_dec(b, MUXK("event_text"), sv, sizeof(sv)) == 0) snprintf(s->ev_text, sizeof(s->ev_text), "%.95s", sv);
#undef MUXK
        if (i == 0) s->enabled = 1;                      // the main input is always service 1
        pthread_mutex_unlock(&s->lock);
    }
    // repeater: aux input merged into service 1, default audio PID (doc/dvbt_repeater_dev.md)
    mux_aux_config_apply_locked(m, b);
    pthread_mutex_unlock(&m->lock);
}

static int mux_config_json(Mux* m, char* out, size_t sz) {
    size_t pos = 0;
#define MJ(...) do { int _n = snprintf(out + pos, pos < sz ? sz - pos : 0, __VA_ARGS__); if (_n > 0) pos += (size_t)_n; } while (0)
    pthread_mutex_lock(&m->lock);
    char e0[200], e1[200], e2[200], e3[32], e4[64], e5[200], e6[400], e7[32];
    MJ("{\"enabled\":%s,\"default_service\":%d,\"default_audio\":%d,\"network_name\":\"%s\"",
       m->enabled ? "true" : "false", m->default_src, m->default_audio, mux_json_esc(m->network_name, e0, sizeof(e0)));
    for (int i = 0; i < MUX_MAX_SRC; ++i) {
        MuxSource* s = &m->src[i];
        pthread_mutex_lock(&s->lock);
        MJ(",\"s%d_enabled\":%s,\"s%d_kind\":\"%s\",\"s%d_port\":%d,\"s%d_name\":\"%s\",\"s%d_provider\":\"%s\","
           "\"s%d_lcn\":%u,\"s%d_cap_kbps\":%d,\"s%d_lang\":\"%s\",\"s%d_label\":\"%s\",\"s%d_event\":\"%s\","
           "\"s%d_event_text\":\"%s\",\"s%d_service_id\":%u,\"s%d_pmt_pid\":%u",
           i, s->enabled ? "true" : "false", i, mux_json_esc(s->kind, e7, sizeof(e7)), i, s->port,
           i, mux_json_esc(s->name, e1, sizeof(e1)), i, mux_json_esc(s->provider, e2, sizeof(e2)), i, s->lcn,
           i, s->cap_kbps, i, mux_json_esc(s->audio_lang[0], e3, sizeof(e3)),
           i, mux_json_esc(s->audio_label[0], e4, sizeof(e4)), i, mux_json_esc(s->ev_name, e5, sizeof(e5)),
           i, mux_json_esc(s->ev_text, e6, sizeof(e6)),
           i, s->sid, i, s->pid_base);
        pthread_mutex_unlock(&s->lock);
    }
    MJ(",\"aux_enabled\":%s,\"aux_port\":%d,\"aux_group\":\"%s\",\"aux_testcard\":%s,\"aux_testcard_codec\":\"%s\",\"aux_lang\":\"%s\","
       "\"aux_label\":\"%s\",\"aux_cap_kbps\":%d,\"default_audio_pid\":%u",
       m->aux.enabled ? "true" : "false", m->aux.port, mux_json_esc(m->aux.group, e1, sizeof(e1)),
       m->aux.testcard ? "true" : "false", m->aux.card_hevc ? "hevc" : "h264", mux_json_esc(m->aux.lang, e3, sizeof(e3)),
       mux_json_esc(m->aux.label, e4, sizeof(e4)), m->aux.cap_kbps, m->default_audio_pid);
    MJ("}");
    pthread_mutex_unlock(&m->lock);
#undef MJ
    return (int)pos;
}

static const char* mux_cfg_path(void) {
    return (dvbt_boot_sd_mounted() && access("/boot/dvbt", W_OK) == 0) ? MUX_CFG_FILE : "/tmp/dvbt_mux.json";
}

static void mux_config_save(Mux* m) {
    char j[8192];
    int n = mux_config_json(m, j, sizeof(j));
    const char* path = mux_cfg_path();
    char tmp[96];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    size_t w = fwrite(j, 1, (size_t)n, f);
    fclose(f);
    if (w == (size_t)n) (void)rename(tmp, path);
}

static void mux_config_load(Mux* m) {
    const char* paths[2] = {MUX_CFG_FILE, "/tmp/dvbt_mux.json"};
    for (int i = 0; i < 2; ++i) {
        FILE* f = fopen(paths[i], "r");
        if (!f) continue;
        char b[8192];
        size_t n = fread(b, 1, sizeof(b) - 1, f);
        fclose(f);
        b[n] = '\0';
        mux_config_apply(m, b);
        fprintf(stderr, "[mux] config loaded from %s (mux mode %s)\n", paths[i], m->enabled ? "ON" : "off");
        return;
    }
}

// ============================================================================
// Repeater settings and operating mode (/api/repeater/*, doc/dvbt_repeater_dev.md)
// ============================================================================
// POST /api/repeater/config: only these keys (an operator may set them; the other mux keys stay admin-only):
//   service_name, provider_name (service 1 in the SDT; "" = the callsign / "TEZUKA"), and the aux_* keys and
//   default_audio_pid of mux_aux_config_apply_locked(). Persisted in mux.json with the mux settings.
static void repeater_config_apply(Mux* m, const char* b) {
    char sv[96];
    pthread_mutex_lock(&m->lock);
    MuxSource* s0 = &m->src[0];
    pthread_mutex_lock(&s0->lock);
    if (json_get_str_dec(b, "service_name", sv, sizeof(sv)) == 0) snprintf(s0->name, sizeof(s0->name), "%.32s", sv);
    if (json_get_str_dec(b, "provider_name", sv, sizeof(sv)) == 0) snprintf(s0->provider, sizeof(s0->provider), "%.32s", sv);
    pthread_mutex_unlock(&s0->lock);
    mux_aux_config_apply_locked(m, b);
    pthread_mutex_unlock(&m->lock);
}

static int repeater_config_json(Mux* m, char* out, size_t sz) {
    char e1[200], e2[200], e3[64], e4[32], e5[64], e6[200];
    pthread_mutex_lock(&m->lock);
    MuxSource* s0 = &m->src[0];
    pthread_mutex_lock(&s0->lock);
    char nm[49];
    mux_service_name(m, s0, 0, nm, sizeof(nm));
    int n = snprintf(out, sz,
        "{\"ok\":true,\"service_name\":\"%s\",\"provider_name\":\"%s\",\"service_name_on_air\":\"%s\","
        "\"aux_enabled\":%s,\"aux_port\":%d,\"aux_group\":\"%s\",\"aux_testcard\":%s,\"aux_testcard_codec\":\"%s\",\"aux_lang\":\"%s\","
        "\"aux_label\":\"%s\",\"aux_cap_kbps\":%d,\"default_audio_pid\":%u,\"mux_enabled\":%s}",
        mux_json_esc(s0->name, e1, sizeof(e1)), mux_json_esc(s0->provider, e2, sizeof(e2)),
        mux_json_esc(nm, e6, sizeof(e6)),
        m->aux.enabled ? "true" : "false", m->aux.port, mux_json_esc(m->aux.group, e3, sizeof(e3)),
        m->aux.testcard ? "true" : "false", m->aux.card_hevc ? "hevc" : "h264", mux_json_esc(m->aux.lang, e4, sizeof(e4)),
        mux_json_esc(m->aux.label, e5, sizeof(e5)), m->aux.cap_kbps, m->default_audio_pid,
        m->enabled ? "true" : "false");
    pthread_mutex_unlock(&s0->lock);
    pthread_mutex_unlock(&m->lock);
    return n;
}

static int tx_standard_parse(const char* s) {   // 0 = DVB-T, 1 = DVB-T2, 2 = FM ATV, 3 = AM ATV, -1 = none of them
    if (!strcasecmp(s, "amatv") || !strcasecmp(s, "am-atv")) return 3;
    if (!strcasecmp(s, "fmatv") || !strcasecmp(s, "fm-atv")) return 2;
    if (!strcasecmp(s, "dvbt") || !strcasecmp(s, "dvb-t")) return 0;
    if (!strcasecmp(s, "dvbt2") || !strcasecmp(s, "dvb-t2")) return 1;
    return -1;
}

// The fm_... fields of a request over the settings in *s. -1: one of them is not valid.
static int fm_set_parse(const char* b, FmSet* s) {
    char v[16] = "";
    if (json_get_str(b, "fm_line_standard", v, sizeof(v)) == 0) {
        if (!strcasecmp(v, "ntsc")) s->pal = 0; else if (!strcasecmp(v, "pal")) s->pal = 1; else return -1;
    }
    if (json_get_str(b, "fm_polarity", v, sizeof(v)) == 0) {
        if (!strcasecmp(v, "normal")) s->inverted = 0; else if (!strcasecmp(v, "inverted")) s->inverted = 1; else return -1;
    }
    if (strstr(b, "\"fm_video_emphasis\"") && json_get_bool(b, "fm_video_emphasis", &s->emphasis) != 0) return -1;
    (void)json_get_double(b, "fm_deviation_mhz", &s->dev_mhz);
    (void)json_get_double(b, "fm_sound_mhz", &s->sound_mhz);
    (void)json_get_double(b, "fm_sound_deviation_khz", &s->sound_dev_khz);
    return fm_set_valid(s) ? 0 : -1;
}
static int am_set_parse(const char* b, AmSet* s) {      // likewise, am_...
    char v[16] = "";
    if (json_get_str(b, "am_line_standard", v, sizeof(v)) == 0) {
        if (!strcasecmp(v, "ntsc")) s->pal = 0; else if (!strcasecmp(v, "pal")) s->pal = 1; else return -1;
    }
    if (json_get_str(b, "am_sideband", v, sizeof(v)) == 0) {
        if (!strcasecmp(v, "vsb")) s->dsb = 0; else if (!strcasecmp(v, "dsb")) s->dsb = 1; else return -1;
    }
    if (strstr(b, "\"am_sound\"") && json_get_bool(b, "am_sound", &s->sound) != 0) return -1;
    return 0;
}
#define AM_MODE_ERR "{\"ok\":false,\"code\":\"bad_mode\",\"error\":\"This AM ATV setting is not available (GET /api/tx/modes?standard=amatv lists them).\"}"
#define AM_UNSUPPORTED_ERR "{\"ok\":false,\"code\":\"am_unsupported\",\"am_supported\":false,\"error\":\"This FPGA bitstream has no AM ATV transmitter.\"}"
#define BAD_STANDARD_ERR "{\"ok\":false,\"code\":\"bad_standard\",\"error\":\"standard must be dvbt, dvbt2, fmatv or amatv.\"}"
#define FM_MODE_ERR "{\"ok\":false,\"code\":\"bad_mode\",\"error\":\"This FM ATV setting is not available (GET /api/tx/modes?standard=fmatv lists them).\"}"
#define FM_UNSUPPORTED_ERR "{\"ok\":false,\"code\":\"fm_unsupported\",\"fm_supported\":false,\"error\":\"This FPGA bitstream has no FM ATV transmitter.\"}"

// The object "fm" of the standard and status replies. d->lock held.
static const char* fm_json(const TxDaemon* d, char* out, size_t sz) {
    const TxFpga* f = d->fpga;
    snprintf(out, sz,
             "{\"supported\":%s,\"line_standard\":\"%s\",\"deviation_mhz\":%.3g,\"sound_mhz\":%.3g,\"sound_deviation_khz\":%.3g,"
             "\"video_emphasis\":%s,\"polarity\":\"%s\",\"width_mhz\":%.1f,\"max_width\":720,\"max_height\":%d,"
             "\"picture_width\":%d,\"picture_height\":%d,\"pictures\":%llu,\"repeated\":%llu,\"skipped\":%llu,\"missed_lines\":%u,\"error\":\"%s\"}",
             tx_fpga_has_fm(f) ? "true" : "false", g_fm.pal ? "pal" : "ntsc", g_fm.dev_mhz, g_fm.sound_mhz, g_fm.sound_dev_khz,
             g_fm.emphasis ? "true" : "false", g_fm.inverted ? "inverted" : "normal", fm_width_mhz(&g_fm), g_fm.pal ? 576 : 480,
             g_fm_st.w, g_fm_st.h, g_fm_st.pics, g_fm_st.repeat, g_fm_st.skip,
             tx_fpga_has_fm(f) ? f->fm[FMTX_REG_MISSED / 4] : 0U, g_fm_st.too_big ? "picture_size" : "");
    return out;
}

// The object "am" of the same replies. d->lock held.
static const char* am_json(const TxDaemon* d, char* out, size_t sz) {
    const int on = g_tx_standard == 3;
    snprintf(out, sz, "{\"supported\":%s,\"line_standard\":\"%s\",\"sideband\":\"%s\",\"sound\":%s,\"sound_mhz\":%.3g,\"width_mhz\":%.3g,\"max_width\":720,\"max_height\":%d,"
             "\"picture_width\":%d,\"picture_height\":%d,\"pictures\":%llu,\"repeated\":%llu,\"skipped\":%llu,\"error\":\"%s\"}",
             tx_fpga_has_am(d->fpga) ? "true" : "false", g_am.pal ? "pal" : "ntsc", g_am.dsb ? "dsb" : "vsb", g_am.sound ? "true" : "false",
             am_sound_mhz(g_am.pal), am_width_mhz(&g_am), g_am.pal ? 576 : 480, on ? g_fm_st.w : 0, on ? g_fm_st.h : 0,
             on ? g_fm_st.pics : 0ULL, on ? g_fm_st.repeat : 0ULL, on ? g_fm_st.skip : 0ULL, on && g_fm_st.too_big ? "picture_size" : "");
    return out;
}

// The input standard the receive daemon saved (its RX_STD_FILE): 1 = DVB-T2. It only takes DVB-T2 on a
// bitstream that has it, and both directions come in the same bitstream.
static int rx_standard_saved(const TxFpga* f) {
    const char* p = getenv("DVBT_RX_STD_FILE");
    char b[16] = "";
    FILE* fp = tx_fpga_has_t2(f) ? fopen((p && *p) ? p : "/boot/dvbt/rx_standard", "r") : NULL;
    if (!fp) return 0;
    if (!fgets(b, sizeof(b), fp)) b[0] = '\0';
    fclose(fp);
    return strncmp(b, "dvbt2", 5) == 0;
}

// GET and POST /api/tx/standard (doc/dvbt_api_standard.md): the transmit standard, the bandwidth and the DVB-T2
// mode, without keying. POST sets nothing else and never starts a transmission: want_run, auto_key and the ring stay
// as they are. All of the request is checked before any of it is applied.
static void tx_standard_json(TxDaemon* d, char* out, size_t sz) {
    pthread_mutex_lock(&d->lock);
    int have = tx_fpga_has_t2(d->fpga), have_fm = tx_fpga_has_fm(d->fpga), have_am = tx_fpga_has_am(d->fpga);
    char fmj[512], amj[400];
    snprintf(out, sz,
             "{\"ok\":true,\"standard\":\"%s\",\"t2_supported\":%s,\"standards\":[\"dvbt\"%s%s%s],"
             "\"fm_supported\":%s,\"fm\":%s,\"am_supported\":%s,\"am\":%s,\"t2_bandwidths_mhz\":%s,"
             "\"t2_modulation\":\"%s\",\"t2_rate\":\"%s\",\"t2_pp\":%d,\"t2_frame_ms\":%d,\"t2_ti\":%d,"
             "\"modulation\":\"%s\",\"fec_rate\":\"%s\",\"bw_mhz\":%.3g,\"gi_str\":\"%s\","
             "\"muxrate_bps\":%d,\"on_air\":%s}",
             tx_std_str(g_tx_standard), have ? "true" : "false", have ? ",\"dvbt2\"" : "", have_fm ? ",\"fmatv\"" : "", have_am ? ",\"amatv\"" : "",
             have_fm ? "true" : "false", fm_json(d, fmj, sizeof(fmj)), have_am ? "true" : "false", am_json(d, amj, sizeof(amj)), t2_bw_json(),
             t2_mod_str(g_t2_mod), t2_cod_str(g_t2_cod), g_t2_pp, g_t2_frame_ms, g_t2_ti,
             mod_code_to_str(d->mod_code), fec_code_to_str(d->fec_code), d->bw_mhz, gi_sel_to_str(d->gi_sel),
             dvbt_muxrate_bps(d->bw_mhz, d->fec_code, d->gi_sel, d->mod_code), d->on_air ? "true" : "false");
    pthread_mutex_unlock(&d->lock);
}

// Returns the HTTP status; `out` is the reply, and *changed is set when a setting changed.
static int tx_standard_post(TxDaemon* d, const char* body, char* out, size_t sz, int* changed) {
    char v[16] = "";
    double n;
    *changed = 0;
    int std = (json_get_str(body, "standard", v, sizeof(v)) == 0) ? tx_standard_parse(v) : -1;
    if (std < 0) {
        snprintf(out, sz, BAD_STANDARD_ERR);
        return 400;
    }
    int mod = g_t2_mod, cod = g_t2_cod, pp = g_t2_pp, fms = g_t2_frame_ms, ti = g_t2_ti, bad = 0;
    if (json_get_str(body, "t2_modulation", v, sizeof(v)) == 0) { mod = t2_parse_mod(v); bad |= mod < 0; }
    if (json_get_str(body, "t2_rate", v, sizeof(v)) == 0) { cod = t2_parse_cod(v); bad |= cod < 0; }
    if (json_get_double(body, "t2_pp", &n) == 0) { pp = (int)n; bad |= !(n >= 0.0 && n <= 7.0 && n != 6.0); }
    if (json_get_double(body, "t2_frame_ms", &n) == 0) { fms = (int)n; bad |= !(n >= 10.0 && n <= 250.0); }
    if (json_get_double(body, "t2_ti", &n) == 0) { ti = n == 1.0; bad |= !(n == 0.0 || n == 1.0); }
    double bw = -1.0;
    if (json_get_double(body, "bw_mhz", &bw) == 0) bad |= !((bw >= 0.95 || tx_bw_narrow_ok(bw)) && bw <= 8.05);
    else bw = -1.0;
    int rc = 200;
    pthread_mutex_lock(&d->lock);
    bw = bw < 0.0 ? d->bw_mhz : normalize_bw_mhz(bw);
    FmSet fs = g_fm;
    int fm_bad = fm_set_parse(body, &fs) != 0;
    AmSet as = g_am;
    int am_bad = am_set_parse(body, &as) != 0;
    int diff = !dvbt_bw_same(bw, d->bw_mhz) || std != g_tx_standard || mod != g_t2_mod || cod != g_t2_cod || pp != g_t2_pp || fms != g_t2_frame_ms || ti != g_t2_ti ||
               !fm_set_same(&fs, &g_fm) || !am_set_same(&as, &g_am);
    dvbt2_cfg_t c;
    if (bad || (std == 1 && dvbt2_mod_default_cfg(&c, mod, cod, d->gi_sel & 3, pp, bw, (double)fms) != 0)) {
        snprintf(out, sz, "{\"ok\":false,\"code\":\"bad_mode\",\"error\":\"This DVB-T2 mode is not available (GET /api/tx/modes?standard=dvbt2 lists them).\"}");
        rc = 400;
    } else if (std == 2 && !tx_fpga_has_fm(d->fpga)) {
        snprintf(out, sz, FM_UNSUPPORTED_ERR);
        rc = 409;
    } else if (std == 3 && !tx_fpga_has_am(d->fpga)) {
        snprintf(out, sz, AM_UNSUPPORTED_ERR);
        rc = 409;
    } else if (fm_bad) {
        snprintf(out, sz, FM_MODE_ERR);
        rc = 400;
    } else if (am_bad) {
        snprintf(out, sz, AM_MODE_ERR);
        rc = 400;
    } else if (std == 1 && !tx_fpga_has_t2(d->fpga)) {
        snprintf(out, sz, "{\"ok\":false,\"code\":\"t2_unsupported\",\"t2_supported\":false,\"error\":\"This FPGA bitstream has no DVB-T2 transmit mode.\"}");
        rc = 409;
    } else if (std == 1 && !t2_bw_live(bw)) {
        snprintf(out, sz, T2_BW_ERR_FMT, t2_bw_json());
        rc = 409;
    } else if (diff && (d->on_air || d->keying)) {
        snprintf(out, sz, "{\"ok\":false,\"code\":\"on_air\",\"on_air\":true,\"error\":\"Stop transmitting before changing the standard.\"}");
        rc = 409;
    } else if (diff) {
        d->bw_mhz = bw;
        g_tx_standard = std;
        g_t2_mod = mod;
        g_t2_cod = cod;
        g_t2_pp = pp;
        g_t2_frame_ms = fms;
        g_t2_ti = ti;
        g_fm = fs;
        g_am = as;
        iq_gain_restore_locked(d);
        tx_rf_prefs_save(d);
        *changed = 1;
    }
    pthread_mutex_unlock(&d->lock);
    if (rc == 200) tx_standard_json(d, out, sz);
    return rc;
}

// GET /api/tx/modes[?standard=dvbt|dvbt2][&bw_mhz=..][&gi_sel=0..3][&t2_pp=..][&t2_frame_ms=..]
// [&t2_ti=0|1]: the modes of a standard at a bandwidth and guard interval, each with its transport stream rate, so that a page need not compute the rate (the
// DVB-T2 rate depends on the frame layout). Missing parameters take the current settings. DVB-T2 modes use
// the pilot pattern, frame duration and time interleaving settings; a mode that makes no valid frame is left out.
static int tx_modes_json(TxDaemon* d, const char* raw_path, char* out, size_t sz) {
    const char* q = strchr(raw_path, '?');
    const char* v;
    pthread_mutex_lock(&d->lock);
    double bw = d->bw_mhz;
    int gi = d->gi_sel & 3;
    int have_t2 = tx_fpga_has_t2(d->fpga), have_v5 = tx_fpga_has_v5(d->fpga);
    pthread_mutex_unlock(&d->lock);
    int std = g_tx_standard;
    if (q && (v = strstr(q, "standard=")) != NULL) std = !strncmp(v + 9, "fmatv", 5) ? 2 : !strncmp(v + 9, "amatv", 5) ? 3 : 0;
    if (std == 3)
        return snprintf(out, sz, "{\"ok\":true,\"standard\":\"amatv\",\"supported\":%s,\"line_standards\":[\"ntsc\",\"pal\"],\"sidebands\":[\"vsb\",\"dsb\"],"
                        "\"sound_mhz\":{\"ntsc\":4.5,\"pal\":5.5},\"modes\":[]}", tx_fpga_has_am(d->fpga) ? "true" : "false");
    if (std == 2)
        return snprintf(out, sz, "{\"ok\":true,\"standard\":\"fmatv\",\"supported\":%s,\"line_standards\":[\"ntsc\",\"pal\"],\"deviation_mhz\":{\"min\":3,\"max\":8},"
                        "\"sound_mhz\":[" FM_SOUND_LIST "],\"sound_deviation_khz\":{\"min\":10,\"max\":100},\"modes\":[]}", tx_fpga_has_fm(d->fpga) ? "true" : "false");
    int t2 = (g_tx_standard == 1);
    if (q && (v = strstr(q, "standard=")) != NULL) t2 = (strncmp(v + 9, "dvbt2", 5) == 0 || strncmp(v + 9, "dvb-t2", 6) == 0);
    if (q && (v = strstr(q, "bw_mhz=")) != NULL) { double b = atof(v + 7); if ((b >= 1.0 || tx_bw_narrow_ok(b)) && b <= 8.0) bw = normalize_bw_mhz(b); }
    if (q && (v = strstr(q, "gi_sel=")) != NULL && v[7] >= '0' && v[7] <= '3') gi = v[7] - '0';
    int pp = g_t2_pp, fms = g_t2_frame_ms, ti = g_t2_ti;
    if (q && (v = strstr(q, "t2_pp=")) != NULL && v[6] >= '0' && v[6] <= '7' && v[6] != '6') pp = v[6] - '0';
    if (q && (v = strstr(q, "t2_frame_ms=")) != NULL) { int ms = atoi(v + 12); if (ms >= 10 && ms <= 250) fms = ms; }
    if (q && (v = strstr(q, "t2_ti=")) != NULL && (v[6] == '0' || v[6] == '1')) ti = v[6] - '0';
    int n = snprintf(out, sz, "{\"ok\":true,\"standard\":\"%s\",\"bw_mhz\":%.3g,\"gi_sel\":%d,\"gi_str\":\"%s\",\"supported\":%s,",
                     t2 ? "dvbt2" : "dvbt", bw, gi, gi_sel_to_str(gi), (!t2 || have_t2) ? "true" : "false");
    if (t2) n += snprintf(out + n, sz - (size_t)n, "\"pp_setting\":%d,\"frame_ms\":%d,\"ti\":%d,\"bandwidths_mhz\":%s,\"live\":%s,",
                         pp, fms, ti, t2_bw_json(), t2_bw_live(bw) ? "true" : "false");
    n += snprintf(out + n, sz - (size_t)n, "\"modes\":[");
    int cnt = 0;
    if (t2) {
        for (int m = 0; m < 4; ++m) for (int i = 0; i < 8 && (size_t)n + 160 < sz; ++i) {
            const int c = (i + 6) & 7;   // slowest first: 1/3 and 2/5 come after 5/6 in the numbering
            dvbt2_cfg_t tc;
            if (dvbt2_mod_default_cfg(&tc, m, c, gi, pp, bw, (double)fms) != 0) continue;
            dvbt2_mod_set_ti(&tc, ti);
            n += snprintf(out + n, sz - (size_t)n, "%s{\"modulation\":\"%s\",\"rate\":\"%s\",\"muxrate_bps\":%d,\"pp\":%d,\"data_symbols\":%d,\"fec_blocks\":%d}",
                          cnt++ ? "," : "", t2_mod_str(m), t2_cod_str(c), (int)(dvbt2_mod_ts_bps(&tc, bw) + 0.5), tc.pp, tc.data_symbols, tc.fec_blocks);
        }
    } else {
        for (int m = 0; m <= DVBT_MOD_64QAM; ++m) for (int c = 0; c < 5 && (size_t)n + 120 < sz; ++c)
            n += snprintf(out + n, sz - (size_t)n, "%s{\"modulation\":\"%s\",\"rate\":\"%s\",\"muxrate_bps\":%d,\"available\":%s}",
                          cnt++ ? "," : "", mod_code_to_str(m), fec_code_to_str(c), dvbt_t_muxrate_bps(bw, c, gi, m),
                          (m == DVBT_MOD_QPSK || have_v5) ? "true" : "false");
    }
    n += snprintf(out + n, sz - (size_t)n, "]}");
    return n;
}

// GET /api/tx/capabilities (doc/dvbt_api_capabilities.md): what this board and bitstream can transmit, for a
// program that fills its lists from the board. Nothing here changes while the daemon runs, except that a
// list follows the bitstream found at start. Each entry comes from the test that refuses a request.
static int tx_caps_json(TxDaemon* d, char* out, size_t sz) {
    pthread_mutex_lock(&d->lock);
    const TxFpga* f = d->fpga;
    int have_fpga = (f && f->regs) ? 1 : 0;
    uint32_t cap = have_fpga ? f->cap_ver : 0U;
    int have_t2 = tx_fpga_has_t2(f), have_v5 = tx_fpga_has_v5(f), hw_fec = tx_fpga_has_hw_fec(f);
    int full = (!have_fpga || (cap & 0x20U)) ? 1 : 0;    // 3 to 8 MHz: refused at key-up without CAP_VER bit 5
    int port2 = (f && f->chan_sel_ok) ? 1 : 0, have_fm = tx_fpga_has_fm(d->fpga), have_am = tx_fpga_has_am(d->fpga);
    int udp = d->udp_port, tcp = d->tcp_port, rtmp = d->rtmp_port;
    pthread_mutex_unlock(&d->lock);
    char dev_name[DVBT_DEVNAME_MAX + 1];
    dvbt_device_name(dev_name, sizeof(dev_name));
    char bws[128];
    snprintf(bws, sizeof(bws), "[%s%s]", dvbt_narrow_json(g_tx_narrow, g_tx_cic_low), full ? "1,1.7,2,3,4,5,6,7,8" : "1,1.7,2");
    return snprintf(out, sz,
        "{\"ok\":true,\"schema\":1,\"role\":\"tx\",\"device_name\":\"%s\","
        "\"fpga\":{\"present\":%s,\"cap_ver\":\"0x%08X\",\"hw_fec\":%s},"
        "\"standards\":[\"dvbt\"%s%s%s],"
        "\"freq_mhz\":{\"min\":70,\"max\":6000},\"atten_db\":{\"min\":-89,\"max\":0},\"rf_ports\":[1%s],"
        "\"bandwidths_mhz\":%s,"
        "\"dvbt\":{\"bandwidths_mhz\":%s,\"modulations\":[\"QPSK\"%s],"
        "\"code_rates\":[\"1/2\",\"2/3\",\"3/4\",\"5/6\",\"7/8\"],"
        "\"guard_intervals\":[\"1/32\",\"1/16\",\"1/8\",\"1/4\"],\"fft_modes\":[\"2K\"]},"
        "\"dvbt2\":{\"supported\":%s,\"bandwidths_mhz\":%s,"
        "\"modulations\":[\"QPSK\",\"16QAM\",\"64QAM\",\"256QAM\"],"
        "\"code_rates\":[\"1/2\",\"3/5\",\"2/3\",\"3/4\",\"4/5\",\"5/6\"],\"lite_code_rates\":[\"1/3\",\"2/5\"],"
        "\"guard_intervals\":[\"1/32\",\"1/16\",\"1/8\",\"1/4\"],\"fft_modes\":[\"2K\"],"
        "\"pilot_patterns\":[0,1,2,3,4,5,7],\"frame_ms\":{\"min\":10,\"max\":250},\"time_interleaving\":true},"
        "\"duplex\":{\"shared_clock\":true,\"free_bandwidths_mhz\":%s},"
        "\"inputs\":{\"rtmp_port\":%d,\"udp_port\":%d,\"tcp_port\":%d,\"websocket\":\"/ws/tx\",\"cards\":\"/api/tx/cards\"},"
        "\"mux\":{\"services\":%d,\"feed_slots\":[1,2,3],\"feeds\":\"/api/repeater/feeds\"},"
        "\"output_stream\":{\"path\":\"/stream.ts\",\"max_clients\":%d,\"needs_on_air\":true},"
        "\"modes\":\"/api/tx/modes\",\"standard\":\"/api/tx/standard\"}",
        dev_name, have_fpga ? "true" : "false", (unsigned)cap, hw_fec ? "true" : "false",
        have_t2 ? ",\"dvbt2\"" : "", have_fm ? ",\"fmatv\"" : "", have_am ? ",\"amatv\"" : "", port2 ? ",2" : "", bws,
        bws, have_v5 ? ",\"16QAM\",\"64QAM\"" : "",
        have_t2 ? "true" : "false", have_t2 ? bws : "[]", duplex_bw_json(),
        rtmp, udp, tcp, MUX_MAX_SRC, TAP_MAX_CLIENTS);
}

// GET /api/repeater/status and the reply of POST /api/repeater/mode
static int repeater_status_json(TxDaemon* d, Mux* m, char* out, size_t sz) {
    pthread_mutex_lock(&d->lock);
    double now = now_sec();
    int armed = d->want_run && d->auto_key && !d->inhibit && !d->sdr_disarmed && strcmp(d->source, "file") != 0;
    int netmode = d->netmode, on_air = d->on_air;
    double nm_rem = netmode ? d->netmode_until - now : -1.0;
    if (netmode && nm_rem < 0.0) nm_rem = 0.0;
    double nm_age = netmode ? now - d->netmode_t0 : -1.0;
    double nm_call = netmode ? now - d->netmode_last_call : -1.0;
    char by[80], end[40];
    mux_json_esc(d->netmode_by, by, sizeof(by));
    mux_json_esc(d->netmode_end, end, sizeof(end));
    int dm = d->deadman_sec, tot = d->max_tx_sec;
    int eff_dm = tx_eff_deadman_sec_locked(d), eff_tot = tx_eff_tot_sec_locked(d);
    double tot_rem = tx_tot_rem_locked(d, now);
    double rx_age = d->rpt_last_rx_ts > 0.0 ? now - d->rpt_last_rx_ts : -1.0;     // -1 = no repeater input yet
    double hb_age = (d->ctrl_hb_required && d->last_ctrl_hb_ts > 0.0) ? now - d->last_ctrl_hb_ts : -1.0;
    // the output side: standard, mode and transport stream rate as set (the input side has its
    // own, kept by the receive daemon: rx_standard_saved)
    int out_t2 = (g_tx_standard == 1);
    double out_bw = d->bw_mhz;
    const char* out_mod = g_tx_standard == 2 ? "FM" : g_tx_standard == 3 ? "AM" : out_t2 ? t2_mod_str(g_t2_mod) : mod_code_to_str(d->mod_code);
    const char* out_rate = g_tx_standard >= 2 ? "" : out_t2 ? t2_cod_str(g_t2_cod) : fec_code_to_str(d->fec_code);
    const char* out_gi = gi_sel_to_str(d->gi_sel);
    int out_bps = dvbt_muxrate_bps(d->bw_mhz, d->fec_code, d->gi_sel, d->mod_code);
    int out_t2_ok = tx_fpga_has_t2(d->fpga);
    pthread_mutex_unlock(&d->lock);

    pthread_mutex_lock(&m->lock);
    // the repeated program (mux source 0): what the output could not carry
    MuxSource* s0 = &m->src[0];
    pthread_mutex_lock(&s0->lock);
    double in_ovl_s = 0.0;
    int in_ovl = mux_src_overload(s0, mux_now_ns(), &in_ovl_s);
    uint64_t in_in = s0->in_pkts, in_out = s0->out_pkts, in_drop = s0->drop_pkts, in_ovf = s0->ovf_pkts;
    uint64_t in_ovf_ep = s0->ovf_episodes;
    unsigned in_vtype = 0, aux_vtype = 0;            // stream_type of the input's and the aux input's video
    for (int k = 0; k < s0->n_es; ++k) if (s0->es[k].is_video) in_vtype = s0->es[k].type;
    pthread_mutex_unlock(&s0->lock);
    MuxSource* a = &m->aux.s;
    pthread_mutex_lock(&a->lock);
    char org[32], cp[160];
    mux_json_esc(m->aux.origin, org, sizeof(org));
    mux_json_esc(m->aux.card_path, cp, sizeof(cp));
    uint16_t av = 0, aa = 0;
    for (int k = 0; k < a->n_es; ++k) {
        if (a->es[k].is_video) { av = a->es[k].out_pid; aux_vtype = a->es[k].type; }
        if (a->es[k].is_audio) aa = a->es[k].out_pid;
    }
    int aux_run = mux_src_running(a, mux_now_ns());
    int n = snprintf(out, sz,
        "{\"ok\":true,\"mode\":\"%s\",\"armed\":%s,\"on_air\":%s,\"mux_enabled\":%s,"
        "\"input_standard\":\"%s\","
        "\"output\":{\"standard\":\"%s\",\"modulation\":\"%s\",\"rate\":\"%s\",\"gi\":\"%s\",\"bw_mhz\":%.3g,\"muxrate_bps\":%d,\"t2_supported\":%s},"
        "\"netmode\":{\"active\":%s,\"hold_s\":%d,\"remaining_s\":%.0f,\"since_s\":%.0f,\"since_last_call_s\":%.0f,"
        "\"entered_by\":\"%s\",\"last_end\":\"%s\"},"
        "\"safety\":{\"deadman_sec\":%d,\"max_tx_sec\":%d,\"eff_deadman_sec\":%d,\"eff_max_tx_sec\":%d,"
        "\"netmode_min_sec\":%d,\"tot_rem_s\":%.0f,\"rx_input_age_s\":%.1f,\"hb_age_s\":%.1f},"
        "\"pids\":{\"video\":%u,\"aux_video\":%u,\"aux_audio\":%u,\"default_audio_pid\":%u,\"clock\":\"%s\","
        "\"input_present\":%s,\"input_video\":%s,\"video_codec\":\"%s\",\"aux_video_codec\":\"%s\"},"
        "\"aux\":{\"enabled\":%s,\"origin\":\"%s\",\"running\":%s,\"on_air\":%s,\"port\":%d,\"endpoint_datagrams\":%llu,"
        "\"endpoint_rtp\":%llu,\"in_pkts\":%llu,\"out_pkts\":%llu,\"drop_pkts\":%llu,"
        "\"testcard\":%s,\"testcard_ok\":%s,\"testcard_path\":\"%s\",\"testcard_kbps\":%.0f,\"testcard_loop_s\":%.3f},"
        "\"input\":{\"in_pkts\":%llu,\"out_pkts\":%llu,\"drop_pkts\":%llu,\"overflow_drops\":%llu,"
        "\"overflow_episodes\":%llu,\"overload\":%s,\"overload_s\":%.1f}}",
        netmode ? "net" : "repeater", armed ? "true" : "false", on_air ? "true" : "false", m->enabled ? "true" : "false",
        out_t2_ok && rx_standard_saved(g_tx.fpga) ? "dvbt2" : "dvbt", tx_std_str(g_tx_standard), out_mod, out_rate, out_gi, out_bw, out_bps, out_t2_ok ? "true" : "false",
        netmode ? "true" : "false", NETMODE_HOLD_SEC, nm_rem, nm_age, nm_call, by, end,
        dm, tot, eff_dm, eff_tot, NETMODE_SAFETY_SEC, tot_rem, rx_age, hb_age,
        MUX_MAIN_VPID, m->lay_aux ? av : 0, m->lay_link ? MUX_AUX_APID : m->lay_aux ? aa : 0, m->default_audio_pid,
        m->lay_owner_link ? "link" : (m->lay_aux && m->lay_owner_aux) ? "aux" : "input", m->lay_main ? "true" : "false", m->lay_main_video ? "true" : "false",
        m->lay_main_video ? codec_stream_type_name(in_vtype) : "", m->lay_aux ? codec_stream_type_name(aux_vtype) : "",
        m->aux.enabled ? "true" : "false", org, aux_run ? "true" : "false", m->lay_aux ? "true" : "false", m->aux.port,
        (unsigned long long)m->aux.ep_datagrams, (unsigned long long)m->aux.ep_rtp,
        (unsigned long long)a->in_pkts, (unsigned long long)a->out_pkts, (unsigned long long)a->drop_pkts,
        m->aux.testcard ? "true" : "false", m->aux.card_ok ? "true" : "false", cp, m->aux.card_kbps, m->aux.card_loop_s,
        (unsigned long long)in_in, (unsigned long long)in_out, (unsigned long long)in_drop, (unsigned long long)in_ovf,
        (unsigned long long)in_ovf_ep, (m->enabled && in_ovl) ? "true" : "false", in_ovl_s);
    pthread_mutex_unlock(&a->lock);
    pthread_mutex_unlock(&m->lock);
    return n;
}

// UDP ingest for extra source i (1..3): binds s<i>_port while the source is enabled, re-binds on change
static void* mux_udp_ingest_thread(void* arg) {
    int si = (int)(intptr_t)arg;
    int fd = -1, bound = 0;
    uint8_t buf[65536];
    while (!g_stop) {
        pthread_mutex_lock(&g_mux.lock);
        // a slot given to a remote receiver (kind "feed") takes its TS from the feed link, not from UDP
        int want = g_mux.enabled && g_mux.src[si].enabled && strcmp(g_mux.src[si].kind, "feed") != 0
                   ? g_mux.src[si].port : 0;
        pthread_mutex_unlock(&g_mux.lock);
        if (want != bound) {
            if (fd >= 0) { close(fd); fd = -1; }
            bound = 0;
            if (want > 0) {
                fd = socket(AF_INET, SOCK_DGRAM, 0);
                int one = 1, rb = 1 << 20;
                setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rb, sizeof(rb));
                struct sockaddr_in a;
                memset(&a, 0, sizeof(a));
                a.sin_family = AF_INET; a.sin_port = htons((uint16_t)want); a.sin_addr.s_addr = htonl(INADDR_ANY);
                if (bind(fd, (struct sockaddr*)&a, sizeof(a)) == 0) {
                    bound = want;
                    fprintf(stderr, "[mux] source %d: UDP TS on :%d\n", si, want);
                } else {
                    fprintf(stderr, "[mux] source %d: bind :%d failed (errno %d)\n", si, want, errno);
                    close(fd); fd = -1;
                }
            }
        }
        if (fd < 0) { struct timespec sl = {0, 500000000L}; nanosleep(&sl, NULL); continue; }
        struct pollfd pf = {.fd = fd, .events = POLLIN, .revents = 0};
        if (poll(&pf, 1, 500) <= 0) continue;
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 188) continue;
        int64_t t = mux_now_ns();
        ssize_t off = 0;
        while (off + 188 <= n && buf[off] != 0x47) off++;     // resync
        int np = (int)((n - off) / 188);
        if (np > 0) mux_source_push(&g_mux, si, buf + off, np, t);
    }
    if (fd >= 0) close(fd);
    return NULL;
}

// Aux input (repeater, dvbt_aux.h): the UDP / RTP endpoint on aux_port (optionally a multicast group), and
// the looping test card whenever the endpoint has sent nothing for AUX_EP_IDLE_NS (if aux_testcard is on).
// Runs only while mux mode and the aux input are both on; a switch between the two restarts the aux input
// in the multiplexer (new PSI, clock and queue).
static void* mux_aux_ingest_thread(void* arg) {
    (void)arg;
    int fd = -1, bound_port = 0;
    char bound_group[16] = "";
    static uint8_t buf[65536];
    static AuxCard card;
    char card_path[64] = "";
    int card_now_hevc = 0;
    int64_t last_ep_ns = 0;
    char origin[12] = "";
    while (!g_stop) {
        pthread_mutex_lock(&g_mux.lock);
        int on = g_mux.enabled && g_mux.aux.enabled;
        int port = on ? g_mux.aux.port : 0;
        int use_card = on && g_mux.aux.testcard;
        int card_hevc = g_mux.aux.card_hevc;
        char group[16];
        snprintf(group, sizeof(group), "%s", g_mux.aux.group);
        pthread_mutex_unlock(&g_mux.lock);
        if (port != bound_port || strcmp(group, bound_group) != 0) {
            if (fd >= 0) { close(fd); fd = -1; }
            bound_port = 0; bound_group[0] = '\0';
            if (port > 0) {
                fd = socket(AF_INET, SOCK_DGRAM, 0);
                int one = 1, rb = 1 << 20;
                setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rb, sizeof(rb));
                struct sockaddr_in a;
                memset(&a, 0, sizeof(a));
                a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port); a.sin_addr.s_addr = htonl(INADDR_ANY);
                if (bind(fd, (struct sockaddr*)&a, sizeof(a)) == 0) {
                    bound_port = port;
                    if (group[0]) {
                        struct ip_mreq mr;
                        memset(&mr, 0, sizeof(mr));
                        inet_pton(AF_INET, group, &mr.imr_multiaddr);
                        mr.imr_interface.s_addr = htonl(INADDR_ANY);
                        if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr)) != 0)
                            fprintf(stderr, "[aux] join %s failed (errno %d)\n", group, errno);
                    }
                    snprintf(bound_group, sizeof(bound_group), "%s", group);
                    fprintf(stderr, "[aux] endpoint: UDP/RTP TS on :%d%s%s\n", port, group[0] ? " group " : "", group);
                } else {
                    fprintf(stderr, "[aux] bind :%d failed (errno %d)\n", port, errno);
                    close(fd); fd = -1;
                }
            }
        }
        if (!on) {
            if (origin[0]) { mux_aux_restart(&g_mux, ""); origin[0] = '\0'; }
            struct timespec sl = {0, 200000000L};
            nanosleep(&sl, NULL);
            continue;
        }
        // endpoint datagrams (10 ms poll: also the test card's pacing tick)
        if (fd >= 0) {
            struct pollfd pf = {.fd = fd, .events = POLLIN, .revents = 0};
            if (poll(&pf, 1, 10) > 0) {
                ssize_t n = recv(fd, buf, sizeof(buf), 0);
                int off = n >= 188 ? aux_rtp_ts_offset(buf, (int)n) : -1;
                if (off >= 0) {
                    int np = (int)((n - off) / 188);
                    int64_t t = mux_now_ns();
                    if (strcmp(origin, "endpoint") != 0) {
                        mux_aux_restart(&g_mux, "endpoint");
                        snprintf(origin, sizeof(origin), "endpoint");
                        fprintf(stderr, "[aux] endpoint stream started\n");
                    }
                    mux_aux_push(&g_mux, buf + off, np, t);
                    last_ep_ns = t;
                    pthread_mutex_lock(&g_mux.lock);
                    g_mux.aux.ep_datagrams++;
                    if (off > 0) g_mux.aux.ep_rtp++;
                    pthread_mutex_unlock(&g_mux.lock);
                }
            }
        } else {
            struct timespec sl = {0, 10000000L};
            nanosleep(&sl, NULL);
        }
        int64_t now = mux_now_ns();
        int ep_live = strcmp(origin, "endpoint") == 0 && now - last_ep_ns < AUX_EP_IDLE_NS;
        if (ep_live) continue;
        if (use_card) {
            if (strcmp(origin, "testcard") != 0 || card_hevc != card_now_hevc) {
                const char* want = aux_card_path(card_hevc);
                card_now_hevc = card_hevc;
                int ok = card.n > 0 && strcmp(card_path, want) == 0;
                if (!ok) {
                    int rc = aux_card_load(&card, want);
                    snprintf(card_path, sizeof(card_path), "%s", want);
                    ok = rc == 0;
                    if (ok) fprintf(stderr, "[aux] test card %s: %d pkts, loop %.3f s, %.0f kbps\n",
                                    want, card.n, card.period27 / 27e6, card.kbps);
                    else fprintf(stderr, "[aux] test card %s: cannot load (%d)\n", want, rc);
                    pthread_mutex_lock(&g_mux.lock);
                    g_mux.aux.card_ok = ok;
                    snprintf(g_mux.aux.card_path, sizeof(g_mux.aux.card_path), "%s", want);
                    g_mux.aux.card_kbps = ok ? card.kbps : 0.0;
                    g_mux.aux.card_loop_s = ok ? card.period27 / 27e6 : 0.0;
                    pthread_mutex_unlock(&g_mux.lock);
                }
                if (!ok) {
                    if (origin[0]) { mux_aux_restart(&g_mux, ""); origin[0] = '\0'; }
                    struct timespec sl = {0, 500000000L};
                    nanosleep(&sl, NULL);
                    continue;
                }
                mux_aux_restart(&g_mux, "testcard");
                snprintf(origin, sizeof(origin), "testcard");
                aux_card_rewind(&card);
            }
            aux_card_pump(&card, &g_mux, now);
        } else if (origin[0]) {                          // endpoint gone and no test card: aux input idle
            mux_aux_restart(&g_mux, "");
            origin[0] = '\0';
        }
    }
    if (fd >= 0) close(fd);
    return NULL;
}

static void build_tx_status_json_ex(TxDaemon* d, char* out, size_t sz) {
    char hw_atten[32] = "-89.00", hw_fs[32] = "6857143", hw_pd[16] = "1";
    int st_port = tx_rf_port_active(d->fpga);
    int st_port_sel = (d->fpga && d->fpga->regs && d->fpga->chan_sel_ok) ? 1 : 0;
    pthread_mutex_lock(&d->lock);
    int is_disarmed = d->sdr_disarmed;
    pthread_mutex_unlock(&d->lock);
    if (!is_disarmed) {
        (void)sysfs_read_str(st_port == 2 ? "out_voltage1_hardwaregain" : "out_voltage0_hardwaregain",
                             hw_atten, sizeof(hw_atten));
        (void)sysfs_read_str("in_voltage_sampling_frequency", hw_fs, sizeof(hw_fs));
        (void)sysfs_read_str("out_altvoltage1_TX_LO_powerdown", hw_pd, sizeof(hw_pd));
    }

    int fpga_ok = 0, tx_act = 0, fifo_lvl = 0, fpga_v4 = 0, fpga_v5 = 0, fpga_full = 0, fpga_hwfec = 0;
    uint32_t sym_cnt = 0, und_cnt = 0, clip_cnt = 0;
    uint16_t hdr_errs = 0, seq_errs = 0;
    if (d->fpga && d->fpga->regs) {
        fpga_ok = 1;
        uint32_t st = d->fpga->regs[TX_REG_STATUS];
        tx_act   = tx_fpga_modulating(d->fpga);
        fifo_lvl = (int)((st >> 11) & 0x3FFU);
        sym_cnt  = tx_fpga_sent(d->fpga);
        und_cnt  = tx_fpga_underruns(d->fpga);
        if (d->fpga->cap_ver != 0U) {
            fpga_v4 = 1;
            fpga_v5 = tx_fpga_has_v5(d->fpga);
            fpga_full = (d->fpga->cap_ver & 0x20U) ? 1 : 0;   // 3..8 MHz (1x rate) capable
            fpga_hwfec = tx_fpga_has_hw_fec(d->fpga);           // v6 HW TX FEC (used for every key-up)
            clip_cnt = d->fpga->regs[TX_REG_CLIP_COUNT];
            uint32_t ec = d->fpga->regs[TX_REG_ERR_COUNT];
            hdr_errs = (uint16_t)(ec & 0xFFFFU);
            seq_errs = (uint16_t)((ec >> 16) & 0xFFFFU);
        }
    }

    char clkref[128];
    vcxo_status_json(clkref, sizeof(clkref));

    // mux mode: the main program is being cut because the output mode is too slow for it (issue 13)
    double mux_ovl_s = 0.0;
    uint64_t mux_ovf = 0;
    int mux_ovl = mux_overload_get(&g_mux, 0, &mux_ovl_s, &mux_ovf);
    char chg_json[400], ctl_json[400];
    dvbt_control_change_json(chg_json, sizeof(chg_json));   // who last changed the transmitter (issue 16)
    dvbt_claim_status_json(ctl_json, sizeof(ctl_json));     // who holds the control claim, if anyone

    pthread_mutex_lock(&d->lock);
    char fmj[512], amj[400];
    char sessj[768];
    sess_json(d, sessj, sizeof(sessj));
    int cur_mux = dvbt_muxrate_bps(d->bw_mhz, d->fec_code, d->gi_sel, d->mod_code);
    dvbt2_cfg_t t2s;
    int t2_ok = (t2_cfg_for(d->bw_mhz, d->gi_sel, &t2s) == 0);
    uint64_t r_in = 0, r_null = 0, r_drops = 0, r_catch = 0;
    int r_count = 0, r_tcp_q = 0, r_tcp_cli = 0, r_tcp_live = 0, r_pl_pct = -1;
    pthread_mutex_lock(&d->ring.mtx);
    r_in       = d->ring.total_in_pkts;
    r_null     = d->ring.total_null_pkts;
    r_count    = d->ring.count;
    r_drops    = d->ring.total_drops;
    r_catch    = d->ring.catchup_drops;
    r_tcp_q    = d->ring.tcp_queued_bytes;
    r_tcp_cli  = d->ring.tcp_client;
    r_tcp_live = d->ring.tcp_live;
    r_pl_pct   = d->ring.payload_pct;
    pthread_mutex_unlock(&d->ring.mtx);
    double now_t = now_sec();
    int eff_dm = tx_eff_deadman_sec_locked(d);
    int dm_armed = (d->ctrl_hb_required && eff_dm > 0 && d->want_run && !d->inhibit && !d->sdr_disarmed) ? 1 : 0;
    double dm_rem = -1.0;
    if (dm_armed && d->last_ctrl_hb_ts > 0.0) {
        dm_rem = (double)eff_dm - (now_t - d->last_ctrl_hb_ts);
        if (dm_rem < 0.0) dm_rem = 0.0;
    }
    double on_air_s = (d->on_air && d->sess.active && d->sess.t0 > 0.0) ? (now_t - d->sess.t0) : 0.0;
    if (on_air_s < 0.0) on_air_s = 0.0;
    double tot_rem = tx_tot_rem_locked(d, now_t);
    int eff_tot = tx_eff_tot_sec_locked(d);
    double nm_rem = d->netmode ? d->netmode_until - now_t : -1.0;
    if (d->netmode && nm_rem < 0.0) nm_rem = 0.0;
    DvbtKeyAssessment rtmp_ka;
    dvbt_stream_key_assess(d->rtmp_key, d->callsign, &rtmp_ka);
    char dev_name[DVBT_DEVNAME_MAX + 1];
    dvbt_device_name(dev_name, sizeof(dev_name));
    // video codec of the program on air (service 1 in mux mode); "unknown" while nothing is transmitted
    int vid_pid = 0, vid_st = 0;
    int vid_codec = d->on_air ? codec_sniff_primary(&g_tx_codec, &vid_pid, &vid_st) : VC_UNKNOWN;
    snprintf(out, sz,
             "{\"ok\":true,\"device_name\":\"%s\",\"standalone_fpga\":true,\"running\":%s,\"on_air\":%s,"
             "\"armed\":%s,\"auto_key\":%s,\"inhibit\":%s,\"sdr_disarmed\":%s,\"stop_hold\":%s,"
             "\"freq_mhz\":%.3f,\"bw_mhz\":%.3g,\"fec_rate\":\"%s\",\"gi_sel\":%d,\"gi_str\":\"%s\","
             "\"modulation\":\"%s\",\"mod_code\":%d,\"muxrate_bps\":%d,\"duplex_clock\":%s,"
             "\"atten_db\":%.1f,\"iq_gain_db\":%.1f,\"rf_port\":%d,\"rf_port_select\":%s,\"mux_enabled\":%s,"
             "\"standard\":\"%s\",\"fm\":%s,\"am\":%s,\"t2\":{\"supported\":%s,\"modulation\":\"%s\",\"rate\":\"%s\",\"pp\":%d,\"pp_setting\":%d,\"frame_ms\":%d,\"data_symbols\":%d,\"fec_blocks\":%d,\"ti\":%d},"
             "\"safety\":{\"deadman_sec\":%d,\"deadman_active\":%s,\"deadman_rem_s\":%.1f,\"max_tx_sec\":%d,\"tot_rem_s\":%.1f,\"on_air_sec\":%.1f,\"tripped\":%d,\"op_mode\":\"%s\",\"netmode_rem_s\":%.0f},"
             "\"callsign\":\"%s\",\"source\":\"%s\",\"ts_file\":\"%s\","
             "\"udp_port\":%d,\"tcp_port\":%d,\"rtmp_port\":%d,\"rtmp_ready\":%s,"
             "\"rtmp_key_weak\":%s,\"rtmp_key_code\":\"%s\",\"rtmp_key_reason\":\"%s\","
             "\"hw_atten\":\"%s\",\"hw_fs_mhz\":%.3f,\"hw_powerdown\":%d,"
             "\"dma_mode\":\"%s\",\"dma_block_syms\":%d,\"cam_claim_id\":\"%s\","
             "\"summary\":\"%s\",\"in_pkts\":%llu,\"null_pkts\":%llu,\"ring_count\":%d,\"ring_drops\":%llu,"
             "\"latency\":{\"ingest_backlog_ms\":%.1f,\"tcp_queued_bytes\":%d,\"tcp_client\":%s,\"tcp_live\":%s,"
             "\"catchup_drops\":%llu,\"payload_pct\":%d,\"keyup_ms\":%.0f,\"last_unkey_ms\":%.0f,"
             "\"unkey_reason\":\"%s\",\"unkey_idle_ms\":%d,\"catchup_ms\":%d},"
             "\"fpga\":{\"present\":%s,\"v4\":%s,\"v5\":%s,\"narrow\":%s,\"duplex_mhz\":%s,\"full_rate\":%s,\"hw_fec\":%s,\"tx_active\":%s,\"sym_count\":%u,\"underruns\":%u,\"stalls\":%u,\"fifo_level\":%d,\"clip_count\":%u,\"hdr_errors\":%u,\"seq_errors\":%u},\"ptt\":{\"supported\":%s,\"enabled\":%s,\"on\":%s,\"lead_ms\":%d},\"clkref\":%s,\"session\":%s,"
             "\"mux_overload\":%s,\"mux_overload_s\":%.1f,\"mux_overflow_drops\":%llu,"
             "\"video_codec\":\"%s\",\"video_stream_type\":%d,\"video_pid\":%d,\"hevc_on_air\":%s,\"rtmp_codec\":\"%s\",\"last_change\":%s,\"control\":%s}",
             dev_name,
             d->want_run ? "true" : "false",
             d->on_air ? "true" : "false",
             (d->want_run && d->auto_key && !d->on_air && !d->inhibit && !d->sdr_disarmed) ? "true" : "false",
             d->auto_key ? "true" : "false",
             d->inhibit ? "true" : "false",
             d->sdr_disarmed ? "true" : "false",
             (d->stop_hold_t > 0.0 && d->want_run && !d->inhibit) ? "true" : "false",
             d->freq_mhz, d->bw_mhz, fec_code_to_str(d->fec_code), d->gi_sel, gi_sel_to_str(d->gi_sel),
             mod_code_to_str(d->mod_code), d->mod_code, cur_mux, dvbt_bw_is_duplex(d->bw_mhz) ? "true" : "false",
             d->atten_db, d->iq_gain_db, st_port, st_port_sel ? "true" : "false", g_mux.enabled ? "true" : "false",
             tx_std_str(g_tx_standard), fm_json(d, fmj, sizeof(fmj)), am_json(d, amj, sizeof(amj)), tx_fpga_has_t2(d->fpga) ? "true" : "false", t2_mod_str(g_t2_mod), t2_cod_str(g_t2_cod),
             t2_ok ? t2s.pp : g_t2_pp, g_t2_pp, g_t2_frame_ms, t2_ok ? t2s.data_symbols : 0, t2_ok ? t2s.fec_blocks : 0, t2_ok ? t2s.ti_blocks : g_t2_ti,
             eff_dm, dm_armed ? "true" : "false", dm_rem, eff_tot, tot_rem, on_air_s, d->safety_tripped,
             d->netmode ? "net" : "repeater", nm_rem,
             d->active_tx_callsign[0] ? d->active_tx_callsign : d->callsign, d->source, d->ts_file,
             d->udp_port, d->tcp_port, d->rtmp_port, d->rtmp_ready ? "true" : "false",
             rtmp_ka.weak ? "true" : "false", rtmp_ka.code, rtmp_ka.reason,
             hw_atten, atof(hw_fs) / 1e6, atoi(hw_pd),
             d->dma_mode[0] ? d->dma_mode : "idle", d->dma_block_syms, d->cam_claim_id,
             d->status_msg,
             (unsigned long long)r_in,
             (unsigned long long)r_null,
             r_count,
             (unsigned long long)r_drops,
             cur_mux > 0 ? ((double)r_tcp_q * 8.0 + (double)r_count * 1504.0) * 1000.0 / (double)cur_mux : 0.0,
             r_tcp_q,
             r_tcp_cli ? "true" : "false",
             r_tcp_live ? "true" : "false",
             (unsigned long long)r_catch,
             r_pl_pct,
             d->keyup_ms, d->last_unkey_ms,
             d->unkey_reason[0] ? d->unkey_reason : "none",
             d->unkey_idle_ms, d->catchup_ms,
             fpga_ok ? "true" : "false",
             fpga_v4 ? "true" : "false",
             fpga_v5 ? "true" : "false", g_tx_narrow ? "true" : "false", duplex_bw_json(),
             fpga_full ? "true" : "false",
             fpga_hwfec ? "true" : "false",
             tx_act ? "true" : "false",
             sym_cnt, und_cnt, d->tx_stalls, fifo_lvl, clip_cnt, (unsigned)hdr_errs, (unsigned)seq_errs,
             g_ptt_reg ? "true" : "false", g_ptt_use ? "true" : "false", ptt_is_on() ? "true" : "false", g_ptt_lead_ms, clkref, sessj,
             (g_mux.enabled && mux_ovl) ? "true" : "false", mux_ovl_s, (unsigned long long)mux_ovf,
             codec_name(vid_codec), vid_st, vid_pid, (d->on_air && codec_sniff_any_hevc(&g_tx_codec)) ? "true" : "false",
             codec_name(__atomic_load_n(&g_rtmp_codec, __ATOMIC_RELAXED)), chg_json, ctl_json);
    pthread_mutex_unlock(&d->lock);
}

static void build_tx_status_json(TxDaemon* d, char* out, size_t sz) {
    build_tx_status_json_ex(d, out, sz);
}

// ============================================================================
// Admin SDR Hardware Mode: Disarm (External SDR / Raw IQ Bypass) & Re-Arm DVB-T
// ============================================================================
static const char* find_rx_daemon_bin(void) {
    if (access("/usr/bin/dvbt_rx_daemon", X_OK) == 0) return "/usr/bin/dvbt_rx_daemon";
    if (access("/boot/dvbt/dvbt_rx_daemon", X_OK) == 0) return "/boot/dvbt/dvbt_rx_daemon";
    return NULL;
}

static int rx_daemon_is_running(void) {
    int rc = system("pidof dvbt_rx_daemon >/dev/null 2>&1");
    return (rc == 0) ? 1 : 0;
}

// The radio belongs to one program at a time: this daemon holds the lock while DVB-T is armed, and the FM radio of
// the AllStar node (package/asl3-node/src/asl_fm.c) holds it while that runs.
#define RADIO_LOCK "/run/radio.lock"
static int g_radio_fd = -1;

static int radio_lock(int wait_ms) {  // 1 = it is ours
    if (g_radio_fd >= 0) return 1;
    int fd = open(RADIO_LOCK, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return 1;             // no such directory, as on a PC: nobody to share with
    for (;; wait_ms -= 100) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) { g_radio_fd = fd; return 1; }
        if (wait_ms <= 0) break;
        usleep(100000);
    }
    close(fd);
    return 0;
}

static void radio_unlock(void) {
    if (g_radio_fd >= 0) { close(g_radio_fd); g_radio_fd = -1; }
}

static void sdr_disarm_for_external(TxDaemon* d) {
    pid_t rpid = -1;
    pthread_mutex_lock(&d->lock);
    d->sdr_disarmed = 1;
    d->want_run = 0;
    iq_gain_restore_locked(d);
    d->auto_key = 0;
    d->restart_req = 0;
    d->stop_hold_t = 0.0;
    d->retune_req = 0;
    d->active_tx_callsign[0] = '\0';
    snprintf(d->status_msg, sizeof(d->status_msg), "%s", g_radio_fm ? "Radio in use by the AllStar node (FM)" : "SDR Disarmed — External SDR / Raw IQ Bypass");
    rpid = d->rtmp_pid;
    pthread_mutex_unlock(&d->lock);

    if (rpid > 0) (void)kill(rpid, SIGTERM);

    // Wait up to 1.5 s for tx_mod_thread to unkey, mute, and close DAC DMA cleanly
    for (int t = 0; t < 30; ++t) {
        pthread_mutex_lock(&d->lock);
        int idle = !d->on_air && (d->dma_mode[0] == '\0' || strcmp(d->dma_mode, "idle") == 0);
        pthread_mutex_unlock(&d->lock);
        if (idle) break;
        usleep(50000);
    }

    // Stop DVB-T RX daemon & any helper IIO stream processes so ADC/DAC DMA is 100% free
    if (system("killall -q dvbt_rx_daemon iio_readdev iio_writedev 2>/dev/null || true") < 0) {}
    for (int t = 0; t < 15; ++t) {
        if (!rx_daemon_is_running()) break;
        if (t == 6) {
            if (system("killall -9 -q dvbt_rx_daemon iio_readdev iio_writedev 2>/dev/null || true") < 0) {}
        }
        usleep(100000);
    }

    // Force BOTH FPGA DVB-T cores into raw I/Q bypass (devmem 0x43C30000 32 0; devmem 0x43C40000 32 0)
    if (!is_pluto_board()) (void)fpga_write_bypass_phys(DVBT_RX_BASE, DVBT_RX_MAGIC);
    tx_fpga_disable(d->fpga);
    (void)fpga_write_bypass_phys(0x43C40000U, DVBT_TX_MAGIC);

    // One-time RF safety mute before handing exclusive AD9363A control to external SDR software. Not when the radio
    // was handed over before: then this would cut off whoever has it now
    if (radio_lock(0)) rf_tx_mute();
    radio_unlock();
}

// 0 = done, -1 = the FM radio of the AllStar node is in use
static int sdr_arm_dvbt(TxDaemon* d, int wait_ms) {
    if (!radio_lock(wait_ms)) return -1;
    g_radio_fm = 0;
    // Always start safely muted with TX core in bypass until keyed
    rf_tx_mute();
    tx_fpga_disable(d->fpga);
    (void)fpga_write_bypass_phys(0x43C40000U, DVBT_TX_MAGIC);

    // Restore AD9363A fixed 6.857143 MSPS full-duplex clock & RX/TX defaults
    // (safely steps through 3.072 MSPS to disable any 2x/4x FIR and resets FPGA 8x FIR bypass)
    int lk = dvbt_clock_lock();
    (void)rf_ensure_ad9361_clock(DVBT_CLOCK_DUPLEX_HZ, 1);
    dvbt_clock_rx_set(DVBT_CLOCK_DUPLEX_HZ);
    g_tx_clock_custom = 0;
    dvbt_clock_unlock(lk);
    (void)sysfs_write_str("out_altvoltage0_RX_LO_powerdown", "0");
    (void)sysfs_write_str("in_voltage_rf_bandwidth", "6500000");
    (void)sysfs_write_str("out_voltage_rf_bandwidth", "2500000");
    {
        double rx_f = 0.0;
        pthread_mutex_lock(&d->lock);
        if (g_rx_preset_cnt > 0 && g_rx_presets[0].freq_mhz >= 70.0 && g_rx_presets[0].freq_mhz <= 6000.0) {
            rx_f = g_rx_presets[0].freq_mhz;
        }
        pthread_mutex_unlock(&d->lock);
        if (rx_f >= 70.0) {
            char fbuf[32];
            snprintf(fbuf, sizeof(fbuf), "%lld", (long long)llround(rx_f * 1e6));
            (void)sysfs_write_str("out_altvoltage0_RX_LO_frequency", fbuf);
        }
    }
    (void)sysfs_write_str("in_voltage0_gain_control_mode", "slow_attack");

    // Relaunch DVB-T RX daemon cleanly if installed and not already running
    const char* rx_bin = find_rx_daemon_bin();
    if (!is_pluto_board() && rx_bin && !rx_daemon_is_running()) {
        char cmd[320];
        snprintf(cmd, sizeof(cmd),
                 "nice -n -10 %s -D -f 0x43C30000 -g 0 -r 1/2 -w %d -W /root/dvbt-web "
                 ">/tmp/dvbt_rx.log 2>&1 </dev/null &",
                 rx_bin, d->rx_port > 0 ? d->rx_port : 8088);
        if (system(cmd) < 0) {}
        for (int t = 0; t < 12; ++t) {
            usleep(50000);
            if (rx_daemon_is_running()) break;
        }
    }

    pthread_mutex_lock(&d->lock);
    d->sdr_disarmed = 0;
    g_tx_uncal = 1;                      // the other program may have calibrated for its own frequency
    if (d->fpga && d->fpga->regs) d->fpga->regs[TX_REG_TX_GAIN] = d->tx_gain_q12;
    if (!d->inhibit) {
        strcpy(d->source, "udp");
        ts_ring_reset_vox(&d->ring);
        d->want_run = 1;
        d->auto_key = 1;
        d->restart_req = 1;
        snprintf(d->status_msg, sizeof(d->status_msg),
                 "Standby (Armed) — waiting for RTMP :1935 / UDP :5000 / TCP :5000...");
    } else {
        snprintf(d->status_msg, sizeof(d->status_msg), "TX INHIBITED (muted)");
    }
    pthread_mutex_unlock(&d->lock);
    return 0;
}

static void build_sdr_mode_json(TxDaemon* d, char* out, size_t sz) {
    int pluto = is_pluto_board();
    int rx_inst = (!pluto && find_rx_daemon_bin() != NULL) ? 1 : 0;
    int rx_run = rx_daemon_is_running();

    long long rx_ctrl = -1, tx_ctrl = -1;
    uint32_t v = 0;
    if (!pluto && fpga_read_ctrl_phys(DVBT_RX_BASE, DVBT_RX_MAGIC, &v) == 0) {
        rx_ctrl = (long long)v;
    }
    if (d->fpga && d->fpga->regs) {
        tx_ctrl = (long long)d->fpga->regs[TX_REG_CTRL];
    } else if (fpga_read_ctrl_phys(0x43C40000U, DVBT_TX_MAGIC, &v) == 0) {
        tx_ctrl = (long long)v;
    }

    pthread_mutex_lock(&d->lock);
    int disarmed = d->sdr_disarmed;
    int tx_on_air = d->on_air;
    int tx_armed = (!disarmed && d->want_run && !d->inhibit) ? 1 : 0;
    int tx_inhibit = d->inhibit;
    pthread_mutex_unlock(&d->lock);

    int armed = (!disarmed && (rx_run || !rx_inst)) ? 1 : 0;
    int ext_ready = (disarmed && !rx_run && !tx_on_air && (rx_ctrl <= 0) && (tx_ctrl <= 0)) ? 1 : 0;

    long long hw_rx_fs = -1, hw_tx_fs = -1, hw_rx_fir = -1, hw_tx_fir = -1;
    int hw_clock_ok = 1;
    if (!disarmed) {
        (void)sysfs_read_ll("in_voltage_sampling_frequency", &hw_rx_fs);
        (void)sysfs_read_ll("out_voltage_sampling_frequency", &hw_tx_fs);
        (void)sysfs_read_ll("in_voltage_filter_fir_en", &hw_rx_fir);
        (void)sysfs_read_ll("out_voltage_filter_fir_en", &hw_tx_fir);
        // The clock of the other widths is not the duplex clock
        long long want_fs = g_tx_clock_custom ? (long long)dvbt_bw_target_fs_hz(g_tx.bw_mhz) : 6857143LL;
        if ((hw_rx_fs >= 0 && llabs(hw_rx_fs - 6857143LL) > 50LL && llabs(hw_rx_fs - want_fs) > 50LL) ||
            (hw_tx_fs >= 0 && llabs(hw_tx_fs - 6857143LL) > 50LL && llabs(hw_tx_fs - want_fs) > 50LL) ||
            (hw_rx_fir > 0) || (hw_tx_fir > 0)) {
            hw_clock_ok = 0;
        }
    }

    const char* summary =
        ext_ready ? "Disarmed — External SDR Ready (RX & TX stopped, FPGA bypass)" :
        disarmed  ? "Disarmed — External SDR Mode" :
        (armed && !hw_clock_ok) ? "DVB-T Armed — AD9363A Clock/FIR Drift Detected (click Re-Arm)" :
        armed     ? "DVB-T Armed (RX + TX Services Active)" :
                    "RX Daemon Stopped — Re-Arm to Restore DVB-T Services";

    snprintf(out, sz,
             "{\"ok\":true,\"armed\":%s,\"disarmed\":%s,\"external_sdr_ready\":%s,"
             "\"rx_installed\":%s,\"rx_running\":%s,\"tx_armed\":%s,\"tx_on_air\":%s,\"tx_inhibit\":%s,"
             "\"rx_ctrl\":%lld,\"tx_ctrl\":%lld,"
             "\"hw_rx_fs_hz\":%lld,\"hw_tx_fs_hz\":%lld,\"hw_rx_fir\":%lld,\"hw_tx_fir\":%lld,\"hw_clock_ok\":%s,"
             "\"summary\":\"%s\"}",
             armed ? "true" : "false",
             disarmed ? "true" : "false",
             ext_ready ? "true" : "false",
             rx_inst ? "true" : "false",
             rx_run ? "true" : "false",
             tx_armed ? "true" : "false",
             tx_on_air ? "true" : "false",
             tx_inhibit ? "true" : "false",
             rx_ctrl, tx_ctrl,
             hw_rx_fs, hw_tx_fs, hw_rx_fir, hw_tx_fir,
             hw_clock_ok ? "true" : "false",
             summary);
}

#define DVBT_SEC_HDRS \
    "X-Content-Type-Options: nosniff\r\n" \
    "X-Frame-Options: SAMEORIGIN\r\n" \
    "Referrer-Policy: no-referrer\r\n"

static void serve_static_file(int fd, const char* path, const char* ctype, int inject_flags) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        const char* r = "HTTP/1.1 404 Not Found\r\n" DVBT_SEC_HDRS "Content-Length: 9\r\nConnection: close\r\n\r\nNot Found";
        send_all(fd, r, strlen(r));
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > 4 * 1024 * 1024) { fclose(f); return; }

    if (inject_flags) {
        char* data = (char*)malloc((size_t)sz + 1);
        if (data) {
            size_t nr = fread(data, 1, (size_t)sz, f);
            fclose(f);
            data[nr] = '\0';
            const char* tag = "<script>window.__DVBT_SINGLE_PORT__=1;</script>";
            size_t tag_len = strlen(tag);
            const char* ins = strcasestr(data, "<head>");
            size_t split = ins ? (size_t)((ins + 6) - data) : 0;
            char hdr[512];
            int hl = snprintf(hdr, sizeof(hdr),
                              "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
                              DVBT_SEC_HDRS
                              "Content-Length: %zu\r\nCache-Control: no-store, no-cache, must-revalidate, private\r\nConnection: close\r\n\r\n",
                              ctype, nr + tag_len);
            send_all(fd, hdr, (size_t)hl);
            if (split > 0) send_all(fd, data, split);
            send_all(fd, tag, tag_len);
            if (nr > split) send_all(fd, data + split, nr - split);
            free(data);
            return;
        }
    }

    char hdr[512];
    const char* cc = (ctype && (strstr(ctype, "javascript") || strstr(ctype, "wasm"))) ? "public, max-age=300" : "no-cache";
    int hl = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
                      DVBT_SEC_HDRS
                      "Content-Length: %ld\r\nCache-Control: %s\r\nConnection: close\r\n\r\n",
                      ctype, sz, cc);
    send_all(fd, hdr, (size_t)hl);
    uint8_t buf[32768];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) send_all(fd, buf, n);
    fclose(f);
}

static void send_html(int fd, const char* html) {
    char hdr[512];
    int hl = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                      DVBT_SEC_HDRS
                      "Content-Length: %zu\r\nCache-Control: no-store, no-cache, must-revalidate, private\r\n"
                      "Connection: close\r\n\r\n", strlen(html));
    send_all(fd, hdr, (size_t)hl);
    send_all(fd, html, strlen(html));
}

// Shown in place of a page to a browser that is not paired yet.
static const char PAIR_GATE_HTML[] =
    "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Tezuka DVB-T Pairing</title><style>"
    "body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:20px;background:#111214;color:#f1f2f4;font-family:system-ui,-apple-system,sans-serif;}"
    ".box{width:100%;max-width:420px;background:#1b1d20;border:1px solid #30343a;border-radius:12px;padding:24px;box-shadow:0 12px 32px rgba(0,0,0,.45);}"
    "h1{margin:0 0 4px;font-size:1.1rem;}h2{margin:18px 0 8px;font-size:.9rem;}p{margin:0 0 14px;font-size:.82rem;color:#9aa0a8;}"
    "label{display:block;font-size:.76rem;color:#9aa0a8;margin-bottom:4px;}"
    "input[type=text]{width:100%;box-sizing:border-box;background:#121316;color:#f1f2f4;border:1px solid #363b42;border-radius:8px;padding:9px 11px;font-size:.9rem;margin-bottom:11px;}"
    "button.sub{width:100%;background:#F5B301;color:#1a1500;border:0;border-radius:8px;padding:10px 14px;font-size:.92rem;font-weight:700;cursor:pointer;}button:disabled{opacity:.6;}"
    ".err{margin-top:10px;font-size:.82rem;color:#ff6b5b;min-height:1.1em;}"
    ".code{font:700 2.6rem ui-monospace,monospace;letter-spacing:.25em;text-align:center;margin:14px 0;color:#F5B301;}"
    ".row{display:flex;align-items:center;justify-content:space-between;gap:10px;font-size:.82rem;padding:6px 0;border-top:1px solid #30343a;}"
    ".row button{background:#141518;color:#f1f2f4;border:1px solid #30343a;border-radius:6px;padding:4px 10px;cursor:pointer;}"
    "a{color:#F5B301;}"
    "</style></head><body><div class=\"box\">"
    "<h1>Tezuka &middot; DVB-T</h1><p id=\"h\">Pair this browser with the board. It is done once.</p>"
    "<form id=\"f\">"
    "<label>Name of this device</label><input type=\"text\" id=\"n\" maxlength=\"39\" required>"
    "<div id=\"cr\" style=\"display:none;\"><label>Pairing code</label>"
    "<input type=\"text\" id=\"c\" inputmode=\"numeric\" maxlength=\"6\" autocomplete=\"off\" placeholder=\"6 digits\"></div>"
    "<button type=\"submit\" class=\"sub\" id=\"b\">Pair</button><div class=\"err\" id=\"e\"></div></form>"
    "</div><script>"
    "const $=id=>document.getElementById(id);"
    "const u=navigator.userAgent,has=s=>u.indexOf(s)>=0;"
    "const os=has('Windows')?'Windows':has('Android')?'Android':(has('iPhone')||has('iPad'))?'iOS':has('Mac')?'Mac':has('Linux')?'Linux':'device';"
    "const br=has('Edg/')?'Edge':has('Chrome/')?'Chrome':has('Firefox/')?'Firefox':has('Safari/')?'Safari':'Browser';"
    "$('n').value=br+' on '+os;"
    "fetch('/api/pair/status',{cache:'no-store'}).then(r=>r.json()).then(s=>{"
    "if(s.code_required){$('cr').style.display='block';$('h').textContent='Enter the 6-digit code shown at http://'+location.hostname+':8089/pair';}"
    "else $('h').textContent='No device is paired yet: this one becomes the first, no code needed.';}).catch(()=>{});"
    "$('f').onsubmit=async ev=>{ev.preventDefault();const e=$('e'),b=$('b');b.disabled=true;e.textContent='';"
    "try{const r=await fetch('/api/pair',{method:'POST',headers:{'Content-Type':'application/json'},"
    "body:JSON.stringify({name:$('n').value.trim(),code:$('c').value.trim()})});"
    "const j=await r.json().catch(()=>({}));"
    "if(!r.ok||!j.ok){e.textContent=j.error||'Pairing failed';if(j.code_required)$('cr').style.display='block';b.disabled=false;return;}"
    "try{localStorage.setItem('dvbt_auth_token',j.token);}catch(_){}"
    "location.reload();}catch(x){e.textContent='Pairing failed: '+x.message;b.disabled=false;}};"
    "</script></body></html>";

// GET /pair: the pairing code, and for a paired browser the list of devices.
static const char PAIR_CODE_HTML[] =
    "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Tezuka DVB-T Pairing Code</title><style>"
    "body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:20px;background:#111214;color:#f1f2f4;font-family:system-ui,-apple-system,sans-serif;}"
    ".box{width:100%;max-width:420px;background:#1b1d20;border:1px solid #30343a;border-radius:12px;padding:24px;box-shadow:0 12px 32px rgba(0,0,0,.45);}"
    "h1{margin:0 0 4px;font-size:1.1rem;}h2{margin:18px 0 8px;font-size:.9rem;}p{margin:0 0 14px;font-size:.82rem;color:#9aa0a8;}"
    "label{display:block;font-size:.76rem;color:#9aa0a8;margin-bottom:4px;}"
    "input[type=text]{width:100%;box-sizing:border-box;background:#121316;color:#f1f2f4;border:1px solid #363b42;border-radius:8px;padding:9px 11px;font-size:.9rem;margin-bottom:11px;}"
    "button.sub{width:100%;background:#F5B301;color:#1a1500;border:0;border-radius:8px;padding:10px 14px;font-size:.92rem;font-weight:700;cursor:pointer;}button:disabled{opacity:.6;}"
    ".err{margin-top:10px;font-size:.82rem;color:#ff6b5b;min-height:1.1em;}"
    ".code{font:700 2.6rem ui-monospace,monospace;letter-spacing:.25em;text-align:center;margin:14px 0;color:#F5B301;}"
    ".row{display:flex;align-items:center;justify-content:space-between;gap:10px;font-size:.82rem;padding:6px 0;border-top:1px solid #30343a;}"
    ".row button{background:#141518;color:#f1f2f4;border:1px solid #30343a;border-radius:6px;padding:4px 10px;cursor:pointer;}"
    "a{color:#F5B301;}"
    "</style></head><body><div class=\"box\">"
    "<h1>Tezuka &middot; DVB-T pairing code</h1>"
    "<div class=\"code\" id=\"code\">------</div><p id=\"t\"></p>"
    "<h2>Paired devices</h2><div id=\"dl\"></div>"
    "</div><script>"
    "const $=id=>document.getElementById(id);"
    "let tok='';try{tok=localStorage.getItem('dvbt_auth_token')||'';}catch(_){}"
    "const H=tok?{Authorization:'Bearer '+tok}:{};"
    "async function code(){try{const r=await fetch('/api/pair/code',{cache:'no-store',headers:H});const j=await r.json();"
    "if(!r.ok||!j.ok){$('code').textContent='------';$('t').textContent=j.error||'Not available';return;}"
    "if(!j.code_required){$('code').textContent='------';$('t').textContent='No device is paired yet: the first app or browser that connects is paired without a code.';return;}"
    "$('code').textContent=j.code;"
    "$('t').textContent='Type this code in the app or browser to pair. It works once and changes every 10 minutes ('+Math.ceil(j.expires_in/60)+' min left).';"
    "}catch(x){$('t').textContent='Board not reachable';}}"
    "async function devs(){const el=$('dl');try{const r=await fetch('/api/pair/devices',{cache:'no-store',headers:H});"
    "if(!r.ok){el.textContent='Open this page from a paired browser to list and remove devices.';return;}"
    "const j=await r.json();el.textContent='';"
    "(j.devices||[]).forEach(d=>{const row=document.createElement('div');row.className='row';"
    "const sp=document.createElement('span');sp.textContent=d.name+(d.self?' (this browser)':'');"
    "const bt=document.createElement('button');bt.textContent='Unpair';"
    "bt.onclick=async()=>{if(!confirm('Unpair '+d.name+'?'))return;"
    "await fetch('/api/pair/unpair',{method:'POST',headers:Object.assign({'Content-Type':'application/json'},H),body:JSON.stringify({id:d.id})});devs();code();};"
    "row.appendChild(sp);row.appendChild(bt);el.appendChild(row);});"
    "}catch(x){el.textContent='';}}"
    "code();devs();setInterval(code,5000);"
    "</script></body></html>";

static const char* first_existing(const char* a, const char* b, const char* c) {
    if (a && access(a, R_OK) == 0) return a;
    if (b && access(b, R_OK) == 0) return b;
    if (c && access(c, R_OK) == 0) return c;
    return a;
}

typedef struct {
    int       cfd;
    int       upstream_port;
    int       bidi;
    TxDaemon* d;
    char*     fwd_req;
    size_t    fwd_len;
} RxProxyArg;

static int is_maia_path(const char* path) {
    if (strcmp(path, "/waterfall") == 0 || strncmp(path, "/waterfall/", 11) == 0) return 1;
    if (strncmp(path, "/api/ad9361", 11) == 0) return 1;
    if (strncmp(path, "/api/spectrometer", 17) == 0) return 1;
    if (strncmp(path, "/api/ddc", 8) == 0) return 1;
    if (strncmp(path, "/api/recorder", 13) == 0) return 1;
    if (strncmp(path, "/api/time", 9) == 0) return 1;
    if (strncmp(path, "/api/versions", 13) == 0) return 1;
    if (strncmp(path, "/api/geoloc", 11) == 0) return 1;
    if (strncmp(path, "/api/iqengine", 13) == 0) return 1;
    if (strncmp(path, "/api/waterfall", 14) == 0) return 1;
    return 0;
}

static void* rx_proxy_thread(void* arg) {
    RxProxyArg* pa = (RxProxyArg*)arg;
    int cfd = pa->cfd;
    int upstream_port = pa->upstream_port;
    int bidi = pa->bidi;
    TxDaemon* d = pa->d;
    char* fwd = pa->fwd_req;
    size_t fwd_len = pa->fwd_len;
    free(pa);

    int ufd = socket(AF_INET, SOCK_STREAM, 0);
    if (ufd < 0) {
        free(fwd); close(cfd);
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return NULL;
    }
    struct timeval tv_c = {3, 0};
    setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &tv_c, sizeof(tv_c));
    setsockopt(ufd, SOL_SOCKET, SO_SNDTIMEO, &tv_c, sizeof(tv_c));

    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)upstream_port);
    if (connect(ufd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
        const char* r502 = "HTTP/1.1 502 Bad Gateway\r\nContent-Type: application/json\r\n"
                           DVBT_SEC_HDRS
                           "Access-Control-Allow-Origin: *\r\nContent-Length: 45\r\nConnection: close\r\n\r\n"
                           "{\"ok\":false,\"error\":\"Upstream daemon offline\"}";
        send_all(cfd, r502, strlen(r502));
        free(fwd); close(ufd); close(cfd);
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return NULL;
    }

    send_all(ufd, fwd, fwd_len);
    free(fwd);

    // Clear receive timeout for long-lived streams / WebSockets, add a 25 s send
    // timeout on cfd so paused/zombie browser tabs behind :8089/:8489 get reaped cleanly
    struct timeval tv0 = {0, 0};
    struct timeval tv_snd = {25, 0};
    setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof(tv0));
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof(tv0));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv_snd, sizeof(tv_snd));
    int one = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(ufd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int sockbuf = 262144;
    setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sockbuf, sizeof(sockbuf));
    setsockopt(ufd, SOL_SOCKET, SO_RCVBUF, &sockbuf, sizeof(sockbuf));

    uint8_t buf[32768];
    int idle_ticks = 0;
    while (!g_stop) {
        struct pollfd pfds[2] = {
            {.fd = ufd, .events = POLLIN},
            {.fd = cfd, .events = POLLIN}
        };
        int pr = poll(pfds, 2, 1000);
        if (pr == 0) {
            // Reap idle Keep-Alive control proxy connections after 15 s (long-lived streams stay alive)
            if (bidi == 2 && ++idle_ticks >= 15) break;
            continue;
        }
        idle_ticks = 0;
        if (pr < 0) break;
        if (pfds[1].revents & (POLLHUP | POLLERR)) break;
        if (pfds[1].revents & POLLIN) {
            if (bidi) {
                ssize_t n = recv(cfd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                size_t off = 0;
                while (off < (size_t)n) {
                    ssize_t w = send(ufd, buf + off, (size_t)n - off, MSG_NOSIGNAL);
                    if (w <= 0) { n = -1; break; }
                    off += (size_t)w;
                }
                if (n < 0) break;
            } else {
                char drain[64];
                if (recv(cfd, drain, sizeof(drain), MSG_DONTWAIT) <= 0) break;
            }
        }
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = recv(ufd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            size_t off = 0;
            while (off < (size_t)n) {
                ssize_t w = send(cfd, buf + off, (size_t)n - off, MSG_NOSIGNAL);
                if (w <= 0) { off = (size_t)n; n = -1; break; }
                off += (size_t)w;
            }
            if (n < 0) break;
        }
    }

    close(ufd);
    close(cfd);
    pthread_mutex_lock(&d->lock);
    if (d->rx_proxy_active > 0) d->rx_proxy_active--;
    pthread_mutex_unlock(&d->lock);
    return NULL;
}

static void copy_hdr_line(const char* req, const char* hdr_end, const char* name, char* out, size_t out_sz) {
    out[0] = '\0';
    const char* h = strcasestr(req, name);
    if (h && hdr_end && h < hdr_end) {
        const char* e = strstr(h + 2, "\r\n");
        if (e && e <= hdr_end) {
            size_t n = (size_t)(e - (h + 2));
            if (n + 3 <= out_sz) {
                memcpy(out, h + 2, n);
                memcpy(out + n, "\r\n", 3);
            }
        }
    }
}

static int launch_rx_proxy(int cfd, TxDaemon* d, const char* method, const char* raw_path,
                           const char* req, const char* hdr_end, const char* body, size_t body_len,
                           const char* client_ip) {
    pthread_mutex_lock(&d->lock);
    if (d->rx_proxy_active >= 64) {
        pthread_mutex_unlock(&d->lock);
        return 0;
    }
    d->rx_proxy_active++;
    int rx_port = d->rx_port;
    pthread_mutex_unlock(&d->lock);

    const char* sub_path = raw_path + 3; // strip "/rx"
    if (!sub_path[0]) sub_path = "/";
    char auth_hdr[160] = "", ck_hdr[512] = "", ct_hdr[128] = "", ip_hdr[96] = "";

    char tok_fwd[65];
    if (dvbt_auth_extract_token(req, raw_path, tok_fwd)) {
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s\r\n", tok_fwd);
    } else {
        copy_hdr_line(req, hdr_end, "\r\nAuthorization:", auth_hdr, sizeof(auth_hdr));
    }
    copy_hdr_line(req, hdr_end, "\r\nCookie:", ck_hdr, sizeof(ck_hdr));
    copy_hdr_line(req, hdr_end, "\r\nContent-Type:", ct_hdr, sizeof(ct_hdr));
    if (client_ip && client_ip[0]) {
        snprintf(ip_hdr, sizeof(ip_hdr), "X-DVBT-Client-IP: %.47s\r\n", client_ip);
    }

    size_t cap = 1280 + body_len;
    char* fwd = (char*)malloc(cap);
    if (!fwd) {
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return 0;
    }
    // Always use Connection: close (bidi=0) on /rx/* reverse-proxy sockets!
    // Never pin a client's pooled Keep-Alive socket to :8088 across
    // multiple HTTP requests, or subsequent requests for "/" or "/DVB-T/*" on
    // the same pooled connection would be misrouted to dvbt_rx_daemon (:8088)
    // and return 404 Not Found!
    int hl = snprintf(fwd, cap,
                      "%s %s HTTP/1.1\r\n"
                      "Host: 127.0.0.1:%d\r\n"
                      "%s%s%s%s"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      method, sub_path, rx_port, auth_hdr, ck_hdr, ct_hdr, ip_hdr, body_len);
    if (hl < 0 || (size_t)hl + body_len > cap) {
        free(fwd);
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return 0;
    }
    if (body_len > 0) memcpy(fwd + hl, body, body_len);

    RxProxyArg* pa = (RxProxyArg*)malloc(sizeof(RxProxyArg));
    if (!pa) {
        free(fwd);
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return 0;
    }
    pa->cfd = cfd;
    pa->upstream_port = rx_port;
    pa->bidi = 0;
    pa->d = d;
    pa->fwd_req = fwd;
    pa->fwd_len = (size_t)hl + body_len;
    pthread_t tid;
    if (pthread_create(&tid, NULL, rx_proxy_thread, pa) != 0) {
        free(fwd); free(pa);
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}

static int launch_maia_proxy(int cfd, TxDaemon* d, const char* method, const char* raw_path,
                             const char* req, const char* hdr_end, const char* body, size_t body_len) {
    pthread_mutex_lock(&d->lock);
    if (d->rx_proxy_active >= 64) {
        pthread_mutex_unlock(&d->lock);
        return 0;
    }
    d->rx_proxy_active++;
    int maia_port = d->maia_port;
    pthread_mutex_unlock(&d->lock);

    char ct_hdr[128] = "", acc_hdr[256] = "", ae_hdr[128] = "";
    char upg_hdr[96] = "", conn_hdr[96] = "", wsk_hdr[160] = "", wsv_hdr[64] = "", wsp_hdr[128] = "";
    copy_hdr_line(req, hdr_end, "\r\nContent-Type:", ct_hdr, sizeof(ct_hdr));
    copy_hdr_line(req, hdr_end, "\r\nAccept:", acc_hdr, sizeof(acc_hdr));
    copy_hdr_line(req, hdr_end, "\r\nAccept-Encoding:", ae_hdr, sizeof(ae_hdr));
    copy_hdr_line(req, hdr_end, "\r\nUpgrade:", upg_hdr, sizeof(upg_hdr));
    copy_hdr_line(req, hdr_end, "\r\nSec-WebSocket-Key:", wsk_hdr, sizeof(wsk_hdr));
    copy_hdr_line(req, hdr_end, "\r\nSec-WebSocket-Version:", wsv_hdr, sizeof(wsv_hdr));
    copy_hdr_line(req, hdr_end, "\r\nSec-WebSocket-Protocol:", wsp_hdr, sizeof(wsp_hdr));
    int is_ws = (upg_hdr[0] && wsk_hdr[0]);
    if (is_ws) snprintf(conn_hdr, sizeof(conn_hdr), "Connection: Upgrade\r\n");
    else snprintf(conn_hdr, sizeof(conn_hdr), "Connection: close\r\n");

    size_t cap = 1536 + body_len;
    char* fwd = (char*)malloc(cap);
    if (!fwd) {
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return 0;
    }
    int hl = is_ws
        ? snprintf(fwd, cap,
                   "%s %s HTTP/1.1\r\n"
                   "Host: 127.0.0.1:%d\r\n"
                   "%s%s%s%s%s\r\n",
                   method, raw_path, maia_port, upg_hdr, conn_hdr, wsk_hdr, wsv_hdr, wsp_hdr)
        : snprintf(fwd, cap,
                   "%s %s HTTP/1.1\r\n"
                   "Host: 127.0.0.1:%d\r\n"
                   "%s%s%s"
                   "Content-Length: %zu\r\n"
                   "%s\r\n",
                   method, raw_path, maia_port, ct_hdr, acc_hdr, ae_hdr, body_len, conn_hdr);
    if (hl < 0 || (size_t)hl + body_len > cap) {
        free(fwd);
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return 0;
    }
    if (!is_ws && body_len > 0) memcpy(fwd + hl, body, body_len);

    RxProxyArg* pa = (RxProxyArg*)malloc(sizeof(RxProxyArg));
    if (!pa) {
        free(fwd);
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return 0;
    }
    pa->cfd = cfd;
    pa->upstream_port = maia_port;
    pa->bidi = is_ws ? 1 : 0;
    pa->d = d;
    pa->fwd_req = fwd;
    pa->fwd_len = (size_t)hl + (is_ws ? 0 : body_len);
    pthread_t tid;
    if (pthread_create(&tid, NULL, rx_proxy_thread, pa) != 0) {
        free(fwd); free(pa);
        pthread_mutex_lock(&d->lock); if (d->rx_proxy_active > 0) d->rx_proxy_active--; pthread_mutex_unlock(&d->lock);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}

static void send_json_ex(int fd, int code, const char* status, const char* extra_hdr, const char* j) {
    char hdr[640];
    int hl = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                      DVBT_SEC_HDRS
                      "Access-Control-Allow-Origin: *\r\n"
                      "%s"
                      "Content-Length: %zu\r\nCache-Control: no-store, no-cache, must-revalidate, private\r\nConnection: close\r\n\r\n",
                      code, status, extra_hdr ? extra_hdr : "", strlen(j));
    send_all(fd, hdr, (size_t)hl);
    send_all(fd, j, strlen(j));
}

static void send_json(int fd, const char* j) {
    send_json_ex(fd, 200, "OK", NULL, j);
}

#include "dvbt_asl.h"

// The automatic control claim of whoever started the transmitter lives as long as the transmission.
// Armed in standby (waiting for a stream, the resting state of a station) is not a transmission:
// the claim is not renewed there and runs out by itself, so nobody holds an idle board.
static void* claim_auto_thread(void* arg) {
    (void)arg;
    for (;;) {
        char own[DVBT_DEVNAME_MAX + 1] = "";            // the Dashboard may change it at any time
        (void)dvbt_device_name_own(own, sizeof(own));
        pthread_mutex_lock(&g_mux.lock);
        snprintf(g_mux.device, sizeof(g_mux.device), "%s", own);
        pthread_mutex_unlock(&g_mux.lock);
        sleep(2);
        pthread_mutex_lock(&g_tx.lock);
        int want = g_tx.want_run, on = g_tx.on_air;
        pthread_mutex_unlock(&g_tx.lock);
        if (!want) dvbt_claim_auto_tick(0);
        else if (on) dvbt_claim_auto_tick(1);
    }
    return NULL;
}

// Requests that change the transmitter's live configuration or key it: refused while another controller
// holds the control claim (dvbt_auth.h). Not /api/tx/stop and /api/tx/inhibit: taking the station off
// the air is never refused. Not the heartbeat, presets, pairing or admin endpoints.
static int tx_path_needs_control(const char* path) {
    static const char* const k[] = {
        "/api/tx/start", "/api/tx/standard", "/api/tx/iq_gain", "/api/tx/atten", "/api/mux/config",
        "/api/repeater/config", "/api/repeater/default_audio", "/api/repeater/mode",
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i)
        if (strcmp(path, k[i]) == 0) return 1;
    return 0;
}

// ============================================================================
// Remote receivers ("feeds"): another board's receiver sends its TS over the feed link (dvbt_feed.h) and
// the multiplexer carries it as service 2..4 (mux sources 1..3). doc/dvbt_repeater_dev.md, "Remote receivers".
//
// Access: every feed has its own key, valid for its slot only; the daemon keeps the verifier derived from
// it (feeds.json), never the key. A feed connection can do one thing: push TS into its slot. It may key
// the transmitter only if the operator turned "can key" on for that feed.
// Lock order: g_feed_lock before g_mux.lock / g_tx.lock (never the other way round).
// ============================================================================
#define FEED_CFG_FILE    "/boot/dvbt/feeds.json"
#define FEED_MAX_PENDING 4                       // connections between the 101 reply and their proof

typedef struct {
    // configuration (persisted)
    int       configured, enabled, can_key;
    char      name[33];
    char      verifier[65];
    long long created;
    // runtime
    unsigned  gen;                               // bumps on connect, re-key, turn-off, delete: older connections end
    int       connected;
    char      peer[48];
    double    t_conn, t_last;
    uint64_t  in_pkts, null_pkts, connects, rejects, sync_losses;
    double    kbps;
} FeedSlot;

static FeedSlot        g_feed[MUX_MAX_SRC];      // [1..3]; [0] unused (source 0 is the local input)
static pthread_mutex_t g_feed_lock = PTHREAD_MUTEX_INITIALIZER;
static FeedRl          g_feed_rl;
static int             g_feed_pending = 0;
static int             g_http_port = 8089;   // this daemon's HTTP port (the feed link connects to it)

static const char* feed_cfg_path(void) {
    return (dvbt_boot_sd_mounted() && access("/boot/dvbt", W_OK) == 0) ? FEED_CFG_FILE : "/tmp/dvbt_feeds.json";
}

// caller holds g_feed_lock
static void feed_config_save_locked(void) {
    char j[1536], nm[200];
    size_t pos = 0;
    pos += (size_t)snprintf(j + pos, sizeof(j) - pos, "{\"version\":1");
    for (int i = 1; i < MUX_MAX_SRC; ++i) {
        const FeedSlot* f = &g_feed[i];
        if (!f->configured) continue;
        pos += (size_t)snprintf(j + pos, sizeof(j) - pos,
                                ",\"f%d_enabled\":%s,\"f%d_can_key\":%s,\"f%d_name\":\"%s\",\"f%d_verifier\":\"%s\",\"f%d_created\":%lld",
                                i, f->enabled ? "true" : "false", i, f->can_key ? "true" : "false",
                                i, mux_json_esc(f->name, nm, sizeof(nm)), i, f->verifier, i, f->created);
    }
    pos += (size_t)snprintf(j + pos, sizeof(j) - pos, "}\n");
    const char* path = feed_cfg_path();
    if (dvbt_atomic_write_file(path, 0600, j, pos) != 0)
        fprintf(stderr, "[feed] could not write %s\n", path);
}

// The mux shows a slot that belongs to a feed as kind "feed" (its UDP port is then not opened)
static void feed_sync_mux_locked(void) {
    pthread_mutex_lock(&g_mux.lock);
    for (int i = 1; i < MUX_MAX_SRC; ++i)
        snprintf(g_mux.src[i].kind, sizeof(g_mux.src[i].kind), "%s", g_feed[i].configured ? "feed" : "udp");
    pthread_mutex_unlock(&g_mux.lock);
}

static void feed_config_load(void) {
    const char* paths[2] = {FEED_CFG_FILE, "/tmp/dvbt_feeds.json"};
    pthread_mutex_lock(&g_feed_lock);
    for (int pi = 0; pi < 2; ++pi) {
        FILE* fp = fopen(paths[pi], "r");
        if (!fp) continue;
        char b[2048];
        size_t n = fread(b, 1, sizeof(b) - 1, fp);
        fclose(fp);
        b[n] = '\0';
        for (int i = 1; i < MUX_MAX_SRC; ++i) {
            FeedSlot* f = &g_feed[i];
            char key[32], sv[96];
            int iv;
            double dv;
            snprintf(key, sizeof(key), "f%d_verifier", i);
            if (json_get_str(b, key, sv, sizeof(sv)) != 0 || !feed_is_hex(sv, 64)) continue;
            snprintf(f->verifier, sizeof(f->verifier), "%.64s", sv);
            f->configured = 1;
            f->enabled = 1;
            snprintf(key, sizeof(key), "f%d_enabled", i);
            if (json_get_bool(b, key, &iv) == 0) f->enabled = iv;
            snprintf(key, sizeof(key), "f%d_can_key", i);
            if (json_get_bool(b, key, &iv) == 0) f->can_key = iv;
            snprintf(key, sizeof(key), "f%d_name", i);
            if (json_get_str_dec(b, key, sv, sizeof(sv)) == 0) snprintf(f->name, sizeof(f->name), "%.32s", sv);
            snprintf(key, sizeof(key), "f%d_created", i);
            if (json_get_double(b, key, &dv) == 0) f->created = (long long)dv;
        }
        break;
    }
    feed_sync_mux_locked();
    pthread_mutex_unlock(&g_feed_lock);
}

// GET /api/repeater/feeds. key != NULL: the new key of slot key_slot, shown this once.
static int feed_status_json(char* out, size_t sz, const char* key, int key_slot) {
    size_t pos = 0;
    double now = now_sec();
    int64_t now_ns = mux_now_ns();
#define FJ(...) do { int _n = snprintf(out + pos, pos < sz ? sz - pos : 0, __VA_ARGS__); if (_n > 0) pos += (size_t)_n; } while (0)
    pthread_mutex_lock(&g_feed_lock);
    pthread_mutex_lock(&g_mux.lock);
    FJ("{\"ok\":true,\"mux_enabled\":%s,\"port\":%d,", g_mux.enabled ? "true" : "false", g_http_port);
    if (key) FJ("\"slot\":%d,\"key\":\"%s\",", key_slot, key);
    FJ("\"feeds\":[");
    for (int i = 1; i < MUX_MAX_SRC; ++i) {
        const FeedSlot* f = &g_feed[i];
        MuxSource* s = &g_mux.src[i];
        char nm[200], pe[100], sn0[49], sn[300];
        mux_service_name(&g_mux, s, i, sn0, sizeof(sn0));
        pthread_mutex_lock(&s->lock);
        double ovl_s = 0.0;
        int ovl = mux_src_overload(s, now_ns, &ovl_s);
        FJ("%s{\"slot\":%d,\"configured\":%s,\"enabled\":%s,\"can_key\":%s,\"name\":\"%s\",\"created\":%lld,"
           "\"connected\":%s,\"peer\":\"%s\",\"connected_s\":%.0f,\"age_s\":%.1f,\"kbps\":%.0f,"
           "\"in_pkts\":%llu,\"null_pkts\":%llu,\"connects\":%llu,\"rejects\":%llu,\"sync_losses\":%llu,"
           "\"service_id\":%u,\"service_name\":\"%s\",\"pmt_pid\":%u,\"mux_source_enabled\":%s,\"running\":%s,"
           "\"cap_kbps\":%d,\"out_pkts\":%llu,\"drop_pkts\":%llu,\"overflow_drops\":%llu,\"overload\":%s}",
           i > 1 ? "," : "", i, f->configured ? "true" : "false", f->enabled ? "true" : "false",
           f->can_key ? "true" : "false", mux_json_esc(f->name, nm, sizeof(nm)), f->created,
           f->connected ? "true" : "false", mux_json_esc(f->connected ? f->peer : "", pe, sizeof(pe)),
           f->connected ? now - f->t_conn : -1.0, (f->connected && f->t_last > 0.0) ? now - f->t_last : -1.0,
           f->connected ? f->kbps : 0.0,
           (unsigned long long)f->in_pkts, (unsigned long long)f->null_pkts, (unsigned long long)f->connects,
           (unsigned long long)f->rejects, (unsigned long long)f->sync_losses,
           s->sid, mux_json_esc(sn0, sn, sizeof(sn)), s->pid_base, s->enabled ? "true" : "false",
           mux_src_running(s, now_ns) ? "true" : "false", s->cap_kbps,
           (unsigned long long)s->out_pkts, (unsigned long long)s->drop_pkts, (unsigned long long)s->ovf_pkts,
           ovl ? "true" : "false");
        pthread_mutex_unlock(&s->lock);
    }
    FJ("]}");
    pthread_mutex_unlock(&g_mux.lock);
    pthread_mutex_unlock(&g_feed_lock);
#undef FJ
    return (int)pos;
}

// POST /api/repeater/feeds {"action":"create|update|rekey|delete","slot":1..3,"name":"..","can_key":bool,
// "enabled":bool,"cap_kbps":n}. Returns 0, or an HTTP status with a message. new_key (65 bytes) is filled
// by create and rekey; *slot_out is the slot acted on.
static int feed_config_post(const char* body, char* new_key, int* slot_out, char* err, size_t err_sz, char* what, size_t what_sz) {
    char action[16] = "", name[96] = "";
    double dv;
    int iv, slot = 0, have_name, have_cap = 0, cap = 0;
    new_key[0] = '\0';
    (void)json_get_str(body, "action", action, sizeof(action));
    if (json_get_double(body, "slot", &dv) == 0) slot = (int)dv;
    have_name = json_get_str_dec(body, "name", name, sizeof(name)) == 0;
    if (have_name) {
        for (char* c = name; *c; ++c) if ((unsigned char)*c < 0x20 || (unsigned char)*c > 0x7E) *c = '?';
        name[32] = '\0';
    }
    if (json_get_double(body, "cap_kbps", &dv) == 0 && dv >= 0 && dv <= 20000) { have_cap = 1; cap = (int)dv; }
    int is_create = strcmp(action, "create") == 0, is_update = strcmp(action, "update") == 0;
    int is_rekey = strcmp(action, "rekey") == 0, is_delete = strcmp(action, "delete") == 0;
    if (!is_create && !is_update && !is_rekey && !is_delete) {
        snprintf(err, err_sz, "action must be create, update, rekey or delete");
        return 400;
    }
    int rc = 0, src_enable = -1;
    pthread_mutex_lock(&g_feed_lock);
    if (is_create && slot == 0)
        for (int i = 1; i < MUX_MAX_SRC && !slot; ++i) if (!g_feed[i].configured) slot = i;
    if (slot < 1 || slot >= MUX_MAX_SRC) {
        snprintf(err, err_sz, is_create ? "all %d feed slots are in use" : "slot must be 1..%d", MUX_MAX_SRC - 1);
        rc = is_create ? 409 : 400;
    } else {
        FeedSlot* f = &g_feed[slot];
        if (is_create && f->configured) {
            snprintf(err, err_sz, "slot %d already has a feed (delete it, or use rekey)", slot);
            rc = 409;
        } else if (!is_create && !f->configured) {
            snprintf(err, err_sz, "slot %d has no feed", slot);
            rc = 404;
        } else if (is_delete) {
            unsigned g = f->gen + 1;
            memset(f, 0, sizeof(*f));
            f->gen = g;
            src_enable = 0;
            snprintf(what, what_sz, "Feed slot %d deleted", slot);
        } else {
            if (is_create || is_rekey) {
                char ver[65];
                if (dvbt_rand_hex(32, new_key) != 0 || feed_verifier_from_key(new_key, ver) != 0) {
                    new_key[0] = '\0';
                    snprintf(err, err_sz, "could not make a feed key");
                    rc = 500;
                } else {
                    if (is_create) {
                        unsigned g = f->gen;
                        memset(f, 0, sizeof(*f));
                        f->gen = g;
                        f->configured = 1;
                        f->enabled = 1;
                        f->created = (long long)time(NULL);
                        src_enable = 1;
                        // a received program is far above the 800 kbit/s default cap of an extra slot:
                        // no cap unless one is asked for (the local program has priority anyway)
                        if (!have_cap) { have_cap = 1; cap = 0; }
                    }
                    snprintf(f->verifier, sizeof(f->verifier), "%s", ver);
                    f->gen++;                        // a connection made with the old key ends
                }
            }
            if (rc == 0) {
                if (have_name) snprintf(f->name, sizeof(f->name), "%s", name);
                if (json_get_bool(body, "can_key", &iv) == 0) f->can_key = iv;
                if (json_get_bool(body, "enabled", &iv) == 0 && iv != f->enabled) {
                    f->enabled = iv;
                    if (!iv) f->gen++;
                    src_enable = iv;
                }
                snprintf(what, what_sz, "Feed slot %d %s: \"%s\", %s, can key %s", slot,
                         is_create ? "created" : is_rekey ? "re-keyed" : "updated", f->name,
                         f->enabled ? "on" : "off", f->can_key ? "yes" : "no");
            }
        }
        if (rc == 0) {
            feed_config_save_locked();
            feed_sync_mux_locked();
            // the feed's name is the service name; the slot follows the feed's on / off
            MuxSource* s = &g_mux.src[slot];
            pthread_mutex_lock(&g_mux.lock);
            pthread_mutex_lock(&s->lock);
            if (src_enable >= 0) s->enabled = src_enable;
            if (have_name && !is_delete) snprintf(s->name, sizeof(s->name), "%s", name);
            if (have_cap && !is_delete) s->cap_kbps = cap;
            pthread_mutex_unlock(&s->lock);
            pthread_mutex_unlock(&g_mux.lock);
        }
    }
    pthread_mutex_unlock(&g_feed_lock);
    if (rc == 0) mux_config_save(&g_mux);
    *slot_out = slot;
    return rc;
}

typedef struct { int cfd; int slot; char ip[48]; char nonce[FEED_NONCE_HEX + 1]; } FeedArg;

// One feed connection, from the 101 reply on: check the proof, then move TS into the slot's mux source.
static void* feed_ingest_thread(void* arg) {
    FeedArg* a = (FeedArg*)arg;
    int cfd = a->cfd, si = a->slot, ok = 0, can_key = 0;
    unsigned my_gen = 0;
    char line[128], dt[200], nm[33] = "";
    FeedSlot* f = &g_feed[si];
    int ln = feed_recv_line(cfd, line, sizeof(line), FEED_HANDSHAKE_S * 1000);
    double now = now_sec();
    pthread_mutex_lock(&g_feed_lock);
    if (ln == FEED_PROOF_HEX && f->configured && f->enabled && feed_proof_ok(f->verifier, a->nonce, si, line)) {
        ok = 1;
        feed_rl_ok(&g_feed_rl, a->ip, now);
        my_gen = ++f->gen;                           // an older connection of this slot ends
        f->connected = 1;
        snprintf(f->peer, sizeof(f->peer), "%s", a->ip);
        f->t_conn = now; f->t_last = 0.0; f->kbps = 0.0;
        f->connects++;
        can_key = f->can_key;
    } else {
        feed_rl_fail(&g_feed_rl, a->ip, now);
        f->rejects++;
    }
    snprintf(nm, sizeof(nm), "%s", f->name);
    g_feed_pending--;
    pthread_mutex_unlock(&g_feed_lock);
    if (!ok) {
        snprintf(dt, sizeof(dt), "Feed slot %d: wrong or missing proof", si);
        dvbt_access_log(a->ip, "feed", "feed", "FEED_REJECT", dt);
        (void)feed_send_all(cfd, "NO\n", 3);
        close(cfd);
        free(a);
        return NULL;
    }
    snprintf(dt, sizeof(dt), "Feed slot %d \"%s\" connected%s", si, nm, can_key ? " (can key)" : "");
    dvbt_access_log(a->ip, "feed", "feed", "FEED_CONNECT", dt);
    (void)feed_send_all(cfd, "OK\n", 3);

    struct timeval tv = {1, 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    static const int kPk = 64;
    uint8_t* buf = (uint8_t*)malloc((size_t)kPk * 188 * 2);
    uint8_t* outb = buf ? buf + (size_t)kPk * 188 : NULL;
    size_t have = 0;
    double t_last = now, t_rate = now, hb_t = 0.0;
    uint64_t rate_pk = 0;
    const char* why = "daemon stopping";
    while (!g_stop && buf) {
        ssize_t n = recv(cfd, buf + have, (size_t)kPk * 188 - have, 0);
        double t = now_sec();
        if (n == 0) { why = "closed by the receiver"; break; }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { why = "connection lost"; break; }
            n = 0;
        }
        if (n > 0) { t_last = t; have += (size_t)n; }
        if (t - t_last > FEED_IDLE_TIMEOUT_S) { why = "silent (no keep-alive)"; break; }

        int full = (int)(have / 188), no = 0, nulls = 0, bad = 0;
        for (int k = 0; k < full; ++k) {
            const uint8_t* p = buf + (size_t)k * 188;
            if (p[0] != 0x47) { bad = 1; break; }
            if ((((p[1] & 0x1F) << 8) | p[2]) == 0x1FFF) { nulls++; continue; }
            memcpy(outb + (size_t)no * 188, p, 188);
            no++;
        }
        have -= (size_t)full * 188;
        if (have && full) memmove(buf, buf + (size_t)full * 188, have);

        pthread_mutex_lock(&g_feed_lock);
        int stale = (f->gen != my_gen) || !f->enabled || !f->configured;
        can_key = f->can_key;
        if (!stale) {
            f->in_pkts += (uint64_t)no;
            f->null_pkts += (uint64_t)nulls;
            if (bad) f->sync_losses++;
            if (no > 0) f->t_last = t;
            rate_pk += (uint64_t)no;
            if (t - t_rate >= 1.0) {
                f->kbps = (double)rate_pk * 1.504 / (t - t_rate);
                rate_pk = 0; t_rate = t;
            }
        }
        pthread_mutex_unlock(&g_feed_lock);
        if (stale) { why = "replaced, re-keyed or turned off"; break; }
        if (bad) { why = "not a transport stream (sync lost)"; break; }

        if (no > 0) {
            if (can_key) {
                // Like the local receiver's feed (net_ingest_thread): the signal a remote receiver is locked on
                // counts as the control heartbeat, refreshed before its packets can key the transmitter.
                if (t - hb_t > 0.25) {
                    hb_t = t;
                    pthread_mutex_lock(&g_tx.lock);
                    if (g_tx.ctrl_hb_required) g_tx.last_ctrl_hb_ts = t;
                    pthread_mutex_unlock(&g_tx.lock);
                }
                __atomic_store_n(&g_feed_key_ns, mux_now_ns(), __ATOMIC_RELAXED);
            }
            mux_source_push(&g_mux, si, outb, no, mux_now_ns());
        }
    }
    pthread_mutex_lock(&g_feed_lock);
    if (f->gen == my_gen) { f->connected = 0; f->kbps = 0.0; }
    pthread_mutex_unlock(&g_feed_lock);
    snprintf(dt, sizeof(dt), "Feed slot %d \"%s\" ended: %s", si, nm, why);
    dvbt_access_log(a->ip, "feed", "feed", "FEED_CLOSE", dt);
    free(buf);
    close(cfd);
    free(a);
    return NULL;
}

// GET /api/feed/push?slot=N with "Upgrade: dvbt-feed" (no pairing token: the feed key is the credential).
// Returns 1 when the connection now belongs to a feed thread, 0 when a reply was sent and cfd is still ours.
static int feed_handle_push(int cfd, const char* req, const char* raw_path, const char* peer_ip) {
    static const char* r404 = "HTTP/1.1 404 Not Found\r\n" DVBT_SEC_HDRS "Content-Length: 0\r\nConnection: close\r\n\r\n";
    static const char* r429 = "HTTP/1.1 429 Too Many Requests\r\n" DVBT_SEC_HDRS "Content-Length: 0\r\nConnection: close\r\n\r\n";
    static const char* r503 = "HTTP/1.1 503 Service Unavailable\r\n" DVBT_SEC_HDRS "Content-Length: 0\r\nConnection: close\r\n\r\n";
    static const char* r400 = "HTTP/1.1 400 Bad Request\r\n" DVBT_SEC_HDRS "Content-Length: 0\r\nConnection: close\r\n\r\n";
    const char* up = strcasestr(req, "\r\nUpgrade:");
    const char* q = strstr(raw_path, "slot=");
    int slot = q ? atoi(q + 5) : 0;
    if (!up || !strcasestr(up, "dvbt-feed")) { send_all(cfd, r400, strlen(r400)); return 0; }
    const char* rep = NULL;
    FeedArg* a = NULL;
    pthread_mutex_lock(&g_feed_lock);
    if (slot < 1 || slot >= MUX_MAX_SRC || !g_feed[slot].configured || !g_feed[slot].enabled) rep = r404;
    else if (feed_rl_wait(&g_feed_rl, peer_ip, now_sec()) > 0.0) rep = r429;
    else if (g_feed_pending >= FEED_MAX_PENDING) rep = r503;
    else if ((a = (FeedArg*)calloc(1, sizeof(*a))) == NULL || dvbt_rand_hex(FEED_NONCE_HEX / 2, a->nonce) != 0) rep = r503;
    else g_feed_pending++;
    pthread_mutex_unlock(&g_feed_lock);
    if (rep) { free(a); send_all(cfd, rep, strlen(rep)); return 0; }
    a->cfd = cfd;
    a->slot = slot;
    snprintf(a->ip, sizeof(a->ip), "%s", peer_ip);
    char hdr[200];
    int hl = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: dvbt-feed\r\nConnection: Upgrade\r\nX-Feed-Nonce: %s\r\n\r\n",
                      a->nonce);
    struct timeval tv0 = {0, 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof(tv0));
    struct timeval tvs = {5, 0};
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tvs, sizeof(tvs));
    pthread_t tid;
    if (feed_send_all(cfd, hdr, (size_t)hl) != 0 || pthread_create(&tid, NULL, feed_ingest_thread, a) != 0) {
        pthread_mutex_lock(&g_feed_lock);
        g_feed_pending--;
        pthread_mutex_unlock(&g_feed_lock);
        free(a);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}

// ---- GET /stream.ts: the transmitted TS for a PC (tap ring near the top of this file) ---------------------
typedef struct { int cfd; int nulls; } TapArg;

static void* tap_client_thread(void* arg) {
    TapArg* a = (TapArg*)arg;
    int cfd = a->cfd, keep_nulls = a->nulls;
    free(a);
    static const size_t kChunk = 188 * 348;          // 65 kB
    uint8_t* chunk = (uint8_t*)malloc(kChunk);
    struct timeval tvs = {5, 0};
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tvs, sizeof(tvs));
    int sndbuf = 262144;
    setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    uint64_t rd = __atomic_load_n(&g_tap_wr, __ATOMIC_ACQUIRE);
    while (!g_stop && chunk) {
        uint64_t wr = __atomic_load_n(&g_tap_wr, __ATOMIC_ACQUIRE);
        if (wr - rd > TAP_BYTES - 64u * 188u) { rd = wr; continue; }      // a whole ring behind: skip to live
        if (wr == rd) {                                                    // nothing new: wait, notice a closed peer
            struct pollfd pf = {.fd = cfd, .events = POLLIN, .revents = 0};
            if (poll(&pf, 1, 20) > 0) {
                char c[64];
                ssize_t r = recv(cfd, c, sizeof(c), MSG_DONTWAIT);
                if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) break;
            }
            continue;
        }
        size_t n = (size_t)(wr - rd);
        if (n > kChunk) n = kChunk;
        size_t off = (size_t)(rd % TAP_BYTES), first = (size_t)(TAP_BYTES - off);
        if (first > n) first = n;
        memcpy(chunk, g_tap_buf + off, first);
        if (n > first) memcpy(chunk + first, g_tap_buf, n - first);
        if (__atomic_load_n(&g_tap_wr, __ATOMIC_ACQUIRE) - rd > TAP_BYTES - 188u) {   // overwritten while copying
            rd = __atomic_load_n(&g_tap_wr, __ATOMIC_ACQUIRE);
            continue;
        }
        rd += n;
        size_t len = n;
        if (!keep_nulls) {
            len = 0;
            for (size_t o = 0; o + 188 <= n; o += 188) {
                if ((((chunk[o + 1] & 0x1F) << 8) | chunk[o + 2]) == 0x1FFF) continue;
                if (len != o) memmove(chunk + len, chunk + o, 188);
                len += 188;
            }
        }
        if (len > 0 && feed_send_all(cfd, chunk, len) != 0) break;
    }
    free(chunk);
    __atomic_fetch_sub(&g_tap_clients, 1, __ATOMIC_RELEASE);
    close(cfd);
    return NULL;
}

// Returns 1 when the connection now belongs to a tap thread.
static int tap_handle_stream(int cfd, const char* raw_path) {
    if (!g_tap_buf || __atomic_add_fetch(&g_tap_clients, 1, __ATOMIC_ACQ_REL) > TAP_MAX_CLIENTS) {
        if (g_tap_buf) __atomic_fetch_sub(&g_tap_clients, 1, __ATOMIC_RELEASE);
        send_json_ex(cfd, 503, "Service Unavailable", NULL, "{\"ok\":false,\"error\":\"Too many stream clients\"}");
        return 0;
    }
    static const char* hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: video/mp2t\r\n"
        DVBT_SEC_HDRS
        "Cache-Control: no-cache, no-store, no-transform\r\n"
        "X-Accel-Buffering: no\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n";
    TapArg* a = (TapArg*)calloc(1, sizeof(*a));
    pthread_t tid;
    struct timeval tv0 = {0, 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof(tv0));
    if (a) { a->cfd = cfd; a->nulls = strstr(raw_path, "nulls=1") != NULL; }
    if (!a || feed_send_all(cfd, hdr, strlen(hdr)) != 0 || pthread_create(&tid, NULL, tap_client_thread, a) != 0) {
        free(a);
        __atomic_fetch_sub(&g_tap_clients, 1, __ATOMIC_RELEASE);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}

// ============================================================================
// Firmware updater bridge (/api/admin/fwupdate): the dashboard's Versions page asks dvbt_fwupdate
// (doc/dvbt_fwupdate.md) to check or install now. The updater keeps its own rules: signed manifest,
// sha256 of every file, never while the transmitter is in use, trial boot with rollback.
// ============================================================================
#define FWUPDATE_BIN    "/usr/sbin/dvbt_fwupdate"
#define FWUPDATE_STATUS "/tmp/dvbt_fwupdate.json"

// Run "dvbt_fwupdate <a1> [a2]" detached (double fork: no zombie, survives this daemon). 0 = started.
static int fwupdate_spawn(const char* a1, const char* a2) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        setsid();
        if (fork() != 0) _exit(0);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); }
        for (int fd = 3; fd < 1024; fd++) close(fd);
        execl(FWUPDATE_BIN, "dvbt_fwupdate", a1, a2, (char*)NULL);
        _exit(127);
    }
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    return 0;
}

// Root password bridge (/api/admin/rootpw): the dashboard warns while root still has the factory
// password and lets an administrator change it. /usr/sbin/dvbt_rootpw does the work; the passwords go
// to it on stdin. Returns its exit code (0 = ok), -1 when it could not be run; msg gets its one line.
#define ROOTPW_BIN "/usr/sbin/dvbt_rootpw"

static int rootpw_run(const char* mode, const char* input, char* msg, size_t msg_sz) {
    int in_p[2], out_p[2];
    if (msg_sz) msg[0] = '\0';
    if (pipe(in_p) != 0) return -1;
    if (pipe(out_p) != 0) { close(in_p[0]); close(in_p[1]); return -1; }
    pid_t pid = fork();
    if (pid < 0) { close(in_p[0]); close(in_p[1]); close(out_p[0]); close(out_p[1]); return -1; }
    if (pid == 0) {
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) dup2(dn, STDERR_FILENO);
        for (int fd = 3; fd < 1024; fd++) close(fd);
        execl(ROOTPW_BIN, "dvbt_rootpw", mode, (char*)NULL);
        _exit(127);
    }
    close(in_p[0]);
    close(out_p[1]);
    if (input && input[0]) {
        size_t len = strlen(input), off = 0;
        while (off < len) {
            ssize_t w = write(in_p[1], input + off, len - off);
            if (w < 0) { if (errno == EINTR) continue; break; }
            off += (size_t)w;
        }
    }
    close(in_p[1]);
    size_t got = 0;
    while (msg_sz && got < msg_sz - 1) {
        ssize_t r = read(out_p[0], msg + got, msg_sz - 1 - got);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        got += (size_t)r;
    }
    if (msg_sz) msg[got] = '\0';
    close(out_p[0]);
    for (size_t i = 0; i < got; i++) {
        char c = msg[i];
        if (c == '\n' || c == '\r') { msg[i] = '\0'; break; }
        if (c == '"' || c == '\\' || (unsigned char)c < 0x20) msg[i] = ' ';
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) { if (errno != EINTR) return -1; }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// FPGA choice (/api/admin/t2_decoder): Maia SDR core or the hardware decoder of DVB-T2, from the next
// start of the board on. /usr/sbin/dvbt_t2fpga does the work (doc/dvbt2/hardware_decoder.md). arg is
// "status", "on" or "off". Returns its exit code, -1 when it could not be run; out gets its first line.
#define T2FPGA_BIN_DEFAULT "/usr/sbin/dvbt_t2fpga"

static const char* t2fpga_bin(void) {
    const char* e = getenv("DVBT_T2FPGA_BIN");   // the API tests run without a board
    return (e && e[0]) ? e : T2FPGA_BIN_DEFAULT;
}

static int t2fpga_run(const char* arg, char* out, size_t out_sz) {
    int p[2];
    if (out_sz) out[0] = '\0';
    if (pipe(p) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); dup2(dn, STDERR_FILENO); }
        dup2(p[1], STDOUT_FILENO);
        for (int fd = 3; fd < 1024; fd++) close(fd);
        execl(t2fpga_bin(), "dvbt_t2fpga", arg, (char*)NULL);
        _exit(127);
    }
    close(p[1]);
    size_t got = 0;
    for (;;) {
        char tmp[128];
        ssize_t r = read(p[0], tmp, sizeof(tmp));
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        for (ssize_t i = 0; i < r; i++) if (got + 1 < out_sz) out[got++] = tmp[i];
    }
    if (out_sz) out[got] = '\0';
    close(p[0]);
    out[strcspn(out, "\r\n")] = '\0';
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) { if (errno != EINTR) return -1; }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// {"ok":true,"available":bool,"enabled":bool,"active":bool,"failed":bool,"restart_needed":bool}; -1 = error
static int build_t2fpga_json(char* out, size_t out_sz) {
    char st[256];
    int enabled = 0, active = 0;
    size_t n;
    if (t2fpga_run("status", st, sizeof(st)) != 0) return -1;
    n = strlen(st);
    if (n < 3 || st[0] != '{' || st[n - 1] != '}') return -1;
    if (json_get_bool(st, "enabled", &enabled) != 0 || json_get_bool(st, "active", &active) != 0) return -1;
    st[n - 1] = '\0';
    snprintf(out, out_sz, "{\"ok\":true,%s,\"restart_needed\":%s}", st + 1, enabled != active ? "true" : "false");
    return 0;
}

// {"ok":true,"installed":bool,"on_air":bool,"status":{...the updater's status file...}}
static void build_fwupdate_json(int on_air, char* out, size_t out_sz) {
    char st[1536] = "";
    FILE* f = fopen(FWUPDATE_STATUS, "r");
    if (f) {
        size_t n = fread(st, 1, sizeof(st) - 1, f);
        fclose(f);
        st[n] = '\0';
        while (n > 0 && (st[n - 1] == '\n' || st[n - 1] == '\r' || st[n - 1] == ' ')) st[--n] = '\0';
        if (n == 0 || st[0] != '{' || st[n - 1] != '}') st[0] = '\0';   // partial or foreign file
    }
    snprintf(out, out_sz, "{\"ok\":true,\"installed\":%s,\"on_air\":%s,\"status\":%s}",
             access(FWUPDATE_BIN, X_OK) == 0 ? "true" : "false", on_air ? "true" : "false",
             st[0] ? st : "{\"state\":\"unknown\"}");
}

// ============================================================================
// Minimal RFC 6455 WebSocket Binary Ingest (/ws/tx) for Browser WebCodecs TX
// ============================================================================
static inline uint32_t sha1_rol(uint32_t v, int bits) { return (v << bits) | (v >> (32 - bits)); }

static void sha1_digest(const uint8_t* msg, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301U, h1 = 0xEFCDAB89U, h2 = 0x98BADCFEU, h3 = 0x10325476U, h4 = 0xC3D2E1F0U;
    size_t bit_len = len * 8;
    size_t padded = ((len + 9 + 63) / 64) * 64;
    uint8_t* buf = (uint8_t*)calloc(padded, 1);
    if (!buf) return;
    memcpy(buf, msg, len);
    buf[len] = 0x80;
    for (int i = 0; i < 8; ++i) buf[padded - 1 - i] = (uint8_t)((bit_len >> (i * 8)) & 0xFFU);
    for (size_t off = 0; off < padded; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = ((uint32_t)buf[off + 4*i] << 24) | ((uint32_t)buf[off + 4*i + 1] << 16) |
                   ((uint32_t)buf[off + 4*i + 2] << 8) | (uint32_t)buf[off + 4*i + 3];
        }
        for (int i = 16; i < 80; ++i) w[i] = sha1_rol(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999U; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1U; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCU; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6U; }
            uint32_t t = sha1_rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = sha1_rol(b, 30); b = a; a = t;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    free(buf);
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[4*i]     = (uint8_t)(hs[i] >> 24);
        out[4*i + 1] = (uint8_t)(hs[i] >> 16);
        out[4*i + 2] = (uint8_t)(hs[i] >> 8);
        out[4*i + 3] = (uint8_t)(hs[i] & 0xFFU);
    }
}

static void base64_encode_20(const uint8_t in[20], char out[32]) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int j = 0;
    for (int i = 0; i < 20; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) |
                     ((i + 1 < 20 ? (uint32_t)in[i + 1] : 0U) << 8) |
                     (i + 2 < 20 ? (uint32_t)in[i + 2] : 0U);
        out[j++] = tbl[(v >> 18) & 63];
        out[j++] = tbl[(v >> 12) & 63];
        out[j++] = (i + 1 < 20) ? tbl[(v >> 6) & 63] : '=';
        out[j++] = (i + 2 < 20) ? tbl[v & 63] : '=';
    }
    out[j] = '\0';
}

static int ws_recv_exact(int fd, uint8_t* buf, size_t n) {
    size_t got = 0;
    while (got < n && !g_stop) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int pr = poll(&pfd, 1, 500);
        if (pr == 0) continue;
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
        ssize_t r = recv(fd, buf + got, n - got, 0);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return (got == n) ? 0 : -1;
}

typedef struct {
    int cfd;
    TxDaemon* d;
} WsClientArg;

static int spawn_ws_remux(const char* bin, int cur_mux, int vbr, int tport, pid_t* out_pid) {
    *out_pid = -1;
    if (!bin) return -1;
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    char mux_str[32], tcp_url[64];
    snprintf(mux_str, sizeof(mux_str), "%d", cur_mux);
    snprintf(tcp_url, sizeof(tcp_url), "tcp://127.0.0.1:%d", tport);

    pid_t pid = fork();
    if (pid == 0) {
        dup2(pfd[0], STDIN_FILENO);
        close(pfd[0]); close(pfd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); close(dn); }
        execl(bin, "ffmpeg_remux",
              "-hide_banner", "-nostats", "-loglevel", "warning",
              "-fflags", "+nobuffer+genpts+discardcorrupt", "-flags", "low_delay",
              "-probesize", "65536", "-analyzeduration", "150000",
              "-f", "mpegts", "-i", "pipe:0",
              "-map", "0:v:0", "-map", "0:a:0?",
              "-c:v", "copy", "-c:a", "copy",
              "-bsf:v", "h264_metadata=aud=insert:tick_rate=60000/1001",
              "-flush_packets", "1", "-muxdelay", "0.50", "-muxpreload", "0.50", "-max_interleave_delta", "200000",
              "-f", "mpegts", "-mpegts_flags", "+resend_headers",
              "-mpegts_transport_stream_id", "435",
              "-mpegts_original_network_id", "435",
              "-mpegts_service_id", "435",
              "-mpegts_pmt_start_pid", "0x0640",
              "-mpegts_start_pid", "0x0641",
              vbr ? "-pcr_period" : "-muxrate", vbr ? "20" : mux_str,         // VBR in mux mode
              "-pcr_period", "20", "-pat_period", "0.08", "-sdt_period", "0.20",
              tcp_url, (char*)NULL);
        _exit(127);
    }
    close(pfd[0]);
    if (pid > 0) {
#ifdef F_SETPIPE_SZ
        // 128 KB pipe absorbs bursty browser IDR keyframes (up to ~100 KB) without stalling WS reads
        (void)fcntl(pfd[1], F_SETPIPE_SZ, 131072);
#endif
        *out_pid = pid;
        return pfd[1];
    }
    close(pfd[1]);
    return -1;
}

static void stop_ws_remux(int* wfd, pid_t* pid) {
    if (*wfd >= 0) { close(*wfd); *wfd = -1; }
    if (*pid > 0) {
        kill(*pid, SIGTERM);
        int st = 0;
        for (int i = 0; i < 15; ++i) {
            if (waitpid(*pid, &st, WNOHANG) == *pid) { *pid = -1; return; }
            struct timespec ts = {0, 10000000L}; // 10 ms
            nanosleep(&ts, NULL);
        }
        kill(*pid, SIGKILL);
        waitpid(*pid, &st, 0);
        *pid = -1;
    }
}

static void* ws_tx_ingest_thread(void* arg) {
    WsClientArg* wa = (WsClientArg*)arg;
    int cfd = wa->cfd;
    TxDaemon* d = wa->d;
    free(wa);
    // Clear short HTTP header SO_RCVTIMEO so long-running browser WebSocket streams never falsely time out
    struct timeval tv_none = {0, 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv_none, sizeof(tv_none));

    // Prefer piping browser TS through onboard zero-transcode ffmpeg_remux for exact CBR muxrate + NTSC tick_rate
    const char* bin = NULL;
    if (access("/usr/bin/ffmpeg_remux", X_OK) == 0) bin = "/usr/bin/ffmpeg_remux";
    else if (access("/boot/dvbt/ffmpeg_remux", X_OK) == 0) bin = "/boot/dvbt/ffmpeg_remux";

    int remux_wfd = -1;
    pid_t remux_pid = -1;
    pthread_mutex_lock(&d->lock);
    int cur_mux = dvbt_muxrate_bps(d->bw_mhz, d->fec_code, d->gi_sel, d->mod_code);
    int tport = d->tcp_port;
    pthread_mutex_unlock(&d->lock);
    int cur_vbr = g_mux.enabled;                     // the child's mode: VBR in mux mode, CBR otherwise
    if (bin) {
        remux_wfd = spawn_ws_remux(bin, cur_mux, cur_vbr, tport, &remux_pid);
    }

    pthread_mutex_lock(&d->lock);
    d->ws_sessions++;
    d->ws_active++;
    d->ws_remux_active = (remux_wfd >= 0) ? 1 : 0;
    d->ws_last_muxrate = cur_mux;
    pthread_mutex_unlock(&d->lock);
    fprintf(stderr, "[ws_tx] session #%llu start (remux=%s, muxrate=%d)\n",
            (unsigned long long)d->ws_sessions, (remux_wfd >= 0) ? bin : "direct", cur_mux);

    uint8_t ts_acc[188];
    int ts_acc_len = 0;
    uint8_t* payload = NULL;
    size_t pay_cap = 0;
    uint64_t sess_frames = 0, sess_bytes = 0;

    while (!g_stop) {
        pthread_mutex_lock(&d->lock);
        int ws_disarmed = d->sdr_disarmed;
        pthread_mutex_unlock(&d->lock);
        if (ws_disarmed) break;
        uint8_t h2[2];
        if (ws_recv_exact(cfd, h2, 2) != 0) break;
        uint8_t opcode = h2[0] & 0x0FU;
        int masked = (h2[1] & 0x80U) != 0;
        uint64_t plen = (uint64_t)(h2[1] & 0x7FU);
        if (plen == 126) {
            uint8_t ext[2];
            if (ws_recv_exact(cfd, ext, 2) != 0) break;
            plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
        } else if (plen == 127) {
            uint8_t ext[8];
            if (ws_recv_exact(cfd, ext, 8) != 0) break;
            plen = 0;
            for (int i = 0; i < 8; ++i) plen = (plen << 8) | (uint64_t)ext[i];
        }
        if (plen > 2U * 1024U * 1024U) break;
        uint8_t mask[4] = {0, 0, 0, 0};
        if (masked && ws_recv_exact(cfd, mask, 4) != 0) break;
        if (plen > pay_cap) {
            uint8_t* np = (uint8_t*)realloc(payload, (size_t)plen);
            if (!np) break;
            payload = np;
            pay_cap = (size_t)plen;
        }
        if (plen > 0 && ws_recv_exact(cfd, payload, (size_t)plen) != 0) break;
        if (masked) {
            for (size_t i = 0; i < (size_t)plen; ++i) payload[i] ^= mask[i & 3U];
        }
        if (opcode == 0x08U) {
            uint8_t cl[2] = {0x88, 0x00};
            send_all(cfd, cl, 2);
            break;
        }
        if (opcode == 0x09U) {
            // Ping -> Pong (also refreshes control deadman heartbeat)
            pthread_mutex_lock(&d->lock);
            d->last_ctrl_hb_ts = now_sec();
            pthread_mutex_unlock(&d->lock);
            uint8_t pg[2] = {0x8A, (uint8_t)(plen < 126 ? plen : 0)};
            send_all(cfd, pg, 2);
            if (plen < 126 && plen > 0) send_all(cfd, payload, (size_t)plen);
            continue;
        }
        if (opcode == 0x02U || opcode == 0x00U) {
            sess_frames++;
            sess_bytes += (uint64_t)plen;
            pthread_mutex_lock(&d->lock);
            d->ws_frames++;
            d->ws_bytes += (uint64_t)plen;
            d->last_ctrl_hb_ts = now_sec();
            d->ctrl_hb_required = 1;
            int want_mux = dvbt_muxrate_bps(d->bw_mhz, d->fec_code, d->gi_sel, d->mod_code);
            int cur_tport = d->tcp_port;
            pthread_mutex_unlock(&d->lock);
            // If FEC/Mod/BW or mux mode changed mid-session, respawn ffmpeg_remux (new RF muxrate / CBR <-> VBR)
            int want_vbr = g_mux.enabled;
            if (bin && remux_wfd >= 0 && (want_mux != cur_mux || want_vbr != cur_vbr)) {
                fprintf(stderr, "[ws_tx] RF muxrate %d -> %d bps, mux mode %d -> %d; respawning ffmpeg_remux\n",
                        cur_mux, want_mux, cur_vbr, want_vbr);
                stop_ws_remux(&remux_wfd, &remux_pid);
                cur_mux = want_mux;
                cur_vbr = want_vbr;
                remux_wfd = spawn_ws_remux(bin, cur_mux, cur_vbr, cur_tport, &remux_pid);
                pthread_mutex_lock(&d->lock);
                d->ws_remux_active = (remux_wfd >= 0) ? 1 : 0;
                d->ws_last_muxrate = cur_mux;
                pthread_mutex_unlock(&d->lock);
            }
            if (remux_wfd >= 0) {
                size_t wr = 0;
                while (wr < (size_t)plen && !g_stop) {
                    struct pollfd wpfd = {.fd = remux_wfd, .events = POLLOUT};
                    int pr = poll(&wpfd, 1, 1500);
                    if (pr <= 0 || (wpfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                        fprintf(stderr, "[ws_tx] ffmpeg_remux pipe stalled/closed (pr=%d revents=0x%x) after %llu bytes — falling back to direct ring\n",
                                pr, wpfd.revents, (unsigned long long)sess_bytes);
                        stop_ws_remux(&remux_wfd, &remux_pid);
                        pthread_mutex_lock(&d->lock);
                        d->ws_remux_active = 0;
                        d->ws_remux_exits++;
                        pthread_mutex_unlock(&d->lock);
                        break;
                    }
                    ssize_t w = write(remux_wfd, payload + wr, (size_t)plen - wr);
                    if (w <= 0) {
                        fprintf(stderr, "[ws_tx] ffmpeg_remux pipe write broke (errno=%d) after %llu bytes — falling back to direct ring\n",
                                errno, (unsigned long long)sess_bytes);
                        stop_ws_remux(&remux_wfd, &remux_pid);
                        pthread_mutex_lock(&d->lock);
                        d->ws_remux_active = 0;
                        d->ws_remux_exits++;
                        pthread_mutex_unlock(&d->lock);
                        break;
                    }
                    wr += (size_t)w;
                }
            } else {
                pthread_mutex_lock(&d->lock);
                int is_on_air = d->on_air;
                pthread_mutex_unlock(&d->lock);
                for (size_t i = 0; i < (size_t)plen; ++i) {
                    if (ts_acc_len == 0 && payload[i] != 0x47) continue;
                    ts_acc[ts_acc_len++] = payload[i];
                    if (ts_acc_len == 188) {
                        ts_ring_push(&d->ring, ts_acc, is_on_air);
                        ts_acc_len = 0;
                    }
                }
            }
        }
    }

    free(payload);
    stop_ws_remux(&remux_wfd, &remux_pid);
    pthread_mutex_lock(&d->lock);
    if (d->ws_active > 0) d->ws_active--;
    if (d->ws_active == 0) d->ws_remux_active = 0;
    pthread_mutex_unlock(&d->lock);
    fprintf(stderr, "[ws_tx] session end (frames=%llu, bytes=%llu)\n",
            (unsigned long long)sess_frames, (unsigned long long)sess_bytes);
    close(cfd);
    return NULL;
}

// Answers a WebSocket request. Returns 0 when it is not one.
static int ws_handshake(int cfd, const char* req) {
    const char* k = strcasestr(req, "Sec-WebSocket-Key:");
    if (!k) return 0;
    k += 18;
    while (*k == ' ' || *k == '\t') k++;
    char key[128] = {0};
    size_t i = 0;
    while (k[i] && k[i] != '\r' && k[i] != '\n' && i + 1 < sizeof(key)) {
        key[i] = k[i]; i++;
    }
    while (i > 0 && (key[i - 1] == ' ' || key[i - 1] == '\t')) key[--i] = '\0';
    if (i < 8) return 0;

    char concat[200];
    int clen = snprintf(concat, sizeof(concat), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    uint8_t digest[20];
    sha1_digest((const uint8_t*)concat, (size_t)clen, digest);
    char accept_b64[32];
    base64_encode_20(digest, accept_b64);

    char resp[256];
    int rlen = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 101 Switching Protocols\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Accept: %s\r\n\r\n",
                        accept_b64);
    send_all(cfd, resp, (size_t)rlen);
    return 1;
}

static int try_handle_ws_upgrade(int cfd, const char* req, TxDaemon* d) {
    if (!ws_handshake(cfd, req)) return 0;

    // Clear short HTTP receive timeout for long-lived WebSocket stream
    struct timeval tv0 = {0, 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof(tv0));

    WsClientArg* wa = (WsClientArg*)malloc(sizeof(WsClientArg));
    if (!wa) return 0;
    wa->cfd = cfd;
    wa->d = d;
    pthread_t tid;
    if (pthread_create(&tid, NULL, ws_tx_ingest_thread, wa) != 0) {
        free(wa);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}

#include "dvbt_asl_ws.h"

// /api/perf sampler callback: the same JSON /api/tx/status serves (gain fields included, read-only here)
static void perf_tx_status_cb(char* out, size_t sz) {
    build_tx_status_json_ex(&g_tx, out, sz);
}

int main(int argc, char** argv) {
    pts_probe_open();
    int port = 8089;
    int rx_port = 8088;
    int maia_port = 80;
    uint32_t fpga_base = 0x43C40000U;
    const char* html_path = "/root/dvbt-web/tx_standalone.html";
    const char* ts_file   = "/boot/dvbt/test_pattern.ts";
    int unkey_idle_ms = 2000;
    int catchup_ms = 50;

    int cli_rf_port = 0;
    int opt;
    while ((opt = getopt(argc, argv, "p:R:M:f:H:t:c:U:C:Xh")) != -1) {
        switch (opt) {
            case 'X': g_radio_fm = 1; break;     // the radio is the AllStar node's: start disarmed
            case 'p': port = atoi(optarg); break;
            case 'R': rx_port = atoi(optarg); break;
            case 'c': cli_rf_port = (atoi(optarg) == 2) ? 2 : 1; g_tx_rf_port = cli_rf_port; break;
            case 'U': unkey_idle_ms = atoi(optarg); break;
            case 'C': catchup_ms = atoi(optarg); break;
            case 'M': maia_port = atoi(optarg); break;
            case 'f': fpga_base = (uint32_t)strtoul(optarg, NULL, 0); break;
            case 'H': html_path = optarg; break;
            case 't': ts_file = optarg; break;
            default:
                fprintf(stderr, "Usage: %s [-p 8089] [-R 8088] [-M 80] [-f 0x43C40000] [-H tx_standalone.html] [-t test_pattern.ts] [-c 1|2 (TX port)] [-U unkey_idle_ms (2000)] [-C catchup_ms (50, 0 = off)] [-X (leave the radio to the AllStar node)]\n", argv[0]);
                return 1;
        }
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGUSR1, on_sigusr1);
    signal(SIGPIPE, SIG_IGN);

    // Always start safely muted! Except when the FM radio of the AllStar node is running already. The wait is for a
    // daemon before this one that has not quite ended.
    int radio_ours = radio_lock(g_radio_fm ? 0 : 3000);
    if (radio_ours) rf_tx_mute();
    if (!radio_ours) g_radio_fm = 1;
    if (g_radio_fm) radio_unlock();

    TxFpga fpga = {.fd = -1, .regs = NULL, .base = 0};
    if (fpga_base != 0) (void)tx_fpga_open(&fpga, fpga_base);
    vcxo_open();

    memset(&g_tx, 0, sizeof(g_tx));
    rt_mutex_init(&g_tx.lock);
    ts_ring_init(&g_tx.ring);
    g_tx.fpga        = &fpga;
    g_tx.freq_mhz    = 0.0; // Unset until configured by operator or loaded from tx_rf.json
    g_tx.bw_mhz      = 2.0;
    g_tx.fec_code    = DVBT_FEC_23;
    g_tx.gi_sel      = 0;
    g_tx.mod_code    = DVBT_MOD_QPSK;
    g_tx.atten_db    = -5.0;
    g_tx.iq_gain_db  = g_tx.iq_gain_saved = 9.4;
    g_tx.tx_gain_q12 = iq_gain_db_to_q12(g_tx.iq_gain_db); fm_att_from_gain(g_tx.iq_gain_db); // ~12128 (+9.4 dB -> 6000 LSB RMS)
    g_tx.deadman_sec = 15;      // RF Safety: drop TX if browser/control session lost > 15 s
    g_tx.max_tx_sec  = 180;     // RF Safety: 3-minute default max TX time-out timer (FCC 97.213)
    g_tx.rtmp_key[0] = '\0';    // Generated randomly on first boot (fresh SD) if not in tx_rf.json
    tx_rf_prefs_load(&g_tx);
    presets_load();
    if (cli_rf_port) g_tx_rf_port = cli_rf_port;
    if (g_tx.fpga && g_tx.fpga->regs) g_tx.fpga->regs[TX_REG_TX_GAIN] = g_tx.tx_gain_q12;
    strcpy(g_tx.source, "udp");
    g_tx.auto_key    = 1; // Boot armed in Auto-Key Standby (RF stays muted at -89 dB / LO off until stream arrives!)
    g_tx.want_run    = (access("/tmp/dvbt_tx_inhibit", F_OK) == 0) ? 0 : 1;
    if (g_radio_fm) {
        g_tx.sdr_disarmed = 1;
        g_tx.auto_key = g_tx.want_run = 0;
        // both DVB-T cores let the samples of the FM radio through
        if (!is_pluto_board()) (void)fpga_write_bypass_phys(DVBT_RX_BASE, DVBT_RX_MAGIC);
        tx_fpga_disable(g_tx.fpga);
        (void)fpga_write_bypass_phys(0x43C40000U, DVBT_TX_MAGIC);
    }
    strncpy(g_tx.ts_file, ts_file, sizeof(g_tx.ts_file) - 1);
    load_operator_profile(&g_tx);
    if (!g_tx.rtmp_key[0]) {
        dvbt_stream_key_generate(g_tx.rtmp_key, sizeof(g_tx.rtmp_key));
        g_tx.rtmp_key_generated = 1;
        tx_rf_prefs_save(&g_tx);
        fprintf(stderr, "[security] First boot: generated random %d-char OBS RTMP stream key (saved to %s)\n",
                DVBT_STREAM_KEY_GEN_LEN, tx_rf_prefs_path());
        dvbt_access_log("local", "system", "admin", "TX_RTMP_KEY_AUTOGEN",
                        "Generated random first-boot OBS RTMP stream key");
    } else {
        DvbtKeyAssessment boot_ka;
        if (dvbt_stream_key_assess(g_tx.rtmp_key, g_tx.callsign, &boot_ka)) {
            fprintf(stderr, "[security] WARNING: Configured OBS RTMP stream key is weak (%s): %s\n",
                    boot_ka.code, boot_ka.reason);
        }
    }
    ntp_config_load(&g_tx);
    g_tx.udp_port    = 5000;
    g_tx.tcp_port    = 5000;
    g_tx.unkey_idle_ms = (unkey_idle_ms >= 50 && unkey_idle_ms <= 10000) ? unkey_idle_ms : 2000;
    g_tx.catchup_ms = (catchup_ms >= 0 && catchup_ms <= 1000) ? catchup_ms : 50;
    g_tx.keyup_ms = -1.0;
    g_tx.last_unkey_ms = -1.0;
    g_tx.rtmp_port   = 1935;
    g_tx.rx_port     = rx_port;
    g_tx.maia_port   = maia_port;
    g_tx.rtmp_pid    = -1;
    strcpy(g_tx.status_msg, g_radio_fm ? "Radio in use by the AllStar node (FM)" : "Standby (Armed) — waiting for RTMP :1935 / UDP :5000 / TCP :5000...");

    mux_init(&g_mux);
    mux_defaults(&g_mux);
    mux_config_load(&g_mux);
    feed_config_load();                              // remote receivers (feeds.json): their slots become kind "feed"
    g_http_port = port;
    g_tap_buf = (uint8_t*)malloc((size_t)TAP_BYTES); // GET /stream.ts ring; without it the endpoint answers 503
    for (int si = 1; si < MUX_MAX_SRC; ++si) {
        pthread_t mt;
        if (pthread_create(&mt, NULL, mux_udp_ingest_thread, (void*)(intptr_t)si) == 0) pthread_detach(mt);
    }
    {
        pthread_t at;
        if (pthread_create(&at, NULL, mux_aux_ingest_thread, NULL) == 0) pthread_detach(at);
        // audio of the board's AllStarLink node, on images that have one
        if (access(asl_bin(), X_OK) == 0 && pthread_create(&at, NULL, asl_audio_thread, NULL) == 0) pthread_detach(at);
    }
    pthread_t net_tid, mod_tid, rtmp_tid, ntp_tid;
    pthread_create(&net_tid, NULL, net_ingest_thread, &g_tx);
    pthread_create(&mod_tid, NULL, tx_mod_thread, &g_tx);
    pthread_create(&rtmp_tid, NULL, rtmp_remux_thread, &g_tx);
    pthread_create(&ntp_tid, NULL, ntp_sync_thread, &g_tx);
    pthread_t claim_tid;
    if (pthread_create(&claim_tid, NULL, claim_auto_thread, NULL) == 0) pthread_detach(claim_tid);
    perf_start(perf_tx_status_cb, &g_stop);

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    // This loop serves one request at a time, and it is how the transmitter is
    // unkeyed. Only hand it connections that have already sent something: a
    // client that connects and stays silent is left to the kernel, which drops
    // it after a few seconds, instead of holding up everybody else.
    int defer_s = 3;
    setsockopt(sfd, IPPROTO_TCP, TCP_DEFER_ACCEPT, &defer_s, sizeof(defer_s));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);
    if (bind(sfd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(sfd, 64) < 0) {
        perror("[tx_web] bind/listen");
        g_stop = 1;
    } else {
        fprintf(stderr, "[tx_web] Standalone FPGA TX Control Panel listening on http://0.0.0.0:%d/\n", port);
    }

    const size_t req_cap = 16384;
    char* req = (char*)malloc(req_cap);
    while (!g_stop && req) {
        struct pollfd pfd = {.fd = sfd, .events = POLLIN};
        if (poll(&pfd, 1, 200) <= 0) continue;
        struct sockaddr_in peer = {0};
        socklen_t peer_len = sizeof(peer);
        int cfd = accept(sfd, (struct sockaddr*)&peer, &peer_len);
        if (cfd < 0) continue;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        char peer_ip[48] = "unknown";
        inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));

        struct timeval tv = {2, 0};
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        size_t tot = 0;
        const char* hdr_end = NULL;
        size_t content_len = 0;
        // The 2 s timeout above is per recv(): bound the whole request too, so a
        // client that sends a byte now and then cannot hold the loop for long.
        struct timespec rd_t0;
        clock_gettime(CLOCK_MONOTONIC, &rd_t0);
        while (tot < req_cap - 1) {
            struct timespec rd_now;
            clock_gettime(CLOCK_MONOTONIC, &rd_now);
            if (rd_now.tv_sec - rd_t0.tv_sec >= 4) break;
            ssize_t n = recv(cfd, req + tot, req_cap - 1 - tot, 0);
            if (n <= 0) break;
            tot += (size_t)n;
            req[tot] = '\0';
            if (!hdr_end) {
                hdr_end = strstr(req, "\r\n\r\n");
                if (hdr_end) {
                    const char* cl = strcasestr(req, "Content-Length:");
                    if (cl && cl < hdr_end) content_len = (size_t)strtoul(cl + 15, NULL, 10);
                }
            }
            if (hdr_end) {
                size_t body_have = tot - (size_t)((hdr_end + 4) - req);
                if (body_have >= content_len) break;
            }
        }
        if (tot == 0) { close(cfd); continue; }
        req[tot] = '\0';

        char method[16] = {0}, raw_path[256] = {0}, path[256] = {0};
        sscanf(req, "%15s %255s", method, raw_path);
        snprintf(path, sizeof(path), "%s", raw_path);
        char* qm = strchr(path, '?');
        if (qm) *qm = '\0';
        const char* body = hdr_end ? hdr_end + 4 : "";
        size_t body_len = hdr_end ? (tot - (size_t)((hdr_end + 4) - req)) : 0;
        char client_ip[48];
        dvbt_auth_client_ip(req, peer_ip, client_ip);
        int is_https_req = dvbt_req_is_https(req);
        const char* sec_ck = is_https_req ? "; Secure" : "";

        DvbtAuthConfig ac_cur;
        dvbt_auth_load(&ac_cur);

        int inj_flags = 1;

        if (strcmp(method, "OPTIONS") == 0) {
            const char* r204 =
                "HTTP/1.1 204 No Content\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                "Access-Control-Allow-Headers: Content-Type, Authorization\r\n"
                "Content-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(cfd, r204, strlen(r204));
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
            if (!dvbt_auth_check_request(req, raw_path)) {
                send_html(cfd, PAIR_GATE_HTML);
            } else {
                const char* dash = first_existing("/root/index.html", "/boot/dvbt/tezuka_index.html", html_path);
                serve_static_file(cfd, dash, "text/html; charset=utf-8", inj_flags);
            }
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/tx") == 0 || strcmp(path, "/tx.html") == 0 || strcmp(path, "/DVB-T/tx.html") == 0)) {
            int p_role = DVBT_ROLE_NONE;
            char p_user[32] = {0};
            if (!dvbt_auth_check_request_role(req, raw_path, p_user, sizeof(p_user), &p_role)) {
                send_html(cfd, PAIR_GATE_HTML);
            } else if (!dvbt_role_can_tx(p_role)) {
                dvbt_access_log(client_ip, p_user, dvbt_role_to_str(p_role), "FORBIDDEN", "Blocked access to /DVB-T/tx.html");
                send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required to access DVB-T Transmitter\"}");
            } else {
                const char* tf = first_existing(html_path, "/root/DVB-T/tx.html", "/root/dvbt-web/tx_standalone.html");
                serve_static_file(cfd, tf, "text/html; charset=utf-8", inj_flags);
            }
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/DVB-T/") == 0 || strcmp(path, "/DVB-T/index.html") == 0)) {
            if (!dvbt_auth_check_request(req, raw_path)) {
                send_html(cfd, PAIR_GATE_HTML);
            } else {
                const char* rf = first_existing("/root/DVB-T/index.html", "/root/dvbt-web/index.html", "/boot/dvbt/web/index.html");
                serve_static_file(cfd, rf, "text/html; charset=utf-8", inj_flags);
            }
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/DVB-T/webcam.html") == 0 || strcmp(path, "/DVB-T/webcam_browser.html") == 0 || strcmp(path, "/webcam.html") == 0)) {
            int p_role = DVBT_ROLE_NONE;
            char p_user[32] = {0};
            if (!dvbt_auth_check_request_role(req, raw_path, p_user, sizeof(p_user), &p_role)) {
                send_html(cfd, PAIR_GATE_HTML);
            } else if (!dvbt_role_can_tx(p_role)) {
                dvbt_access_log(client_ip, p_user, dvbt_role_to_str(p_role), "FORBIDDEN", "Blocked access to /DVB-T/webcam.html");
                send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required to access DVB-T Webcam\"}");
            } else {
                const char* wf = first_existing("/root/DVB-T/webcam.html", "/root/dvbt-web/webcam_browser.html", "/boot/dvbt/web/webcam_browser.html");
                serve_static_file(cfd, wf, "text/html; charset=utf-8", inj_flags);
            }
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/DVB-T/repeater.html") == 0 || strcmp(path, "/repeater.html") == 0 || strcmp(path, "/repeater") == 0)) {
            int p_role = DVBT_ROLE_NONE;
            char p_user[32] = {0};
            if (!dvbt_auth_check_request_role(req, raw_path, p_user, sizeof(p_user), &p_role)) {
                send_html(cfd, PAIR_GATE_HTML);
            } else if (!dvbt_role_can_tx(p_role)) {
                dvbt_access_log(client_ip, p_user, dvbt_role_to_str(p_role), "FORBIDDEN", "Blocked access to /DVB-T/repeater.html");
                send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required to access DVB-T Repeater\"}");
            } else {
                const char* pf = first_existing("/root/DVB-T/repeater.html", "/root/dvbt-web/repeater.html", "/boot/dvbt/web/repeater.html");
                serve_static_file(cfd, pf, "text/html; charset=utf-8", inj_flags);
            }
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/DVB-T/mpegts.js") == 0 || strcmp(path, "/mpegts.js") == 0)) {
            const char* mf = first_existing("/root/DVB-T/mpegts.js", "/root/dvbt-web/mpegts.js", "/boot/dvbt/web/mpegts.js");
            if (access(mf, R_OK) != 0) mf = "/root/vendor/mpegts/mpegts.js";
            serve_static_file(cfd, mf, "application/javascript", 0);
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/DVB-T/h264_1slice_worker.js") == 0 || strcmp(path, "/h264_1slice_worker.js") == 0)) {
            const char* wf = first_existing("/root/DVB-T/h264_1slice_worker.js", "/root/dvbt-web/h264_1slice_worker.js", "/boot/dvbt/web/h264_1slice_worker.js");
            serve_static_file(cfd, wf, "application/javascript", 0);
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/DVB-T/h264_1slice.js") == 0 || strcmp(path, "/h264_1slice.js") == 0)) {
            const char* jf = first_existing("/root/DVB-T/h264_1slice.js", "/root/dvbt-web/h264_1slice.js", "/boot/dvbt/web/h264_1slice.js");
            serve_static_file(cfd, jf, "application/javascript", 0);
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/DVB-T/h264_1slice.wasm") == 0 || strcmp(path, "/h264_1slice.wasm") == 0)) {
            const char* wm = first_existing("/root/DVB-T/h264_1slice.wasm", "/root/dvbt-web/h264_1slice.wasm", "/boot/dvbt/web/h264_1slice.wasm");
            serve_static_file(cfd, wm, "application/wasm", 0);
        } else if (strcmp(method, "GET") == 0 && strcmp(path, "/ca.crt") == 0) {
            serve_static_file(cfd, "/mnt/jffs2/maia-sdr-ca.crt", "application/x-x509-ca-cert", 0);
        } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/auth/status") == 0) {
            // Who am I, for the pages. A paired device is the admin; there are no accounts.
            int auth_role = DVBT_ROLE_NONE;
            char auth_user[40] = {0}, u_call[24] = {0};
            int authed = dvbt_auth_check_request_role(req, raw_path, auth_user, sizeof(auth_user), &auth_role);
            if (authed) {
                pthread_mutex_lock(&g_tx.lock);
                snprintf(u_call, sizeof(u_call), "%.23s", g_tx.callsign);
                pthread_mutex_unlock(&g_tx.lock);
            }
            char j[320];
            snprintf(j, sizeof(j),
                     "{\"ok\":true,\"authenticated\":%s,\"pairing\":%s,"
                     "\"username\":\"%s\",\"role\":\"%s\",\"callsign\":\"%s\"}",
                     authed ? "true" : "false",
                     ac_cur.pairing ? "true" : "false",
                     authed ? auth_user : "",
                     authed ? dvbt_role_to_str(auth_role) : "none",
                     u_call);
            send_json(cfd, j);
        } else if (strcmp(method, "GET") == 0 && strcmp(path, "/pair") == 0) {
            send_html(cfd, PAIR_CODE_HTML);
        } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/pair/status") == 0) {
            char p_tok[65], p_name[40] = "", p_id[12] = "";
            int paired = dvbt_auth_extract_token(req, raw_path, p_tok) &&
                         dvbt_pair_token_valid(p_tok, p_name, sizeof(p_name), p_id, sizeof(p_id));
            int ndev = dvbt_pair_count();
            char j[384];
            snprintf(j, sizeof(j),
                     "{\"ok\":true,\"pairing\":%s,\"paired\":%s,\"devices\":%d,\"code_required\":%s,"
                     "\"id\":\"%s\",\"name\":\"%s\"}",
                     ac_cur.pairing ? "true" : "false", paired ? "true" : "false", ndev,
                     (ac_cur.pairing && !paired && ndev > 0) ? "true" : "false",
                     p_id, p_name);
            send_json(cfd, j);
        } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/pair/code") == 0) {
            // The code is for the people at home: a paired device may read it, and
            // so may anybody who reaches this plain-HTTP port from a private network.
            char p_tok[65];
            int paired = dvbt_auth_extract_token(req, raw_path, p_tok) &&
                         dvbt_pair_token_valid(p_tok, NULL, 0, NULL, 0);
            char code[8] = "";
            long ttl = 0;
            int ndev = dvbt_pair_count();
            if (!ac_cur.pairing) {
                send_json_ex(cfd, 400, "Bad Request", NULL, "{\"ok\":false,\"error\":\"Pairing is turned off on this board\"}");
            } else if (!paired && !dvbt_peer_is_lan(peer_ip)) {
                send_json_ex(cfd, 403, "Forbidden", NULL,
                             "{\"ok\":false,\"error\":\"The pairing code is shown only on the local network, at http://<board>:8089/pair\"}");
            } else if (ndev == 0) {
                send_json(cfd, "{\"ok\":true,\"code_required\":false,\"code\":\"\",\"expires_in\":0,\"devices\":0}");
            } else if (dvbt_pair_code_get(code, &ttl) != 0) {
                send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"Could not make a pairing code\"}");
            } else {
                char j[160];
                snprintf(j, sizeof(j), "{\"ok\":true,\"code_required\":true,\"code\":\"%s\",\"expires_in\":%ld,\"devices\":%d}", code, ttl, ndev);
                send_json(cfd, j);
            }
        } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/pair") == 0) {
            long wait_s = 0;
            pthread_mutex_lock(&g_tx.lock);
            int rl_ok = dvbt_rl_check(&g_tx.pair_rl, client_ip, &wait_s);
            pthread_mutex_unlock(&g_tx.lock);
            char name_in[64] = "", code_in[16] = "";
            (void)dvbt_auth_jstr(body, "name", name_in, sizeof(name_in));
            if (dvbt_auth_jstr(body, "code", code_in, sizeof(code_in)) != 0) {
                long long code_num = -1;   // a client may send the code as a number
                if (dvbt_auth_jll(body, "code", &code_num) == 0 && code_num >= 0 && code_num <= 999999)
                    snprintf(code_in, sizeof(code_in), "%06lld", code_num);
            }
            int ndev = dvbt_pair_count();
            if (!ac_cur.pairing) {
                send_json_ex(cfd, 400, "Bad Request", NULL, "{\"ok\":false,\"error\":\"Pairing is turned off on this board\"}");
            } else if (!rl_ok) {
                char j[160];
                snprintf(j, sizeof(j), "{\"ok\":false,\"error\":\"Too many wrong codes, wait %ld s\"}", wait_s);
                send_json_ex(cfd, 429, "Too Many Requests", NULL, j);
            } else if (ndev >= DVBT_PAIR_MAX) {
                send_json_ex(cfd, 409, "Conflict", NULL, "{\"ok\":false,\"error\":\"Too many paired devices: unpair one first\"}");
            } else if (ndev > 0 && !code_in[0]) {
                // No code given: tell the client it needs one, without counting a wrong try.
                send_json_ex(cfd, 403, "Forbidden", NULL,
                             "{\"ok\":false,\"code_required\":true,\"error\":\"Pairing code required\"}");
            } else if (ndev > 0 && !dvbt_pair_code_check(code_in)) {
                pthread_mutex_lock(&g_tx.lock);
                dvbt_rl_record_fail(&g_tx.pair_rl, client_ip, 5, 60);
                pthread_mutex_unlock(&g_tx.lock);
                dvbt_access_log(client_ip, name_in, "none", "PAIR_FAIL", "Wrong or expired pairing code");
                send_json_ex(cfd, 403, "Forbidden", NULL,
                             "{\"ok\":false,\"code_required\":true,\"error\":\"Wrong or expired pairing code\"}");
            } else {
                char new_tok[65], new_id[12];
                if (dvbt_pair_add(name_in, new_tok, new_id) != 0) {
                    send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"Could not store the pairing\"}");
                } else {
                    pthread_mutex_lock(&g_tx.lock);
                    dvbt_rl_clear(&g_tx.pair_rl, client_ip);
                    pthread_mutex_unlock(&g_tx.lock);
                    dvbt_access_log(client_ip, name_in, "admin", "PAIR_OK", ndev == 0 ? "First device paired" : "Device paired with code");
                    char ck[240], j[256];
                    // No expiry: a paired device stays paired until it is unpaired.
                    snprintf(ck, sizeof(ck),
                             "Set-Cookie: dvbt_auth=%s; Path=/; HttpOnly; SameSite=Lax%s; Max-Age=315360000\r\n",
                             new_tok, sec_ck);
                    snprintf(j, sizeof(j), "{\"ok\":true,\"token\":\"%s\",\"id\":\"%s\",\"first\":%s}",
                             new_tok, new_id, ndev == 0 ? "true" : "false");
                    send_json_ex(cfd, 200, "OK", ck, j);
                }
            }
        } else if (strcmp(method, "GET") == 0 && strcmp(path, FEED_PATH) == 0) {
            // TS feed from another board's receiver: its credential is the feed key of its slot (dvbt_feed.h),
            // not a pairing token, and all it can do is push TS into that slot.
            if (feed_handle_push(cfd, req, raw_path, peer_ip)) continue;   // cfd now owned by the feed thread
        } else {
            // All remaining endpoints are for paired devices only
            int req_role = DVBT_ROLE_NONE;
            char req_user[32] = {0};
            char req_key[64], ctl_j[960], ctl_what[64];
            int ctl_code = 0;
            dvbt_claim_request_key(req, raw_path, client_ip, req_key, sizeof(req_key));
            snprintf(ctl_what, sizeof(ctl_what), "%.8s %.50s", method, path);
            if (!dvbt_auth_check_request_role(req, raw_path, req_user, sizeof(req_user), &req_role)) {
                send_json_ex(cfd, 401, "Unauthorized", NULL, "{\"ok\":false,\"auth_required\":true,\"error\":\"Authentication required\"}");
            } else if ((ctl_code = dvbt_claim_http(method, path, body, req_key, req_user, client_ip,
                                                   dvbt_role_to_str(req_role), ctl_j, sizeof(ctl_j))) != 0) {
                // control claim: /api/control/status, /claim, /release (dvbt_auth.h)
                send_json_ex(cfd, ctl_code, ctl_code == 200 ? "OK" : ctl_code == 423 ? "Locked" : ctl_code == 403 ? "Forbidden" : "Internal Server Error", NULL, ctl_j);
            } else if (strcmp(method, "POST") == 0 && tx_path_needs_control(path) &&
                       dvbt_claim_check(req_key, client_ip, req_user, dvbt_role_to_str(req_role), ctl_what, ctl_j, sizeof(ctl_j))) {
                send_json_ex(cfd, 423, "Locked", NULL, ctl_j);   // another controller holds the board
            } else if (strncmp(path, "/api/asl/", 9) == 0) {
                if (asl_handle(cfd, method, path, body, client_ip, req_user, req_role)) continue;   // its thread owns cfd now
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/pair/devices") == 0) {
                if (req_role < DVBT_ROLE_ADMIN) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    char self_tok[65], self_id[12] = "";
                    if (dvbt_auth_extract_token(req, raw_path, self_tok))
                        (void)dvbt_pair_token_valid(self_tok, NULL, 0, self_id, sizeof(self_id));
                    DvbtPairDev devs[DVBT_PAIR_MAX];
                    int cnt = dvbt_pair_load(devs);
                    char j[DVBT_PAIR_MAX * 128 + 64];
                    size_t off = (size_t)snprintf(j, sizeof(j), "{\"ok\":true,\"devices\":[");
                    for (int i = 0; i < cnt; ++i) {
                        int n = snprintf(j + off, sizeof(j) - off, "%s{\"id\":\"%s\",\"name\":\"%s\",\"created\":%lld,\"self\":%s}",
                                         i ? "," : "", devs[i].id, devs[i].name, devs[i].created,
                                         (self_id[0] && strcmp(self_id, devs[i].id) == 0) ? "true" : "false");
                        if (n <= 0 || (size_t)n >= sizeof(j) - off - 4) break;
                        off += (size_t)n;
                    }
                    snprintf(j + off, sizeof(j) - off, "]}");
                    send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/pair/unpair") == 0) {
                if (req_role < DVBT_ROLE_ADMIN) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    // No id: the device unpairs itself.
                    char un_id[12] = "", self_tok[65];
                    if (dvbt_auth_jstr(body, "id", un_id, sizeof(un_id)) != 0 || !un_id[0]) {
                        if (dvbt_auth_extract_token(req, raw_path, self_tok))
                            (void)dvbt_pair_token_valid(self_tok, NULL, 0, un_id, sizeof(un_id));
                    }
                    int rc = dvbt_pair_remove(un_id);
                    if (rc == 1) {
                        dvbt_access_log(client_ip, req_user, "admin", "UNPAIR", un_id);
                        send_json(cfd, "{\"ok\":true}");
                    } else if (rc == 0) {
                        send_json_ex(cfd, 404, "Not Found", NULL, "{\"ok\":false,\"error\":\"No such paired device\"}");
                    } else {
                        send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"Could not store the pairing list\"}");
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/admin/net_lock") == 0) {
                DvbtNetLock nl;
                dvbt_net_lock_load(&nl);
                int active = dvbt_net_lock_is_active(&nl);
                char j[256];
                snprintf(j, sizeof(j),
                         "{\"ok\":true,\"active\":%s,\"manual\":%s,\"sched_enabled\":%s,"
                         "\"day\":%d,\"start_min\":%d,\"end_min\":%d,\"tz_offset_min\":%d}",
                         active ? "true" : "false", nl.manual ? "true" : "false",
                         nl.sched_enabled ? "true" : "false", nl.day, nl.start_min, nl.end_min, nl.tz_offset_min);
                send_json(cfd, j);
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/admin/net_lock") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FORBIDDEN", "Non-admin attempted /api/admin/net_lock");
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    DvbtNetLock nl;
                    dvbt_net_lock_load(&nl);
                    int b = 0;
                    long long v = 0;
                    if (dvbt_auth_jbool(body, "manual", &b) == 0) nl.manual = b ? 1 : 0;
                    if (dvbt_auth_jbool(body, "sched_enabled", &b) == 0) nl.sched_enabled = b ? 1 : 0;
                    if (dvbt_auth_jll(body, "day", &v) == 0 && v >= -1 && v <= 6) nl.day = (int)v;
                    if (dvbt_auth_jll(body, "start_min", &v) == 0 && v >= 0 && v < 1440) nl.start_min = (int)v;
                    if (dvbt_auth_jll(body, "end_min", &v) == 0 && v >= 0 && v < 1440) nl.end_min = (int)v;
                    if (dvbt_auth_jll(body, "tz_offset_min", &v) == 0 && v >= -720 && v <= 840) nl.tz_offset_min = (int)v;
                    dvbt_net_lock_save(&nl);
                    int active = dvbt_net_lock_is_active(&nl);
                    char dt[96];
                    snprintf(dt, sizeof(dt), "manual=%d sched=%d active=%d", nl.manual, nl.sched_enabled, active);
                    dvbt_access_log(client_ip, req_user, "admin", "NET_LOCK", dt);
                    char j[256];
                    snprintf(j, sizeof(j),
                             "{\"ok\":true,\"active\":%s,\"manual\":%s,\"sched_enabled\":%s,"
                             "\"day\":%d,\"start_min\":%d,\"end_min\":%d,\"tz_offset_min\":%d}",
                             active ? "true" : "false", nl.manual ? "true" : "false",
                             nl.sched_enabled ? "true" : "false", nl.day, nl.start_min, nl.end_min, nl.tz_offset_min);
                    send_json(cfd, j);
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/admin/ntp") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    char j[768];
                    build_ntp_json(&g_tx, j, sizeof(j));
                    send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/admin/ntp") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FORBIDDEN", "Non-admin attempted /api/admin/ntp");
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    long long set_ep = 0;
                    if (dvbt_auth_jll(body, "set_epoch", &set_ep) == 0 && set_ep >= 1700000000LL && set_ep <= 4102444800LL) {
                        (void)sntp_apply_epoch(&g_tx, (time_t)set_ep, 0, "admin browser clock");
                        dvbt_access_log(client_ip, req_user, "admin", "NTP_SYNC", "Clock synced from admin browser");
                        char j[768];
                        build_ntp_json(&g_tx, j, sizeof(j));
                        send_json(cfd, j);
                    } else {
                        int en = g_tx.ntp_enabled, sync_now = 1;
                        char srv_in[128] = "", srv_clean[96] = "";
                        (void)dvbt_auth_jbool(body, "enabled", &en);
                        (void)dvbt_auth_jbool(body, "sync_now", &sync_now);
                        int has_srv = (dvbt_auth_jstr(body, "server", srv_in, sizeof(srv_in)) == 0 && srv_in[0]);
                        if (has_srv && !validate_ntp_server(srv_in, srv_clean, sizeof(srv_clean))) {
                            send_json_ex(cfd, 400, "Bad Request", NULL,
                                         "{\"ok\":false,\"error\":\"Invalid NTP server hostname or IP address\"}");
                        } else {
                            pthread_mutex_lock(&g_tx.lock);
                            g_tx.ntp_enabled = en ? 1 : 0;
                            if (has_srv) snprintf(g_tx.ntp_server, sizeof(g_tx.ntp_server), "%s", srv_clean);
                            char cur_srv[96];
                            snprintf(cur_srv, sizeof(cur_srv), "%s", g_tx.ntp_server);
                            pthread_mutex_unlock(&g_tx.lock);
                            ntp_config_save(en ? 1 : 0, cur_srv);

                            char err[128] = "";
                            int sync_ok = 1;
                            if (en && sync_now) {
                                if (sntp_sync_once(&g_tx, cur_srv, err, sizeof(err)) != 0) {
                                    sync_ok = 0;
                                    pthread_mutex_lock(&g_tx.lock);
                                    snprintf(g_tx.ntp_status, sizeof(g_tx.ntp_status), "%s", err[0] ? err : "NTP sync failed");
                                    pthread_mutex_unlock(&g_tx.lock);
                                }
                            }
                            char dt[128];
                            snprintf(dt, sizeof(dt), "server=%.60s enabled=%d sync=%s", cur_srv, en ? 1 : 0, sync_ok ? "ok" : "err");
                            dvbt_access_log(client_ip, req_user, "admin", "NTP_CONFIG", dt);
                            char j[768];
                            build_ntp_json(&g_tx, j, sizeof(j));
                            send_json(cfd, j);
                        }
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/admin/access_log") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FORBIDDEN", "Non-admin attempted /api/admin/access_log");
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    char* lj = dvbt_access_log_read_json();
                    if (lj) {
                        send_json(cfd, lj);
                        free(lj);
                    } else {
                        send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"oom\"}");
                    }
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/admin/access_log/clear") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    dvbt_access_log_clear(client_ip, req_user);
                    send_json(cfd, "{\"ok\":true}");
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/admin/fwupdate") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    pthread_mutex_lock(&g_tx.lock);
                    int fw_air = g_tx.on_air;
                    pthread_mutex_unlock(&g_tx.lock);
                    char j[2048];
                    build_fwupdate_json(fw_air, j, sizeof(j));
                    send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/admin/fwupdate") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FORBIDDEN", "Unauthorized POST /api/admin/fwupdate");
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    char act[16] = "";
                    json_get_str(body, "action", act, sizeof(act));
                    int do_install = strcmp(act, "install") == 0;
                    pthread_mutex_lock(&g_tx.lock);
                    int fw_air = g_tx.on_air;
                    pthread_mutex_unlock(&g_tx.lock);
                    if (!do_install && strcmp(act, "check") != 0) {
                        send_json_ex(cfd, 400, "Bad Request", NULL, "{\"ok\":false,\"error\":\"Specify action: check|install\"}");
                    } else if (access(FWUPDATE_BIN, X_OK) != 0) {
                        send_json_ex(cfd, 404, "Not Found", NULL, "{\"ok\":false,\"error\":\"This image has no updater (dvbt_fwupdate)\"}");
                    } else if (do_install && fw_air) {
                        send_json_ex(cfd, 409, "Conflict", NULL, "{\"ok\":false,\"error\":\"Transmitter is on air. Stop transmitting, then install.\"}");
                    } else if (fwupdate_spawn(do_install ? "install" : "check", do_install ? "--now" : NULL) != 0) {
                        send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"Could not start the updater\"}");
                    } else {
                        if (do_install)
                            dvbt_access_log(client_ip, req_user, "admin", "FW_INSTALL_REQ",
                                            "Dashboard asked dvbt_fwupdate to install now (the board reboots if an update installs)");
                        send_json(cfd, "{\"ok\":true,\"started\":true}");
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/admin/rootpw") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else if (access(ROOTPW_BIN, X_OK) != 0) {
                    send_json_ex(cfd, 404, "Not Found", NULL, "{\"ok\":false,\"error\":\"This image has no dvbt_rootpw\"}");
                } else {
                    char m[128];
                    int rc = rootpw_run("status", NULL, m, sizeof(m));
                    if (rc != 0) {
                        send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"Could not read the password state\"}");
                    } else {
                        send_json(cfd, strcmp(m, "default") == 0 ? "{\"ok\":true,\"default\":true}" : "{\"ok\":true,\"default\":false}");
                    }
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/admin/rootpw") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FORBIDDEN", "Unauthorized POST /api/admin/rootpw");
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else if (access(ROOTPW_BIN, X_OK) != 0) {
                    send_json_ex(cfd, 404, "Not Found", NULL, "{\"ok\":false,\"error\":\"This image has no dvbt_rootpw\"}");
                } else {
                    char cur[130] = "", npw[130] = "", in[272], m[160], j[256];
                    if (json_get_str_dec(body, "current", cur, sizeof(cur) - 1) != 0 ||
                        json_get_str_dec(body, "new_password", npw, sizeof(npw) - 1) != 0 || !npw[0]) {
                        send_json_ex(cfd, 400, "Bad Request", NULL, "{\"ok\":false,\"error\":\"Specify current and new_password\"}");
                    } else {
                        snprintf(in, sizeof(in), "%s\n%s\n", cur, npw);
                        int rc = rootpw_run("set", in, m, sizeof(m));
                        memset(in, 0, sizeof(in));
                        memset(cur, 0, sizeof(cur));
                        memset(npw, 0, sizeof(npw));
                        if (rc == 0 || rc == 4) {
                            dvbt_access_log(client_ip, req_user, "admin", "ROOT_PW_CHANGED",
                                            rc == 0 ? "Root password changed and saved" : "Root password changed, not saved in flash");
                            snprintf(j, sizeof(j), "{\"ok\":true,\"saved\":%s,\"message\":\"%s\"}", rc == 0 ? "true" : "false", m);
                            send_json(cfd, j);
                        } else if (rc == 2) {
                            dvbt_access_log(client_ip, req_user, "admin", "ROOT_PW_DENIED", "Wrong current root password");
                            sleep(2);
                            send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"The current password is not right\"}");
                        } else if (rc == 3) {
                            snprintf(j, sizeof(j), "{\"ok\":false,\"error\":\"%s\"}", m[0] ? m : "New password refused");
                            send_json_ex(cfd, 400, "Bad Request", NULL, j);
                        } else {
                            send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"Could not change the password\"}");
                        }
                    }
                }
            } else if (strcmp(path, "/api/admin/t2_decoder") == 0 && (strcmp(method, "GET") == 0 || strcmp(method, "POST") == 0)) {
                int is_post = (strcmp(method, "POST") == 0), want = -1;
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FORBIDDEN", "Unauthorized /api/admin/t2_decoder");
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else if (access(t2fpga_bin(), X_OK) != 0) {
                    send_json_ex(cfd, 404, "Not Found", NULL, "{\"ok\":false,\"error\":\"This image has no dvbt_t2fpga\"}");
                } else if (is_post && json_get_bool(body, "enabled", &want) != 0) {
                    send_json_ex(cfd, 400, "Bad Request", NULL, "{\"ok\":false,\"error\":\"Specify enabled: true|false\"}");
                } else {
                    char m[256], j[512];
                    int rc = is_post ? t2fpga_run(want ? "on" : "off", m, sizeof(m)) : 0;
                    if (rc == 2) {
                        send_json_ex(cfd, 409, "Conflict", NULL, "{\"ok\":false,\"error\":\"This image has no FPGA file with the DVB-T2 decoder for this board\"}");
                    } else if (rc != 0 || build_t2fpga_json(j, sizeof(j)) != 0) {
                        send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"Could not read or save the setting\"}");
                    } else {
                        if (is_post)
                            dvbt_access_log(client_ip, req_user, "admin", "T2_DECODER",
                                            want ? "DVB-T2 decoder in the FPGA from the next start" : "Maia SDR in the FPGA from the next start");
                        send_json(cfd, j);
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/admin/sdr_mode") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FORBIDDEN", "Unauthorized GET /api/admin/sdr_mode");
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    char j[512];
                    build_sdr_mode_json(&g_tx, j, sizeof(j));
                    send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/admin/sdr_mode") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FORBIDDEN", "Unauthorized POST /api/admin/sdr_mode");
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    int want_armed = -1;
                    char act[24] = "";
                    if (json_get_bool(body, "armed", &want_armed) != 0) {
                        if (json_get_str(body, "action", act, sizeof(act)) == 0) {
                            if (strcmp(act, "arm") == 0) want_armed = 1;
                            else if (strcmp(act, "disarm") == 0) want_armed = 0;
                        }
                    }
                    if (want_armed != 0 && want_armed != 1) {
                        send_json_ex(cfd, 400, "Bad Request", NULL, "{\"ok\":false,\"error\":\"Specify armed: true|false\"}");
                    } else if (want_armed == 0) {
                        sdr_disarm_for_external(&g_tx);
                        dvbt_access_log(client_ip, req_user, "admin", "SDR_DISARM",
                                        "Disarmed DVB-T RX+TX daemons and set FPGA RX/TX cores to raw IQ bypass (0x43C30000=0, 0x43C40000=0)");
                        char j[512];
                        build_sdr_mode_json(&g_tx, j, sizeof(j));
                        send_json(cfd, j);
                    } else if (sdr_arm_dvbt(&g_tx, 0) != 0) {
                        send_json_ex(cfd, 409, "Conflict", NULL, "{\"ok\":false,\"error\":\"The radio is in use by the AllStar node as its FM radio. Choose DVB-T on the AllStar node page first.\"}");
                    } else {
                        dvbt_access_log(client_ip, req_user, "admin", "SDR_ARM",
                                        "Re-armed DVB-T TX & restarted DVB-T RX daemon (6.857143 MSPS full-duplex restored)");
                        char j[512];
                        build_sdr_mode_json(&g_tx, j, sizeof(j));
                        send_json(cfd, j);
                    }
                }
            } else if (is_maia_path(path)) {
                if (!dvbt_role_can_maia(req_role)) {
                    char dt[96]; snprintf(dt, sizeof(dt), "Blocked Maia SDR access %s %s", method, path);
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "MAIA_BLOCKED", dt);
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Maia SDR Viewer or Admin role required\"}");
                } else if (!dvbt_role_is_admin(req_role) && strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
                    char dt[96]; snprintf(dt, sizeof(dt), "Blocked read-only Maia write %s %s", method, path);
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "MAIA_BLOCKED", dt);
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Maia SDR access is read-only for your role\"}");
                } else if (launch_maia_proxy(cfd, &g_tx, method, raw_path, req, hdr_end, body, body_len)) {
                    continue; // cfd now owned by proxy thread
                } else {
                    send_json_ex(cfd, 502, "Bad Gateway", NULL, "{\"ok\":false,\"error\":\"Maia SDR proxy busy or offline\"}");
                }
            } else if (strncmp(path, "/rx/", 4) == 0 || strcmp(path, "/rx") == 0) {
                if (launch_rx_proxy(cfd, &g_tx, method, raw_path, req, hdr_end, body, body_len, client_ip)) {
                    continue; // cfd now owned by rx_proxy_thread
                }
                send_json_ex(cfd, 502, "Bad Gateway", NULL, "{\"ok\":false,\"error\":\"RX proxy busy or offline\"}");
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/ws/asl") == 0) {
                if (asl_ws_open(cfd, req, client_ip, req_user, req_role)) continue;   // its thread owns cfd now
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/ws/tx") == 0) {
                if (req_role < DVBT_ROLE_OPERATOR) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required to transmit\"}");
                } else {
                    pthread_mutex_lock(&g_tx.lock);
                    int ws_disarmed = g_tx.sdr_disarmed;
                    int ws_busy = (g_tx.ws_active >= 2);
                    if (!ws_disarmed && !ws_busy) {
                        g_tx.last_ctrl_hb_ts = now_sec();
                        g_tx.ctrl_hb_required = 1;
                        g_tx.safety_tripped = 0;
                        if (!g_tx.on_air) g_tx.tot_hold_t0 = 0.0;
                    }
                    pthread_mutex_unlock(&g_tx.lock);
                    if (ws_disarmed) {
                        send_json_ex(cfd, 409, "Conflict", NULL, "{\"ok\":false,\"error\":\"DVB-T services are disarmed (External SDR mode). Re-arm in the Admin panel first.\"}");
                    } else if (ws_busy) {
                        send_json_ex(cfd, 503, "Service Unavailable", NULL, "{\"ok\":false,\"error\":\"TX WebSocket already in use\"}");
                    } else if (try_handle_ws_upgrade(cfd, req, &g_tx)) {
                        dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "WS_TX_OPEN", "Browser webcam stream started");
                        continue; // cfd now owned by ws_tx_ingest_thread
                    } else {
                        const char* r400 = "HTTP/1.1 400 Bad Request\r\n" DVBT_SEC_HDRS "Content-Length: 11\r\nConnection: close\r\n\r\nBad Upgrade";
                        send_all(cfd, r400, strlen(r400));
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/presets") == 0) {
                char* pj = (char*)malloc(16384);
                if (!pj) {
                    send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"oom\"}");
                } else {
                    pthread_mutex_lock(&g_tx.lock);
                    (void)presets_build_json_locked(pj, 16384);
                    pthread_mutex_unlock(&g_tx.lock);
                    send_json(cfd, pj);
                    free(pj);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/presets") == 0) {
                if (!dvbt_role_can_tx(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required to edit presets\"}");
                } else {
                    char* pj = (char*)malloc(16384);
                    if (!pj) {
                        send_json_ex(cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"oom\"}");
                    } else {
                        int got_rx = 0, got_tx = 0;
                        DvbtPreset tmp_rx[DVBT_MAX_PRESETS], tmp_tx[DVBT_MAX_PRESETS];
                        int cnt_rx = 0, cnt_tx = 0;
                        got_rx = presets_parse_array(body, "rx", tmp_rx, &cnt_rx);
                        got_tx = presets_parse_array(body, "tx", tmp_tx, &cnt_tx);
                        pthread_mutex_lock(&g_tx.lock);
                        if (got_rx) {
                            memcpy(g_rx_presets, tmp_rx, (size_t)cnt_rx * sizeof(DvbtPreset));
                            g_rx_preset_cnt = cnt_rx;
                        }
                        if (got_tx) {
                            memcpy(g_tx_presets, tmp_tx, (size_t)cnt_tx * sizeof(DvbtPreset));
                            g_tx_preset_cnt = cnt_tx;
                        }
                        if (got_rx || got_tx) presets_save_locked();
                        (void)presets_build_json_locked(pj, 16384);
                        pthread_mutex_unlock(&g_tx.lock);
                        send_json(cfd, pj);
                        free(pj);
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/admin/tx_rf") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    char j[1024];
                    DvbtKeyAssessment ka;
                    pthread_mutex_lock(&g_tx.lock);
                    dvbt_stream_key_assess(g_tx.rtmp_key, g_tx.callsign, &ka);
                    snprintf(j, sizeof(j),
                             "{\"ok\":true,\"atten_db\":%.1f,\"iq_gain_db\":%.1f,"
                             "\"rtmp_key\":\"%s\",\"rtmp_key_weak\":%s,\"rtmp_key_code\":\"%s\","
                             "\"rtmp_key_reason\":\"%s\",\"rtmp_key_generated\":%s,"
                             "\"deadman_sec\":%d,\"max_tx_sec\":%d,\"ptt_supported\":%s,\"ptt\":%s,\"ptt_lead_ms\":%d}",
                             g_tx.atten_db, g_tx.iq_gain_db,
                             g_tx.rtmp_key, ka.weak ? "true" : "false", ka.code, ka.reason,
                             g_tx.rtmp_key_generated ? "true" : "false",
                             g_tx.deadman_sec, g_tx.max_tx_sec,
                             g_ptt_reg ? "true" : "false", g_ptt_use ? "true" : "false", g_ptt_lead_ms);
                    pthread_mutex_unlock(&g_tx.lock);
                    send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/admin/tx_rf") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FORBIDDEN", "Non-admin attempted /api/admin/tx_rf");
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    double att = g_tx.atten_db, iqg = g_tx.iq_gain_db;
                    double dm_d = (double)g_tx.deadman_sec, tot_d = (double)g_tx.max_tx_sec;
                    int gen_rk = 0, force_weak = 0;
                    char rk_in[48] = "", rk_clean[48] = "";
                    int got_att = (json_get_double(body, "atten_db", &att) == 0);
                    int got_iqg = (json_get_double(body, "iq_gain_db", &iqg) == 0);
                    int got_gen = (json_get_bool(body, "rtmp_key_generate", &gen_rk) == 0 && gen_rk);
                    (void)json_get_bool(body, "force_weak", &force_weak);
                    int got_rk  = (!got_gen && json_get_str(body, "rtmp_key", rk_in, sizeof(rk_in)) == 0);
                    int got_dm  = (json_get_double(body, "deadman_sec", &dm_d) == 0);
                    int got_tot = (json_get_double(body, "max_tx_sec", &tot_d) == 0);
                    int ptt_i = g_ptt_use;
                    double lead_d = (double)g_ptt_lead_ms;
                    int got_ptt = (json_get_bool(body, "ptt", &ptt_i) == 0);
                    int got_lead = (json_get_double(body, "ptt_lead_ms", &lead_d) == 0);
                    const char* ptt_err = (got_lead && !(lead_d >= 10.0 && lead_d <= 1000.0)) ? "ptt_lead_ms must be 10 to 1000" :
                                          (got_ptt && ptt_i && !g_ptt_reg) ? "This board or its FPGA bitstream has no amplifier keying output" : NULL;
                    pthread_mutex_lock(&g_tx.lock);
                    int ptt_busy = (got_ptt || got_lead) && (g_tx.on_air || g_tx.keying);
                    pthread_mutex_unlock(&g_tx.lock);
                    if (!ptt_err && ptt_busy) ptt_err = "Stop the transmission before changing the amplifier keying";
                    if (ptt_err) {
                        char errj[160];
                        snprintf(errj, sizeof(errj), "{\"ok\":false,\"error\":\"%s\"}", ptt_err);
                        send_json_ex(cfd, ptt_busy ? 409 : 400, ptt_busy ? "Conflict" : "Bad Request", NULL, errj);
                        close(cfd);
                        continue;
                    }
                    if (got_rk) {
                        sanitize_rtmp_key(rk_in, rk_clean, sizeof(rk_clean));
                        if (!rk_clean[0]) {
                            send_json_ex(cfd, 400, "Bad Request", NULL,
                                         "{\"ok\":false,\"error\":\"Stream key must use letters, digits, _ or -\"}");
                            close(cfd);
                            continue;
                        }
                        DvbtKeyAssessment cand_ka;
                        pthread_mutex_lock(&g_tx.lock);
                        int is_weak = dvbt_stream_key_assess(rk_clean, g_tx.callsign, &cand_ka);
                        pthread_mutex_unlock(&g_tx.lock);
                        if (is_weak && !force_weak) {
                            char errj[640];
                            snprintf(errj, sizeof(errj),
                                     "{\"ok\":false,\"weak_key\":true,\"rtmp_key_weak\":true,"
                                     "\"rtmp_key_code\":\"%s\",\"rtmp_key_reason\":\"%s\",\"error\":\"%s\"}",
                                     cand_ka.code, cand_ka.reason, cand_ka.reason);
                            dvbt_access_log(client_ip, req_user, "admin", "TX_RTMP_KEY_WEAK", cand_ka.reason);
                            send_json_ex(cfd, 400, "Bad Request", NULL, errj);
                            close(cfd);
                            continue;
                        }
                    }
                    if (att > 0.0) att = -att;
                    if (att < -89.0) att = -89.0;
                    if (iqg < -12.0) iqg = -12.0;
                    if (iqg > 20.0)  iqg = 20.0;
                    int dm_i = (int)(dm_d + 0.5);
                    if (dm_i != 0 && dm_i < 5) dm_i = 5;
                    if (dm_i > 180) dm_i = 180;
                    int tot_i = (int)(tot_d + 0.5);
                    if (tot_i != 0 && tot_i < 10) tot_i = 10;
                    if (tot_i > 3600) tot_i = 3600;
                    DvbtKeyAssessment ka;
                    pthread_mutex_lock(&g_tx.lock);
                    if (got_att) g_tx.atten_db = att;
                    if (got_iqg) {
                        g_tx.iq_gain_db = g_tx.iq_gain_saved = iqg;
                        g_tx.tx_gain_q12 = iq_gain_db_to_q12(iqg); fm_att_from_gain(iqg);
                        if (!g_tx.sdr_disarmed && g_tx.fpga && g_tx.fpga->regs) g_tx.fpga->regs[TX_REG_TX_GAIN] = g_tx.tx_gain_q12;
                    }
                    if (got_gen) {
                        dvbt_stream_key_generate(g_tx.rtmp_key, sizeof(g_tx.rtmp_key));
                        g_tx.rtmp_key_generated = 1;
                    } else if (got_rk) {
                        snprintf(g_tx.rtmp_key, sizeof(g_tx.rtmp_key), "%s", rk_clean);
                        g_tx.rtmp_key_generated = 0;
                    }
                    if (got_dm) g_tx.deadman_sec = dm_i;
                    if (got_tot) g_tx.max_tx_sec = tot_i;
                    if (got_ptt) g_ptt_use = ptt_i ? 1 : 0;
                    if (got_lead) g_ptt_lead_ms = (int)(lead_d + 0.5);
                    int live = g_tx.on_air && !g_tx.inhibit && !g_tx.sdr_disarmed;
                    tx_rf_prefs_save(&g_tx);
                    dvbt_stream_key_assess(g_tx.rtmp_key, g_tx.callsign, &ka);
                    char j[1024];
                    snprintf(j, sizeof(j),
                             "{\"ok\":true,\"atten_db\":%.1f,\"iq_gain_db\":%.1f,"
                             "\"rtmp_key\":\"%s\",\"rtmp_key_weak\":%s,\"rtmp_key_code\":\"%s\","
                             "\"rtmp_key_reason\":\"%s\",\"rtmp_key_generated\":%s,"
                             "\"deadman_sec\":%d,\"max_tx_sec\":%d,\"ptt_supported\":%s,\"ptt\":%s,\"ptt_lead_ms\":%d}",
                             g_tx.atten_db, g_tx.iq_gain_db,
                             g_tx.rtmp_key, ka.weak ? "true" : "false", ka.code, ka.reason,
                             g_tx.rtmp_key_generated ? "true" : "false",
                             g_tx.deadman_sec, g_tx.max_tx_sec,
                             g_ptt_reg ? "true" : "false", g_ptt_use ? "true" : "false", g_ptt_lead_ms);
                    pthread_mutex_unlock(&g_tx.lock);
                    if ((got_att || (got_iqg && g_tx_fm_live)) && live) rf_tx_set_atten(g_tx.atten_db);
                    if (got_gen) {
                        dvbt_access_log(client_ip, req_user, "admin", "TX_RTMP_KEY_GEN", "Generated new random OBS RTMP stream key");
                    } else if (got_rk) {
                        dvbt_access_log(client_ip, req_user, "admin", ka.weak ? "TX_RTMP_KEY_WEAK" : "TX_RTMP_KEY",
                                        ka.weak ? "Admin saved weak OBS RTMP stream key (override)" : "Updated OBS RTMP stream key");
                    }
                    if (got_ptt || got_lead) {
                        char dt[96];
                        snprintf(dt, sizeof(dt), "Amplifier keying %s, %d ms before the RF", g_ptt_use ? "on" : "off", g_ptt_lead_ms);
                        dvbt_access_log(client_ip, req_user, "admin", "TX_PTT", dt);
                    }
                    if (got_dm || got_tot) {
                        char dt[128];
                        snprintf(dt, sizeof(dt), "Updated TX safety timers: deadman=%ds, max_tx=%ds", g_tx.deadman_sec, g_tx.max_tx_sec);
                        dvbt_access_log(client_ip, req_user, "admin", "TX_SAFETY_POLICY", dt);
                    }
                    send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/tx/heartbeat") == 0) {
                if (!dvbt_role_can_tx(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
                } else {
                    char j[256];
                    pthread_mutex_lock(&g_tx.lock);
                    double now_t = now_sec();
                    g_tx.last_ctrl_hb_ts = now_t;
                    int eff_dm = tx_eff_deadman_sec_locked(&g_tx);
                    double tot_rem = tx_tot_rem_locked(&g_tx, now_t);
                    snprintf(j, sizeof(j),
                             "{\"ok\":true,\"on_air\":%s,\"deadman_sec\":%d,\"max_tx_sec\":%d,\"tot_rem_s\":%.1f,\"op_mode\":\"%s\"}",
                             g_tx.on_air ? "true" : "false", eff_dm, tx_eff_tot_sec_locked(&g_tx), tot_rem,
                             g_tx.netmode ? "net" : "repeater");
                    pthread_mutex_unlock(&g_tx.lock);
                    send_json(cfd, j);
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/mux/status") == 0) {
                static char mj[16384];
                int n = snprintf(mj, sizeof(mj), "{\"ok\":true,\"mux\":");
                n += mux_status_json(&g_mux, mj + n, sizeof(mj) - (size_t)n - 2);
                snprintf(mj + n, sizeof(mj) - (size_t)n, "}");
                send_json(cfd, mj);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/mux/config") == 0) {
                char mj[8192];
                mux_config_json(&g_mux, mj, sizeof(mj));
                send_json(cfd, mj);
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/mux/config") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    int was = g_mux.enabled;
                    mux_config_apply(&g_mux, body);
                    mux_config_save(&g_mux);
                    pthread_mutex_lock(&g_tx.lock);
                    if (g_tx.on_air && was != g_mux.enabled) g_tx.restart_req = 1;   // re-key in the new mode
                    pthread_mutex_unlock(&g_tx.lock);
                    char mj[8192];
                    mux_config_json(&g_mux, mj, sizeof(mj));
                    send_json(cfd, mj);
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/repeater/config") == 0) {
                char rj[2048];
                repeater_config_json(&g_mux, rj, sizeof(rj));
                send_json(cfd, rj);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/repeater/status") == 0) {
                char rj[3072];
                repeater_status_json(&g_tx, &g_mux, rj, sizeof(rj));
                send_json(cfd, rj);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/stream.ts") == 0) {
                // the transmitted TS (all services), for a PC; flows only while on the air
                if (tap_handle_stream(cfd, raw_path)) continue;            // cfd now owned by the tap thread
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/repeater/feeds") == 0) {
                char fj[4096];
                feed_status_json(fj, sizeof(fj), NULL, 0);
                send_json(cfd, fj);
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/repeater/feeds") == 0) {
                if (!dvbt_role_can_tx(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
                } else {
                    char fkey[65], ferr[128] = "", fwhat[200] = "";
                    int fslot = 0;
                    int frc = feed_config_post(body, fkey, &fslot, ferr, sizeof(ferr), fwhat, sizeof(fwhat));
                    if (frc != 0) {
                        char ej[200];
                        snprintf(ej, sizeof(ej), "{\"ok\":false,\"error\":\"%s\"}", ferr);
                        send_json_ex(cfd, frc, frc == 400 ? "Bad Request" : frc == 404 ? "Not Found" :
                                               frc == 409 ? "Conflict" : "Internal Server Error", NULL, ej);
                    } else {
                        dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "FEED_CONFIG", fwhat);
                        char fj[4096];
                        feed_status_json(fj, sizeof(fj), fkey[0] ? fkey : NULL, fslot);
                        send_json(cfd, fj);
                        memset(fj, 0, sizeof(fj));
                    }
                    memset(fkey, 0, sizeof(fkey));
                }
            } else if (strcmp(method, "POST") == 0 && (strcmp(path, "/api/repeater/config") == 0 ||
                                                       strcmp(path, "/api/repeater/default_audio") == 0)) {
                if (!dvbt_role_can_tx(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
                } else {
                    int is_da = strcmp(path, "/api/repeater/default_audio") == 0;
                    int bad = 0;
                    if (is_da) {
                        int pid = json_get_pid(body, "pid");          // {"pid": 1605 | "0x645" | 0}
                        if (pid < 0) bad = 1;
                        else {
                            pthread_mutex_lock(&g_mux.lock);
                            g_mux.default_audio_pid = (uint16_t)pid;
                            pthread_mutex_unlock(&g_mux.lock);
                        }
                    } else {
                        repeater_config_apply(&g_mux, body);
                    }
                    if (bad) {
                        send_json_ex(cfd, 400, "Bad Request", NULL,
                                     "{\"ok\":false,\"error\":\"pid must be 0 (automatic) or an output PID 0x20..0x1FFE\"}");
                    } else {
                        mux_config_save(&g_mux);
                        char dt[160], nm[33];
                        pthread_mutex_lock(&g_mux.lock);
                        snprintf(nm, sizeof(nm), "%s", g_mux.src[0].name);
                        snprintf(dt, sizeof(dt), "Repeater settings: service \"%s\", aux %s :%d test card %s, default audio PID 0x%x",
                                 nm, g_mux.aux.enabled ? "on" : "off", g_mux.aux.port, g_mux.aux.testcard ? "on" : "off",
                                 g_mux.default_audio_pid);
                        pthread_mutex_unlock(&g_mux.lock);
                        dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), is_da ? "REPEATER_AUDIO" : "REPEATER_CONFIG", dt);
                        char rj[2048];
                        repeater_config_json(&g_mux, rj, sizeof(rj));
                        send_json(cfd, rj);
                    }
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/repeater/mode") == 0) {
                if (!dvbt_role_can_tx(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
                } else {
                    char mode[16] = "";
                    (void)json_get_str(body, "mode", mode, sizeof(mode));
                    int want_net = strcmp(mode, "net") == 0 || strcmp(mode, "netmode") == 0;
                    int want_rep = strcmp(mode, "repeater") == 0;
                    int code = 200;
                    const char* err = NULL;
                    char ev[24] = "", dt[160] = "";
                    pthread_mutex_lock(&g_tx.lock);
                    if (!want_net && !want_rep) {
                        code = 400; err = "mode must be \"net\" or \"repeater\"";
                    } else if (want_net) {
                        int armed = g_tx.want_run && g_tx.auto_key && !g_tx.inhibit && !g_tx.sdr_disarmed &&
                                    strcmp(g_tx.source, "file") != 0;
                        double fq = g_tx.freq_mhz;
                        if (!armed || fq < 70.0 || fq > 6000.0) {
                            code = 409; err = "Start the repeater first (TX armed in auto-key on the network input, not inhibited)";
                        } else {
                            double now = now_sec();
                            int renew = g_tx.netmode;
                            if (!renew) {
                                g_tx.netmode = 1;
                                g_tx.stop_hold_t = 0.0;
                                g_tx.netmode_t0 = now;
                            }
                            g_tx.tot_ref_t = now;                  // the TOT counts from the last netmode call
                            g_tx.netmode_last_call = now;          // every netmode call restarts the 1 h 10 min
                            g_tx.netmode_until = now + NETMODE_HOLD_SEC;
                            g_tx.last_ctrl_hb_ts = now;            // and counts as a heartbeat
                            snprintf(g_tx.netmode_by, sizeof(g_tx.netmode_by), "%s", req_user);
                            g_tx.netmode_end[0] = '\0';
                            snprintf(ev, sizeof(ev), "%s", renew ? "NETMODE_RENEW" : "NETMODE_ON");
                            snprintf(dt, sizeof(dt), "Netmode %s: TX on until %d min after the last netmode call; deadman/TOT >= %d s",
                                     renew ? "renewed" : "entered", NETMODE_HOLD_SEC / 60, NETMODE_SAFETY_SEC);
                        }
                    } else if (g_tx.netmode) {
                        netmode_leave_locked(&g_tx, "api");
                        snprintf(ev, sizeof(ev), "NETMODE_OFF");
                        snprintf(dt, sizeof(dt), "Back to repeater mode (TX keyed only while the receiver has a signal)");
                    }
                    pthread_mutex_unlock(&g_tx.lock);
                    if (err) {
                        char ej[256];
                        snprintf(ej, sizeof(ej), "{\"ok\":false,\"error\":\"%s\"}", err);
                        send_json_ex(cfd, code, code == 400 ? "Bad Request" : "Conflict", NULL, ej);
                    } else {
                        if (ev[0]) {
                            dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), ev, dt);
                            fprintf(stderr, "[tx] %s\n", dt);
                        }
                        char rj[3072];
                        repeater_status_json(&g_tx, &g_mux, rj, sizeof(rj));
                        send_json(cfd, rj);
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/perf") == 0) {
                perf_handle_get(cfd, raw_path);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/perf/stream") == 0) {
                if (perf_handle_stream(cfd, raw_path)) continue;  // cfd now owned by the perf stream thread
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/tx/status") == 0) {
                char j[7168];
                build_tx_status_json_ex(&g_tx, j, sizeof(j));
                send_json(cfd, j);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/tx/modes") == 0) {
                char j[7168];
                tx_modes_json(&g_tx, raw_path, j, sizeof(j));
                send_json(cfd, j);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/tx/capabilities") == 0) {
                char j[2048];
                tx_caps_json(&g_tx, j, sizeof(j));
                send_json(cfd, j);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/tx/cards") == 0) {
                char a[4096], j[4200];                      // the test cards on the SD card, with their codec
                aux_cards_json("/boot/dvbt", a, sizeof(a));
                snprintf(j, sizeof(j), "{\"ok\":true,\"cards\":%s}", a);
                send_json(cfd, j);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/tx/standard") == 0) {
                char j[2048];
                tx_standard_json(&g_tx, j, sizeof(j));
                send_json(cfd, j);
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/tx/standard") == 0) {
                if (req_role < DVBT_ROLE_OPERATOR) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
                } else {
                    char j[2048];
                    int chg = 0, rc = tx_standard_post(&g_tx, body, j, sizeof(j), &chg);
                    if (chg) {
                        char dt[64];
                        if (g_tx_standard == 2) snprintf(dt, sizeof(dt), "FM ATV (%s, %.3g MHz)", g_fm.pal ? "PAL" : "NTSC", g_fm.dev_mhz);
                        else if (g_tx_standard == 3) snprintf(dt, sizeof(dt), "AM ATV (%s, %s)", g_am.pal ? "PAL" : "NTSC", g_am.dsb ? "DSB" : "VSB");
                        else snprintf(dt, sizeof(dt), "%s (T2 mode %s %s)", g_tx_standard == 1 ? "DVB-T2" : "DVB-T",
                                 t2_mod_str(g_t2_mod), t2_cod_str(g_t2_cod));
                        dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), "TX_STANDARD", dt);
                    }
                    send_json_ex(cfd, rc, rc == 200 ? "OK" : rc == 400 ? "Bad Request" : "Conflict", NULL, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/cam/claim") == 0) {
                char cid[48] = "";
                if (json_get_str(body, "id", cid, sizeof(cid)) == 0 && cid[0]) {
                    char clean[48] = "";
                    size_t j = 0;
                    for (size_t i = 0; cid[i] && j + 1 < sizeof(clean); ++i) {
                        unsigned char c = (unsigned char)cid[i];
                        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '-') {
                            clean[j++] = (char)c;
                        }
                    }
                    clean[j] = '\0';
                    if (clean[0]) {
                        pthread_mutex_lock(&g_tx.lock);
                        snprintf(g_tx.cam_claim_id, sizeof(g_tx.cam_claim_id), "%s", clean);
                        pthread_mutex_unlock(&g_tx.lock);
                    }
                }
                char j[128];
                pthread_mutex_lock(&g_tx.lock);
                snprintf(j, sizeof(j), "{\"ok\":true,\"cam_claim_id\":\"%s\"}", g_tx.cam_claim_id);
                pthread_mutex_unlock(&g_tx.lock);
                send_json(cfd, j);
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/tx/start") == 0) {
                pthread_mutex_lock(&g_tx.lock);
                int tx_disarmed = g_tx.sdr_disarmed;
                pthread_mutex_unlock(&g_tx.lock);
                if (req_role < DVBT_ROLE_OPERATOR) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required to transmit\"}");
                } else if (tx_disarmed) {
                    send_json_ex(cfd, 409, "Conflict", NULL, "{\"ok\":false,\"error\":\"DVB-T services are disarmed (External SDR mode). Re-arm DVB-T services in the Admin panel first.\"}");
                } else {
                    {
                        char mod_s[16] = "";
                        double mod_d = -1.0;
                        int has_mod_s = (json_get_str(body, "modulation", mod_s, sizeof(mod_s)) == 0 && mod_s[0]);
                        int has_mod_n = (json_get_double(body, "mod_code", &mod_d) == 0);
                        char std_s[16] = "";
                        int has_std_s = (json_get_str(body, "standard", std_s, sizeof(std_s)) == 0 && std_s[0]);
                        double req_bw = g_tx.bw_mhz;
                        (void)json_get_double(body, "bw_mhz", &req_bw);
                        int req_mod = -1;
                        pthread_mutex_lock(&g_tx.lock);
                        FmSet req_fm = g_fm;
                        AmSet req_am = g_am;
                        pthread_mutex_unlock(&g_tx.lock);
                        if (has_mod_s) {
                            req_mod = parse_mod_code(mod_s, -1);
                        } else if (has_mod_n) {
                            int m = (int)mod_d;
                            if (m >= DVBT_MOD_QPSK && m <= DVBT_MOD_64QAM) req_mod = m;
                        }
                        if ((has_mod_s || has_mod_n) && req_mod < 0) {
                            send_json_ex(cfd, 400, "Bad Request", NULL,
                                         "{\"ok\":false,\"error\":\"Unsupported modulation (use QPSK, 16QAM, or 64QAM).\"}");
                        } else if (has_std_s && tx_standard_parse(std_s) < 0) {
                            send_json_ex(cfd, 400, "Bad Request", NULL,
                                         BAD_STANDARD_ERR);
                        } else if (has_std_s && tx_standard_parse(std_s) == 1 && !tx_fpga_has_t2(g_tx.fpga)) {
                            send_json_ex(cfd, 409, "Conflict", NULL,
                                         "{\"ok\":false,\"code\":\"t2_unsupported\",\"t2_supported\":false,\"error\":\"This FPGA bitstream has no DVB-T2 transmit mode.\"}");
                        } else if (has_std_s && tx_standard_parse(std_s) == 2 && !tx_fpga_has_fm(g_tx.fpga)) {
                            send_json_ex(cfd, 409, "Conflict", NULL, FM_UNSUPPORTED_ERR);
                        } else if (has_std_s && tx_standard_parse(std_s) == 3 && !tx_fpga_has_am(g_tx.fpga)) {
                            send_json_ex(cfd, 409, "Conflict", NULL, AM_UNSUPPORTED_ERR);
                        } else if (am_set_parse(body, &req_am) != 0) {
                            send_json_ex(cfd, 400, "Bad Request", NULL, AM_MODE_ERR);
                        } else if (fm_set_parse(body, &req_fm) != 0) {
                            send_json_ex(cfd, 400, "Bad Request", NULL, FM_MODE_ERR);
                        } else if ((has_std_s ? tx_standard_parse(std_s) : g_tx_standard) == 1 && !t2_bw_live(normalize_bw_mhz(req_bw))) {
                            char ebw[320];
                            snprintf(ebw, sizeof(ebw), T2_BW_ERR_FMT, t2_bw_json());
                            send_json_ex(cfd, 409, "Conflict", NULL, ebw);
                        } else if (req_mod > DVBT_MOD_QPSK && !tx_fpga_has_v5(g_tx.fpga)) {
                            send_json_ex(cfd, 400, "Bad Request", NULL,
                                         "{\"ok\":false,\"error\":\"16-QAM and 64-QAM require FPGA v5 bitstream (current FPGA v4 supports QPSK).\"}");
                        } else {
                        pthread_mutex_lock(&g_tx.lock);
                        int bad_freq = 0;
                        const int inhibited = g_tx.inhibit;
                        if (!inhibited) {
                            double f = g_tx.freq_mhz, bw = g_tx.bw_mhz, att = g_tx.atten_db, iqg = g_tx.on_air ? g_tx.iq_gain_db : g_tx.iq_gain_saved, gi_d = (double)g_tx.gi_sel;
                            int vox = 0;
                            char src[128] = "", fec_s[16] = "", gi_s[16] = "", cs[32] = "";
                            (void)json_get_double(body, "freq_mhz", &f);
                            if (f < 70.0 || f > 6000.0) {
                                bad_freq = 1;
                            }
                            if (!bad_freq) {
                            (void)json_get_double(body, "bw_mhz", &bw);
                            (void)json_get_double(body, "atten_db", &att);
                            (void)json_get_double(body, "iq_gain_db", &iqg);
                            (void)json_get_bool(body, "auto_key", &vox);
                            (void)json_get_str(body, "source", src, sizeof(src));
                            (void)json_get_str(body, "fec_rate", fec_s, sizeof(fec_s));
                            (void)json_get_str(body, "gi_str", gi_s, sizeof(gi_s));
                            int has_gi_num = (json_get_double(body, "gi_sel", &gi_d) == 0);
                            (void)json_get_str(body, "callsign", cs, sizeof(cs));
                            {
                                double port_d = 0.0;
                                if (json_get_double(body, "rf_port", &port_d) == 0 &&
                                    (port_d == 1.0 || port_d == 2.0) && (int)port_d != g_tx_rf_port) {
                                    g_tx_rf_port = (int)port_d;
                                    tx_rf_prefs_save(&g_tx);
                                }
                            }
                            if (att > 0.0) att = -att;
                            if (att < -89.0) att = -89.0;
                            if (iqg < -12.0) iqg = -12.0;
                            if (iqg > 20.0)  iqg = 20.0;
                            // DVB-T2: "standard" ("dvbt" / "dvbt2"), "t2_modulation", "t2_rate", "t2_pp", "t2_frame_ms", "t2_ti".
                            // Values that are absent or not valid leave the setting as it is.
                            int fm_changed = !fm_set_same(&req_fm, &g_fm) || !am_set_same(&req_am, &g_am);
                            g_fm = req_fm;
                            g_am = req_am;
                            int prev_t2key = (g_tx_standard << 24) | (g_t2_mod << 1) | (g_t2_cod << 3) | (g_t2_pp << 6) | (g_t2_frame_ms << 9) | (g_t2_ti << 20);
                            {
                                char t2s_[16] = "";
                                double t2v;
                                if (has_std_s) g_tx_standard = tx_standard_parse(std_s);   // checked above
                                if (json_get_str(body, "t2_modulation", t2s_, sizeof(t2s_)) == 0 && t2_parse_mod(t2s_) >= 0) g_t2_mod = t2_parse_mod(t2s_);
                                if (json_get_str(body, "t2_rate", t2s_, sizeof(t2s_)) == 0 && t2_parse_cod(t2s_) >= 0) g_t2_cod = t2_parse_cod(t2s_);
                                if (json_get_double(body, "t2_pp", &t2v) == 0 && t2v >= 0.0 && t2v <= 7.0 && t2v != 6.0) g_t2_pp = (int)t2v;
                                if (json_get_double(body, "t2_frame_ms", &t2v) == 0 && t2v >= 10.0 && t2v <= 250.0) g_t2_frame_ms = (int)t2v;
                                if (json_get_double(body, "t2_ti", &t2v) == 0 && (t2v == 0.0 || t2v == 1.0)) g_t2_ti = (int)t2v;
                            }
                            int t2_changed = fm_changed || prev_t2key != ((g_tx_standard << 24) | (g_t2_mod << 1) | (g_t2_cod << 3) | (g_t2_pp << 6) | (g_t2_frame_ms << 9) | (g_t2_ti << 20));
                            double prev_bw = g_tx.bw_mhz;
                            int prev_fec   = g_tx.fec_code;
                            int prev_gi    = g_tx.gi_sel;
                            int prev_mod   = g_tx.mod_code;
                            int prev_file  = (strcmp(g_tx.source, "file") == 0);
                            double prev_f  = g_tx.freq_mhz;
                            int was_on_air = g_tx.on_air;
                            int rf_changed = (fabs(g_tx.atten_db - att) > 0.01 || fabs(g_tx.iq_gain_db - iqg) > 0.01 || fabs(g_tx.freq_mhz - f) > 0.0005);
                            g_tx.freq_mhz    = f;
                            g_tx.bw_mhz      = normalize_bw_mhz(bw);
                            if (req_mod >= 0) g_tx.mod_code = req_mod;
                            g_tx.atten_db    = att;
                            g_tx.iq_gain_db  = iqg;
                            // FM and AM ATV: more than the saved gain is for this transmission only, less is remembered
                            if (g_tx_standard < 2 || iqg < g_tx.iq_gain_saved) g_tx.iq_gain_saved = iqg;
                            g_tx.tx_gain_q12 = iq_gain_db_to_q12(iqg); fm_att_from_gain(iqg);
                            if (rf_changed || t2_changed || (g_tx_standard == 1 && !dvbt_bw_same(g_tx.bw_mhz, prev_bw))) tx_rf_prefs_save(&g_tx);
                            {
                                g_tx.auto_key = vox;
                                if (strncmp(src, "file:/boot/dvbt/test_", 21) == 0 && strstr(src, "..") == NULL) {
                                    int safe_path = 1;
                                    for (const char* p = src + 5; *p; ++p) {
                                        unsigned char c = (unsigned char)*p;
                                        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                              (c >= '0' && c <= '9') || c == '/' || c == '_' || c == '-' || c == '.')) {
                                            safe_path = 0; break;
                                        }
                                    }
                                    if (safe_path) {
                                        snprintf(g_tx.source, sizeof(g_tx.source), "file");
                                        snprintf(g_tx.ts_file, sizeof(g_tx.ts_file), "%.255s", src + 5);
                                        g_tx.auto_key = 0;
                                    }
                                } else if (strcmp(src, "udp") == 0 || strcmp(src, "tcp") == 0 || strcmp(src, "file") == 0) {
                                    snprintf(g_tx.source, sizeof(g_tx.source), "%s", src);
                                }
                            }
                            if (fec_s[0]) g_tx.fec_code = parse_fec_code(fec_s, g_tx.fec_code);
                            if (gi_s[0]) g_tx.gi_sel = parse_gi_sel(gi_s, g_tx.gi_sel);
                            else if (has_gi_num) g_tx.gi_sel = ((int)gi_d) & 3;
                            if (cs[0]) {
                                sanitize_callsign(cs, g_tx.active_tx_callsign, sizeof(g_tx.active_tx_callsign));
                            } else {
                                g_tx.active_tx_callsign[0] = '\0';
                            }
                            int new_file = (strcmp(g_tx.source, "file") == 0);
                            int same_pipe = was_on_air && !prev_file && !new_file &&
                                            dvbt_bw_same(g_tx.bw_mhz, prev_bw) &&
                                            (g_tx.fec_code == prev_fec) && (g_tx.gi_sel == prev_gi) &&
                                            (g_tx.mod_code == prev_mod) && !t2_changed &&
                                            // DVB-T2 signals the frequency (L1-post, and the NIT in mux mode): a new one needs a new key-up
                                            !(g_tx_standard == 1 && fabs(g_tx.freq_mhz - prev_f) > 0.0005) &&
                                            (tx_rf_port_active(g_tx.fpga) == g_tx_port_live);
                            g_tx.want_run = 1;
                            g_tx.stop_hold_t = 0.0;
                            g_tx.safety_tripped = 0;
                            if (!g_tx.on_air) g_tx.tot_hold_t0 = 0.0;
                            g_tx.last_ctrl_hb_ts = now_sec();
                            {
                                // Pre-key window for live sources (default 0 = off: RF waits for the first video; max 15 s)
                                double pk = 0.0;
                                (void)json_get_double(body, "prekey_s", &pk);
                                if (pk < 0.0) pk = 0.0;
                                if (pk > 15.0) pk = 15.0;
                                g_tx.prekey_until = (strcmp(g_tx.source, "file") != 0 && g_tx.auto_key && pk > 0.0)
                                                    ? now_sec() + pk : 0.0;
                                pthread_mutex_lock(&g_tx.ring.mtx);
                                g_tx.prekey_in0 = g_tx.ring.total_in_pkts;
                                pthread_mutex_unlock(&g_tx.ring.mtx);
                                fprintf(stderr, "[tx] start request at t=%.3f: source %s, auto_key %d, pre-key %.1f s\n",
                                        now_sec(), g_tx.source, g_tx.auto_key,
                                        g_tx.prekey_until > 0.0 ? pk : 0.0);
                            }
                            {
                                int req_hb = 1;
                                (void)json_get_bool(body, "require_heartbeat", &req_hb);
                                g_tx.ctrl_hb_required = req_hb ? 1 : 0;
                            }
                            if (same_pipe) {
                                // Seamless live TX LO frequency hop without tearing down FPGA/DMA or clearing ring!
                                if (fabs(g_tx.freq_mhz - prev_f) > 0.0005) g_tx.retune_req = 1;
                                if (rf_changed) {
                                    rf_tx_set_atten(g_tx.atten_db);
                                    if (g_tx.fpga && g_tx.fpga->regs) g_tx.fpga->regs[TX_REG_TX_GAIN] = g_tx.tx_gain_q12;
                                }
                            } else {
                                ts_ring_clear(&g_tx.ring);
                                g_tx.restart_req = 1;
                            }
                            }
                        } else {
                            snprintf(g_tx.status_msg, sizeof(g_tx.status_msg), "TX INHIBITED — click Clear INHIBIT first");
                        }
                        pthread_mutex_unlock(&g_tx.lock);
                        if (inhibited) {   // nothing was started: say so, and no TX_START in the access log
                            send_json_ex(cfd, 409, "Conflict", NULL,
                                         "{\"ok\":false,\"code\":\"inhibited\",\"inhibit\":true,\"error\":\"TX INHIBIT is on: the transmitter was not started. An admin must clear TX INHIBIT first.\"}");
                        } else if (bad_freq) {
                            send_json_ex(cfd, 400, "Bad Request", NULL,
                                         "{\"ok\":false,\"error\":\"Enter a valid TX frequency (70–6000 MHz) first.\"}");
                        } else {
                            char dt[128];
                            int lt2 = (g_tx_standard == 1);   // DVB-T2: its own constellation and LDPC rate
                            if (g_tx_standard == 2)
                                snprintf(dt, sizeof(dt), "TX start %.3f MHz FM ATV %s dev %.3g MHz sound %.3g MHz TX%d call=%s", g_tx.freq_mhz, g_fm.pal ? "PAL" : "NTSC",
                                         g_fm.dev_mhz, g_fm.sound_mhz, tx_rf_port_active(g_tx.fpga), g_tx.active_tx_callsign[0] ? g_tx.active_tx_callsign : g_tx.callsign);
                            else if (g_tx_standard == 3)
                                snprintf(dt, sizeof(dt), "TX start %.3f MHz AM ATV %s %s TX%d call=%s", g_tx.freq_mhz, g_am.pal ? "PAL" : "NTSC", g_am.dsb ? "DSB" : "VSB",
                                         tx_rf_port_active(g_tx.fpga), g_tx.active_tx_callsign[0] ? g_tx.active_tx_callsign : g_tx.callsign);
                            else snprintf(dt, sizeof(dt), "TX start %.3f MHz %.3g MHz %s%s %s GI %s TX%d call=%s",
                                     g_tx.freq_mhz, g_tx.bw_mhz, lt2 ? "DVB-T2 " : "",
                                     lt2 ? t2_mod_str(g_t2_mod) : mod_code_to_str(g_tx.mod_code),
                                     lt2 ? t2_cod_str(g_t2_cod) : fec_code_to_str(g_tx.fec_code), gi_sel_to_str(g_tx.gi_sel),
                                     tx_rf_port_active(g_tx.fpga),
                                     g_tx.active_tx_callsign[0] ? g_tx.active_tx_callsign : g_tx.callsign);
                            dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), "TX_START", dt);
                            dvbt_claim_auto_take(req_key, req_user, client_ip);   // holds the board while on the air
                            char j[7168]; build_tx_status_json(&g_tx, j, sizeof(j)); send_json(cfd, j);
                        }
                        }
                    }
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/tx/stop") == 0) {
                if (!dvbt_role_can_tx(req_role)) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
                } else {
                    pthread_mutex_lock(&g_tx.lock);
                    int was_disarmed = g_tx.sdr_disarmed;
                    if (!was_disarmed) {
                        // Mute immediately and return to Auto-Key Standby (only TX INHIBIT / SDR Disarm disarms auto-key!)
                        strcpy(g_tx.source, "udp");
                        g_tx.active_tx_callsign[0] = '\0';
                        g_tx.safety_tripped = 0;
                        if (!g_tx.on_air) g_tx.tot_hold_t0 = 0.0;
                        g_tx.ctrl_hb_required = 0;
                        netmode_leave_locked(&g_tx, "stop");       // a stop also ends netmode
                        iq_gain_restore_locked(&g_tx);
                        double idle_s = (g_tx.unkey_idle_ms > 0 ? g_tx.unkey_idle_ms : 2000) / 1000.0;
                        pthread_mutex_lock(&g_tx.ring.mtx);
                        int running = now_sec() - g_tx.ring.last_rx_time < idle_s;
                        int ended = g_tx.ring.src_eof;             // the publisher has gone already: nothing to wait for
                        pthread_mutex_unlock(&g_tx.ring.mtx);
                        // a second stop keeps the hold of the first; with nothing running there is nothing to hold
                        running = running || g_tx.on_air || g_tx.keying || g_tx.stop_hold_t > 0.0 || feed_key_recent(idle_s);
                        ts_ring_reset_vox(&g_tx.ring);
                        if (ended) {                               // kept, so that the hold ends at once
                            pthread_mutex_lock(&g_tx.ring.mtx);
                            g_tx.ring.src_eof = 1;
                            pthread_mutex_unlock(&g_tx.ring.mtx);
                        }
                        g_tx.prekey_until = 0.0;                   // the pre-key of the last start must not key after the hold
                        if (g_tx.inhibit) {
                            g_tx.want_run = 0;
                            g_tx.auto_key = 0;
                            g_tx.restart_req = 0;
                        } else {
                            g_tx.want_run = 1;
                            g_tx.auto_key = 1;
                            g_tx.restart_req = 1;
                            g_tx.stop_hold_t = running ? now_sec() : 0.0;   // not again for the input that is running
                        }
                    }
                    pthread_mutex_unlock(&g_tx.lock);
                    if (!was_disarmed) {
                        rf_tx_mute();
                        dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), "TX_STOP", "TX stopped and muted (standby armed)");
                        dvbt_claim_auto_tick(0);                                  // off the air: the automatic claim ends
                    }
                    char j[7168]; build_tx_status_json(&g_tx, j, sizeof(j)); send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/tx/iq_gain") == 0) {
                if (req_role < DVBT_ROLE_OPERATOR) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
                } else {
                    double iqg = g_tx.iq_gain_db;
                    if (json_get_double(body, "iq_gain_db", &iqg) == 0) {
                        if (iqg < -12.0) iqg = -12.0;
                        if (iqg > 20.0)  iqg = 20.0;
                        uint16_t q12 = iq_gain_db_to_q12(iqg);
                        pthread_mutex_lock(&g_tx.lock);
                        g_tx.iq_gain_db  = g_tx.iq_gain_saved = iqg;
                        g_tx.tx_gain_q12 = q12;
                        fm_att_from_gain(iqg);
                        if (g_tx_fm_live && g_tx.on_air && !g_tx.inhibit && !g_tx.sdr_disarmed) rf_tx_set_atten(g_tx.atten_db);
                        if (!g_tx.sdr_disarmed && g_tx.fpga && g_tx.fpga->regs) g_tx.fpga->regs[TX_REG_TX_GAIN] = q12;
                        tx_rf_prefs_save(&g_tx);
                        pthread_mutex_unlock(&g_tx.lock);
                    }
                    char j[7168]; build_tx_status_json_ex(&g_tx, j, sizeof(j)); send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/tx/atten") == 0) {
                if (req_role < DVBT_ROLE_OPERATOR) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
                } else {
                    double att = g_tx.atten_db;
                    if (json_get_double(body, "atten_db", &att) == 0) {
                        if (att > 0.0) att = -att;
                        if (att < -89.0) att = -89.0;
                        pthread_mutex_lock(&g_tx.lock);
                        g_tx.atten_db = att;
                        int live = g_tx.on_air && !g_tx.inhibit && !g_tx.sdr_disarmed;
                        tx_rf_prefs_save(&g_tx);
                        pthread_mutex_unlock(&g_tx.lock);
                        if (live) rf_tx_set_atten(att);
                    }
                    char j[7168]; build_tx_status_json_ex(&g_tx, j, sizeof(j)); send_json(cfd, j);
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/operator") == 0) {
                char j[512];
                build_operator_json(&g_tx, j, sizeof(j));
                send_json(cfd, j);
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/operator") == 0) {
                if (req_role < DVBT_ROLE_ADMIN) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    char nm[64] = "", cs[32] = "", loc[16] = "";
                    int skip = 0;
                    int has_nm = (json_get_str(body, "name", nm, sizeof(nm)) == 0);
                    int has_cs = (json_get_str(body, "callsign", cs, sizeof(cs)) == 0);
                    int has_loc = (json_get_str(body, "locator", loc, sizeof(loc)) == 0);
                    (void)json_get_bool(body, "skip", &skip);
                    pthread_mutex_lock(&g_tx.lock);
                    if (has_nm) sanitize_safe_text(nm, g_tx.op_name, sizeof(g_tx.op_name));
                    if (has_loc) sanitize_safe_text(loc, g_tx.op_locator, sizeof(g_tx.op_locator));
                    if (skip) {
                        g_tx.op_configured = 1;
                        if (!has_cs || !cs[0]) snprintf(g_tx.callsign, sizeof(g_tx.callsign), "SWL");
                    } else if (has_cs && cs[0]) {
                        sanitize_callsign(cs, g_tx.callsign, sizeof(g_tx.callsign));
                        g_tx.op_configured = 1;
                    }
                    save_operator_profile(&g_tx);
                    if (g_tx.op_configured && g_tx.callsign[0] && strcmp(g_tx.callsign, "SWL") != 0) {
                        save_callsign(g_tx.callsign);
                    }
                    pthread_mutex_unlock(&g_tx.lock);
                    char j[512];
                    build_operator_json(&g_tx, j, sizeof(j));
                    send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/tx/callsign") == 0) {
                if (req_role < DVBT_ROLE_ADMIN) {
                    send_json_ex(cfd, 403, "Forbidden", NULL,
                                 "{\"ok\":false,\"error\":\"Admin role required\"}");
                } else {
                    char cs[32] = "";
                    if (json_get_str(body, "callsign", cs, sizeof(cs)) == 0 && cs[0]) {
                        char clean_cs[32];
                        sanitize_callsign(cs, clean_cs, sizeof(clean_cs));
                        pthread_mutex_lock(&g_tx.lock);
                        snprintf(g_tx.callsign, sizeof(g_tx.callsign), "%.31s", clean_cs);
                        snprintf(g_tx.active_tx_callsign, sizeof(g_tx.active_tx_callsign), "%.31s", clean_cs);
                        g_tx.op_configured = 1;
                        save_operator_profile(&g_tx);
                        pthread_mutex_unlock(&g_tx.lock);
                        save_callsign(clean_cs);
                    }
                    char j[7168]; build_tx_status_json(&g_tx, j, sizeof(j)); send_json(cfd, j);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/tx/inhibit") == 0) {
                int inh = 1;
                (void)json_get_bool(body, "inhibit", &inh);
                pthread_mutex_lock(&g_tx.lock);
                int is_disarmed = g_tx.sdr_disarmed;
                pthread_mutex_unlock(&g_tx.lock);
                if (req_role < DVBT_ROLE_OPERATOR) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Operator or Admin role required\"}");
                } else if (!inh && req_role < DVBT_ROLE_ADMIN) {
                    send_json_ex(cfd, 403, "Forbidden", NULL, "{\"ok\":false,\"error\":\"Admin role required to clear TX INHIBIT maintenance lockout\"}");
                } else if (is_disarmed && !inh && !g_radio_fm) {
                    send_json_ex(cfd, 409, "Conflict", NULL, "{\"ok\":false,\"error\":\"DVB-T services are disarmed (External SDR mode). Re-arm DVB-T services in the Admin panel first.\"}");
                } else {
                    pthread_mutex_lock(&g_tx.lock);
                    g_tx.inhibit = inh ? 1 : 0;
                    g_tx.stop_hold_t = 0.0;
                    if (g_tx.inhibit) {
                        iq_gain_restore_locked(&g_tx);
                        g_tx.want_run = 0;
                        g_tx.auto_key = 0;
                        g_tx.restart_req = 0;
                        g_tx.active_tx_callsign[0] = '\0';
                        if (!g_tx.sdr_disarmed) {
                            snprintf(g_tx.status_msg, sizeof(g_tx.status_msg), "TX INHIBITED (muted)");
                        }
                    } else if (g_radio_fm) {
                        (void)unlink("/tmp/dvbt_tx_inhibit");
                    } else if (!g_tx.sdr_disarmed) {
                        (void)unlink("/tmp/dvbt_tx_inhibit");
                        strcpy(g_tx.source, "udp");
                        ts_ring_reset_vox(&g_tx.ring);
                        g_tx.want_run = 1;
                        g_tx.auto_key = 1;
                        g_tx.restart_req = 1;
                        snprintf(g_tx.status_msg, sizeof(g_tx.status_msg),
                                 "Standby (Armed) — waiting for RTMP :1935 / UDP :5000 / TCP :5000...");
                    }
                    int do_mute = (inh && !g_tx.sdr_disarmed) ? 1 : 0;
                    pthread_mutex_unlock(&g_tx.lock);
                    if (do_mute) rf_tx_mute();
                    dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), "TX_INHIBIT",
                                    inh ? "TX INHIBIT enabled" : "TX INHIBIT cleared");
                    char j[7168]; build_tx_status_json(&g_tx, j, sizeof(j)); send_json(cfd, j);
                }
            } else {
                const char* r = "HTTP/1.1 404 Not Found\r\n" DVBT_SEC_HDRS "Content-Length: 9\r\nConnection: close\r\n\r\nNot Found";
                send_all(cfd, r, strlen(r));
            }
        }
        close(cfd);
    }
    free(req);

    close(sfd);
    pthread_join(mod_tid, NULL);
    pthread_join(net_tid, NULL);
    pthread_join(rtmp_tid, NULL);
    pthread_join(ntp_tid, NULL);
    if (!g_radio_fm) rf_tx_mute();
    tx_fpga_close(&fpga);
    return 0;
}
