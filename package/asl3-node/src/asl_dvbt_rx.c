// asl_dvbt_rx: received DVB-T sound for the AllStarLink node, but only of stations that may go there.
//
//   dvbt_rx_daemon --(UDP: the sound, with the name the station sends; app/dvbt/src/dvbt_asl_rx.h)--> here
//        --(chan_usrp: UDP, 8 kHz PCM, only while the gate is open and somebody talks)--> app_rpt
//
// Every packet sent to chan_usrp keys the node and goes out to all linked nodes. So there is one place that
// sends (say), and it asks the gate (allowed) for every packet. The gate is closed unless
//   - the signal names a callsign: the first word of its service name, without a final -SDR or _SDR, and
//   - MODE is list and the callsign is in ALLOW, or MODE is api and a lease for that callsign has not run out.
// No name, no settings, an unreadable file or a lost signal: closed. Sound that arrives while it is closed is
// thrown away, not kept for later.
//
// Usage: asl_dvbt_rx [-i port] [-o port] [-c dir] [-s dir] [-u user]
//   -i  port dvbt_rx_daemon sends to (15648)      -o  port chan_usrp listens on (15646)    both on 127.0.0.1
//   -c  directory of the files asl_node writes, read five times a second:
//         dvbt_rx.conf    "MODE off|list|api" and "ALLOW <callsign> ..."
//         dvbt_rx.lease   "<callsign> <time it ends, in seconds since the board started>"
//   -s  directory for dvbt_rx.status, for asl_node json status      -u  run as this user
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <grp.h>
#include <math.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/log.h>
#include <libswresample/swresample.h>

#define HDR        72            // of a datagram from dvbt_rx_daemon
#define NAME       64
#define FRAME      160           // 20 ms at 8 kHz
#define TICK_NS    20000000LL
#define FIFO       (8000 * 8)    // 8 s: narrow channels bring the sound in bursts, seconds apart
#define WAIT_MIN   1600          // sound waits until there are 200 ms; doubled when it ran dry
#define WAIT_MAX   24000
#define LOUD       328.0         // -40 dB: somebody talks
#define AHEAD      5             // frames: key up 100 ms before the first word
#define HANG       50            // frames: key down after 1 s without sound, which also restarts the node's time-out
#define LOST_NS    3000000000LL

static int64_t now_ns(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int die(const char* what) {
    fprintf(stderr, "asl_dvbt_rx: %s: %s\n", what, strerror(errno));
    return 1;
}

// ---- the gate

static const char *conf_dir = "/run/asl3/etc", *stat_dir = "/run/asl3/run";
static enum { OFF, LIST, API } mode;
static char allow[600], lease_call[NAME];
static double lease_end;
static char station[NAME], call[NAME];           // what the signal says now; empty: it does not say

static void read_gate(void) {
    char path[256], line[600];
    mode = OFF; allow[0] = lease_call[0] = '\0'; lease_end = 0;
    snprintf(path, sizeof(path), "%s/dvbt_rx.conf", conf_dir);
    FILE* f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        if (!strcmp(line, "MODE list")) mode = LIST;
        else if (!strcmp(line, "MODE api")) mode = API;
        else if (!strncmp(line, "ALLOW ", 6)) snprintf(allow, sizeof(allow), "%s", line + 6);
    }
    fclose(f);
    snprintf(path, sizeof(path), "%s/dvbt_rx.lease", conf_dir);
    if (mode != API || !(f = fopen(path, "r"))) return;
    if (fscanf(f, "%63s %lf", lease_call, &lease_end) != 2) lease_call[0] = '\0';
    fclose(f);
}

static int lease_left(void) {
    double left = lease_end - now_ns(CLOCK_BOOTTIME) / 1e9;
    return left > 0 ? (int)ceil(left) : 0;
}

static int allowed(void) {
    if (!call[0]) return 0;
    if (mode == API) return !strcasecmp(call, lease_call) && lease_left() > 0;
    if (mode != LIST) return 0;
    size_t n = strlen(call);
    for (const char* p = allow; *p;) {
        size_t w = strcspn(p, " ");
        if (w == n && !strncasecmp(p, call, n)) return 1;
        p += w;
        p += strspn(p, " ");
    }
    return 0;
}

// "AD7NP LibreSDR-3A7F", "AD7NP_SDR", "ad7np-sdr": AD7NP. Something that is no callsign gives nothing.
static void set_station(const char* name) {
    snprintf(station, sizeof(station), "%s", name);
    size_t n = strcspn(name, " ");
    int digit = 0, letter = 0;
    call[0] = '\0';
    if (n > 4 && (name[n - 4] == '-' || name[n - 4] == '_') && !strncasecmp(name + n - 3, "SDR", 3)) n -= 4;
    if (n < 3 || n > 15) return;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '/' && c != '-') return;
        digit |= !!isdigit(c); letter |= !!isalpha(c);
    }
    if (!digit || !letter) return;
    for (size_t i = 0; i < n; i++) call[i] = (char)toupper((unsigned char)name[i]);
    call[n] = '\0';
}

// ---- the sound

static int16_t fifo[FIFO];
static int head, count, playing, need = WAIT_MIN, hang, low = FIFO;

static void silence(void) { head = count = playing = hang = 0; low = FIFO; }

static void drop(int n) { head = (head + n) % FIFO; count -= n; }

static void put(const int16_t* s, int n) {
    for (int i = 0; i < n; i++) {
        if (count == FIFO) { head = (head + 1) % FIFO; count--; }
        fifo[(head + count++) % FIFO] = s[i];
    }
}

static int loud(int frame) {
    double e = 0;
    if ((frame + 1) * FRAME > count) return 0;
    for (int i = 0; i < FRAME; i++) { double v = fifo[(head + frame * FRAME + i) % FIFO]; e += v * v; }
    return e > LOUD * LOUD * FRAME;
}

static AVCodecContext* dec;
static AVCodecParserContext* par;
static SwrContext* swr;
static AVFrame* frm;
static AVPacket* pkt;
static int codec, swr_rate, swr_fmt, swr_ch;

static void decoder_close(void) {
    avcodec_free_context(&dec);
    if (par) av_parser_close(par);
    par = NULL;
    swr_free(&swr);
    codec = 0;
}

static int decoder_open(int c) {
    static const enum AVCodecID ids[] = {AV_CODEC_ID_NONE, AV_CODEC_ID_MP2, AV_CODEC_ID_AAC, AV_CODEC_ID_AAC_LATM, AV_CODEC_ID_AC3};
    decoder_close();
    if (c < 1 || c > 4) return -1;
    const AVCodec* d = avcodec_find_decoder(ids[c]);
    par = av_parser_init(ids[c]);
    dec = d ? avcodec_alloc_context3(d) : NULL;
    if (!par || !dec || avcodec_open2(dec, d, NULL) < 0) { decoder_close(); return -1; }
    codec = c;
    return 0;
}

static void decoded(void) {
    int16_t out[8192];
    uint8_t* o = (uint8_t*)out;
    if (frm->sample_rate < 8000 || frm->sample_rate > 96000 || frm->ch_layout.nb_channels < 1) return;
    if (!swr || swr_rate != frm->sample_rate || swr_fmt != frm->format || swr_ch != frm->ch_layout.nb_channels) {
        AVChannelLayout mono, in;
        av_channel_layout_default(&mono, 1);
        if (frm->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) av_channel_layout_default(&in, frm->ch_layout.nb_channels);
        else if (av_channel_layout_copy(&in, &frm->ch_layout) < 0) return;
        swr_free(&swr);
        int bad = swr_alloc_set_opts2(&swr, &mono, AV_SAMPLE_FMT_S16, 8000, &in, frm->format, frm->sample_rate, 0, NULL) < 0 || swr_init(swr) < 0;
        av_channel_layout_uninit(&in);
        if (bad) { swr_free(&swr); return; }
        swr_rate = frm->sample_rate; swr_fmt = frm->format; swr_ch = frm->ch_layout.nb_channels;
    }
    int n = swr_convert(swr, &o, 8192, (const uint8_t**)frm->extended_data, frm->nb_samples);
    if (n > 0) put(out, n);
}

static void decode(const uint8_t* d, int len) {
    uint8_t in[184 + AV_INPUT_BUFFER_PADDING_SIZE] = {0};
    memcpy(in, d, (size_t)len);
    for (const uint8_t* p = in; len > 0;) {
        int used = av_parser_parse2(par, dec, &pkt->data, &pkt->size, p, len, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        if (used < 0) return;
        p += used; len -= used;
        if (pkt->size && avcodec_send_packet(dec, pkt) >= 0)
            while (avcodec_receive_frame(dec, frm) >= 0) decoded();
        if (!used && !pkt->size) return;
    }
}

// The TS packets of one datagram
static void sound(const uint8_t* p, int n) {
    for (; n >= 188; p += 188, n -= 188) {
        int o = 4 + ((p[3] & 0x20) ? 1 + p[4] : 0);
        if (p[1] & 0x40) { if (o + 9 > 188) continue; o += 9 + p[o + 8]; }     // PES header
        if (o < 188) decode(p + o, 188 - o);
    }
}

// ---- status

static void status(int signal, int has_sound) {
    static char last[256];
    char s[256], path[256], tmp[264];
    const char* st = !signal ? "no_signal" : !has_sound ? "no_sound" : !call[0] ? "no_callsign" : !allowed() ? "not_allowed" : hang ? "talking" : "quiet";
    snprintf(s, sizeof(s), "STATE %s\nCALL %s\nLEASE %d\nSTATION %s\n", st, call, mode == API && lease_call[0] ? lease_left() : 0, station);
    if (!strcmp(s, last)) return;
    snprintf(path, sizeof(path), "%s/dvbt_rx.status", stat_dir);
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    int ok = fputs(s, f) >= 0;
    if (fclose(f) == 0 && ok && rename(tmp, path) == 0) strcpy(last, s);
}

// ---- to the node: the only place that sends

static void say(int out, uint32_t seq) {
    uint8_t b[32 + 2 * FRAME] = "USRP";
    if (!allowed()) return;
    b[4] = (uint8_t)(seq >> 24); b[5] = (uint8_t)(seq >> 16); b[6] = (uint8_t)(seq >> 8); b[7] = (uint8_t)seq;
    b[15] = 1;                                   // key down; type 0, voice
    for (int i = 0; i < FRAME; i++) {
        uint16_t v = (uint16_t)fifo[(head + i) % FIFO];
        b[32 + 2 * i] = (uint8_t)v; b[33 + 2 * i] = (uint8_t)(v >> 8);
    }
    (void)!send(out, b, sizeof(b), 0);           // fails while the node is starting
}

int main(int argc, char** argv) {
    int in_port = 15648, out_port = 15646, o;
    const char* user = NULL;
    pid_t parent = getppid();
    while ((o = getopt(argc, argv, "i:o:c:s:u:")) != -1) {
        if (o == 'i') in_port = atoi(optarg);
        else if (o == 'o') out_port = atoi(optarg);
        else if (o == 'c') conf_dir = optarg;
        else if (o == 's') stat_dir = optarg;
        else if (o == 'u') user = optarg;
        else return 2;
    }
    if (user) {
        struct passwd* p = getpwnam(user);
        if (!p) { fprintf(stderr, "asl_dvbt_rx: no user %s\n", user); return 1; }
        if (setgroups(0, NULL) || setgid(p->pw_gid) || setuid(p->pw_uid)) return die("cannot change user");
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM);            // it ends with asl_node, which starts it again if it ends early
    if (getppid() != parent) return 0;

    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)in_port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int in = socket(AF_INET, SOCK_DGRAM, 0), out = socket(AF_INET, SOCK_DGRAM, 0);
    if (in < 0 || out < 0 || bind(in, (struct sockaddr*)&a, sizeof(a))) return die("port");
    a.sin_port = 0;
    if (bind(out, (struct sockaddr*)&a, sizeof(a))) return die("port");
    a.sin_port = htons((uint16_t)out_port);
    if (connect(out, (struct sockaddr*)&a, sizeof(a))) return die("port");

    av_log_set_level(AV_LOG_QUIET);              // a weak signal would fill the log
    frm = av_frame_alloc();
    pkt = av_packet_alloc();
    if (!frm || !pkt) return 1;

    int64_t next = now_ns(CLOCK_MONOTONIC), heard = 0;
    int signal = 0, has_sound = 0, tick = 0;
    uint32_t seq = 1;
    for (;;) {
        int64_t now = now_ns(CLOCK_MONOTONIC), left = next - now;
        if (left > 0) {
            struct pollfd p = {.fd = in, .events = POLLIN};
            if (poll(&p, 1, (int)(left / 1000000) + 1) <= 0) continue;
            uint8_t b[HDR + 8 * 188];
            ssize_t len = recv(in, b, sizeof(b), MSG_DONTWAIT);
            if (len < HDR || memcmp(b, "ASLR", 4)) continue;
            b[HDR - 1] = '\0';
            heard = now; signal = 1; has_sound = b[4] != 0;
            if ((b[5] & 1) || strcmp((char*)b + 8, station)) {       // perhaps somebody else
                silence();
                decoder_close();
                set_station((char*)b + 8);
            }
            if (!allowed()) { if (codec) decoder_close(); silence(); continue; }
            if (codec != b[4] && decoder_open(b[4]) < 0) continue;
            sound(b + HDR, (int)len - HDR);
            continue;
        }
        next = left < -10 * TICK_NS ? now + TICK_NS : next + TICK_NS;
        if (tick++ % 10 == 0) read_gate();
        if (signal && now - heard > LOST_NS) { signal = has_sound = 0; set_station(""); decoder_close(); }
        if (!signal || !allowed()) silence();
        else {
            if (count >= need) playing = 1;
            if (playing && count < FRAME) { playing = hang = 0; low = FIFO; need = need * 2 > WAIT_MAX ? WAIT_MAX : need * 2; }
            if (playing && count < low) low = count;
            if (tick % 500 == 0) {               // never less than this waiting for 10 s: the station's clock is faster
                if (playing && low > need) drop(low - need);
                low = FIFO;
            }
            if (playing) {
                int talk = 0;
                for (int i = 0; i <= AHEAD && !talk; i++) talk = loud(i);
                if (talk) hang = HANG; else if (hang) hang--;
                if (hang) say(out, seq++);
                drop(FRAME);
            }
        }
        if (tick % 10 == 0) status(signal, has_sound);
    }
}
