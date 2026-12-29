// asl_dvbt_bridge: the AllStarLink node's audio for the DVB-T transmitter.
//
//   app_rpt --(chan_usrp: UDP, 8 kHz PCM, only while the node transmits)--> here
//        --(UDP, one MPEG-1 layer II frame per datagram, all the time)--> dvbt_tx_daemon -> PID 0x645
//
// One way only. Audio sent to chan_usrp would key the node and go out to every linked node, so this
// program has no code that sends to it: its receiving socket is never written to. Received DVB-T audio must
// not reach AllStarLink without a rule about whose audio may (doc/allstar_node.md).
//
// While the node is silent it sends encoded silence, so that receivers keep a steady audio stream.
//
// Usage: asl_dvbt_bridge [-i port] [-o port] [-u user]
//   -i  port chan_usrp sends to (15647)    -o  port of dvbt_tx_daemon (15645)    both on 127.0.0.1
//   -u  run as this user
#include <arpa/inet.h>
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
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>

#define USRP_HDR     32          // "USRP", then 32-bit big-endian: sequence, memory, keyup, talkgroup, type, ...
#define USRP_SAMPLES 160         // 20 ms at 8 kHz, 16 bit
#define UP           6           // 8 kHz to 48 kHz
#define OUT_SAMPLES  1152        // an MPEG-1 layer II frame, 24 ms
#define IN_SAMPLES   (OUT_SAMPLES / UP)
#define TICK_NS      24000000LL
#define FIFO         4000        // 500 ms; when it is full the oldest audio goes
#define START        480         // audio waits until there are 60 ms, against uneven arrival
#define TAPS         16          // of the interpolation filter, per output phase
#define BIT_RATE     96000       // stereo, as receivers get from other sources; 48 kbit/s a channel

static int16_t fifo[FIFO];
static int head, count, playing;

static void put(const uint8_t* b) {
    if (count + USRP_SAMPLES > FIFO) { head = (head + USRP_SAMPLES) % FIFO; count -= USRP_SAMPLES; }
    for (int i = 0; i < USRP_SAMPLES; i++)
        fifo[(head + count++) % FIFO] = (int16_t)(b[2 * i] | b[2 * i + 1] << 8);
}

// The next 24 ms at 8 kHz, silence where there is no audio
static void take(float* s) {
    if (count >= START) playing = 1;
    for (int i = 0; i < IN_SAMPLES; i++) {
        s[i] = 0;
        if (playing && count) { s[i] = fifo[head]; head = (head + 1) % FIFO; count--; }
    }
    if (!count) playing = 0;
}

// Interpolation by 6: windowed sinc, 3.6 kHz, one row of coefficients per output phase
static float coef[UP][TAPS], hist[TAPS - 1 + IN_SAMPLES];

static void filter_init(void) {
    const int n = UP * TAPS;
    for (int k = 0; k < n; k++) {
        double x = k - (n - 1) / 2.0, fc = 3600.0 / (8000.0 * UP);
        double w = 0.54 - 0.46 * cos(2 * M_PI * k / (n - 1));
        coef[k % UP][k / UP] = (float)(UP * w * sin(2 * M_PI * fc * x) / (M_PI * x));
    }
}

static void upsample(int16_t* stereo) {
    for (int i = 0; i < IN_SAMPLES; i++)
        for (int p = 0; p < UP; p++) {
            float v = 0;
            for (int t = 0; t < TAPS; t++) v += coef[p][t] * hist[i + TAPS - 1 - t];
            v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
            stereo[0] = stereo[1] = (int16_t)lrintf(v);
            stereo += 2;
        }
    memmove(hist, hist + IN_SAMPLES, (TAPS - 1) * sizeof(hist[0]));
}

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int die(const char* what) {
    fprintf(stderr, "asl_dvbt_bridge: %s: %s\n", what, strerror(errno));
    return 1;
}

int main(int argc, char** argv) {
    int in_port = 15647, out_port = 15645, o;
    const char* user = NULL;
    pid_t parent = getppid();
    while ((o = getopt(argc, argv, "i:o:u:")) != -1) {
        if (o == 'i') in_port = atoi(optarg);
        else if (o == 'o') out_port = atoi(optarg);
        else if (o == 'u') user = optarg;
        else return 2;
    }
    if (user) {
        struct passwd* p = getpwnam(user);
        if (!p) { fprintf(stderr, "asl_dvbt_bridge: no user %s\n", user); return 1; }
        if (setgroups(0, NULL) || setgid(p->pw_gid) || setuid(p->pw_uid)) return die("cannot change user");
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM);      // it ends with asl_node, which starts it again if it ends early
    if (getppid() != parent) return 0;

    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)in_port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int in = socket(AF_INET, SOCK_DGRAM, 0), out = socket(AF_INET, SOCK_DGRAM, 0);
    if (in < 0 || out < 0 || bind(in, (struct sockaddr*)&a, sizeof(a))) return die("port");
    // Bound and connected: a sending socket that is neither gets a port open to the network.
    a.sin_port = 0;
    if (bind(out, (struct sockaddr*)&a, sizeof(a))) return die("port");
    a.sin_port = htons((uint16_t)out_port);
    if (connect(out, (struct sockaddr*)&a, sizeof(a))) return die("port");

    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MP2);
    AVCodecContext* c = codec ? avcodec_alloc_context3(codec) : NULL;
    AVFrame* f = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    if (!c || !f || !pkt) { fprintf(stderr, "asl_dvbt_bridge: no MPEG audio encoder\n"); return 1; }
    c->sample_rate = 48000;
    c->sample_fmt = AV_SAMPLE_FMT_S16;
    c->bit_rate = BIT_RATE;
    c->time_base = (AVRational){1, 48000};
    av_channel_layout_default(&c->ch_layout, 2);
    if (avcodec_open2(c, codec, NULL) < 0) { fprintf(stderr, "asl_dvbt_bridge: encoder does not start\n"); return 1; }
    f->nb_samples = OUT_SAMPLES;
    f->format = c->sample_fmt;
    f->sample_rate = c->sample_rate;
    av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
    if (av_frame_get_buffer(f, 0) < 0) return 1;
    filter_init();

    int64_t next = now_ns() + TICK_NS, n = 0;
    for (;;) {
        int64_t left = next - now_ns();
        if (left > 0) {
            struct pollfd p = {.fd = in, .events = POLLIN};
            if (poll(&p, 1, (int)(left / 1000000) + 1) <= 0) continue;
            uint8_t b[2048];
            ssize_t len = recv(in, b, sizeof(b), MSG_DONTWAIT);
            // voice packets (type 0) with the key down; the one that ends a transmission has no audio
            if (len == USRP_HDR + 2 * USRP_SAMPLES && !memcmp(b, "USRP", 4) && b[15] == 1 && !b[20] && !b[21] && !b[22] && !b[23])
                put(b + USRP_HDR);
            continue;
        }
        next = left < -10 * TICK_NS ? now_ns() + TICK_NS : next + TICK_NS;
        take(hist + TAPS - 1);
        if (av_frame_make_writable(f) < 0) return 1;
        upsample((int16_t*)f->data[0]);
        f->pts = n++ * OUT_SAMPLES;
        if (avcodec_send_frame(c, f) < 0) { fprintf(stderr, "asl_dvbt_bridge: encoder failed\n"); return 1; }
        while (avcodec_receive_packet(c, pkt) == 0) {
            (void)!send(out, pkt->data, (size_t)pkt->size, 0);      // fails while the daemon is off
            av_packet_unref(pkt);
        }
    }
}
