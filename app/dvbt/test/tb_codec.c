// tb_codec.c - host check of dvbt_codec.h (H.264 / HEVC pass-through, phase H1).
//
//   1. names: PMT stream_type <-> codec name;
//   2. the RTMP remuxer's bitstream filters per codec (the H.264 string must stay exactly what the daemon
//      always passed to ffmpeg), and the reader of ffmpeg's log that finds the publisher's codec and
//      keeps the stream keys out of the daemon's log;
//   3. CodecSniff on synthetic transport streams, one per ingest path of the transmit daemon: a
//      single-program TS as ffmpeg's mpegts muxer writes it for RTMP and for a test card file (PMT 0x640,
//      video 0x641), a foreign TS on port 5000 (other PIDs), a three-service multiplex as the repeater
//      sends it, a publisher that changes codec on the same PIDs, a PMT that spans two packets, a
//      program without video, a damaged PMT.
// Build and run: make -C app/dvbt test
#include <fcntl.h>
#include <stdlib.h>
#include "../src/dvbt_si.h"
#include "../src/dvbt_codec.h"

static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { uint8_t cc[8192]; } TsOut;

static void feed_section(CodecSniff* c, TsOut* o, const uint8_t* sec, size_t len, uint16_t pid) {
    uint8_t pk[8][188];
    int n = si_section_to_ts(sec, len, pid, &o->cc[pid], pk, 8);
    for (int i = 0; i < n; ++i) codec_sniff_pkt(c, pk[i]);
}

static void feed_pat(CodecSniff* c, TsOut* o, int n, const uint16_t* sids, const uint16_t* pmts) {
    uint8_t sec[256];
    size_t l = si_build_pat(sec, sizeof(sec), 435, 0, 0x10, n, sids, pmts);
    feed_section(c, o, sec, l, 0);
}

// PMT with one video stream (type vtype on vpid, 0 = none) and one AAC audio stream; an HEVC video gets
// the registration descriptor ffmpeg's mpegts muxer writes for it
static size_t build_pmt(uint8_t* sec, size_t cap, uint16_t sid, unsigned vtype, uint16_t vpid, uint16_t apid, int pad_desc) {
    SiEs es[3];
    int n = 0;
    memset(es, 0, sizeof(es));
    if (pad_desc) {                                     // a private stream first, with a long descriptor
        es[n].stream_type = 0x06; es[n].pid = 0x1F0;
        es[n].desc[0] = 0xC0; es[n].desc[1] = 60;
        memset(&es[n].desc[2], 0x55, 60);
        es[n].desc_len = 62;
        n++;
    }
    if (vtype) {
        es[n].stream_type = (uint8_t)vtype; es[n].pid = vpid;
        if (vtype == 0x24) es[n].desc_len = (uint16_t)si_desc_registration(es[n].desc, "HEVC");
        n++;
    }
    es[n].stream_type = 0x0F; es[n].pid = apid;
    es[n].desc_len = (uint16_t)si_desc_iso639(es[n].desc, "eng");
    n++;
    return si_build_pmt(sec, cap, sid, 0, vtype ? vpid : apid, es, n);
}

static void feed_pmt(CodecSniff* c, TsOut* o, uint16_t pmt_pid, uint16_t sid, unsigned vtype, uint16_t vpid, uint16_t apid) {
    uint8_t sec[SI_MAX_SECTION];
    size_t l = build_pmt(sec, sizeof(sec), sid, vtype, vpid, apid, 0);
    feed_section(c, o, sec, l, pmt_pid);
}

static void feed_media(CodecSniff* c, uint16_t pid) {  // media and null packets must cost nothing and change nothing
    uint8_t p[188];
    memset(p, 0x02, 188);                               // payload bytes that look like PMT table ids
    p[0] = 0x47; p[1] = (uint8_t)(0x40 | ((pid >> 8) & 0x1F)); p[2] = (uint8_t)pid; p[3] = 0x10;
    codec_sniff_pkt(c, p);
}

static void test_names(void) {
    CHECK(codec_of_stream_type(0x1B) == VC_H264 && codec_of_stream_type(0x24) == VC_HEVC, "stream types 0x1B / 0x24");
    CHECK(codec_of_stream_type(0x02) == VC_MPEG2 && codec_of_stream_type(0x0F) == VC_UNKNOWN, "stream types 0x02 / 0x0F");
    CHECK(codec_stream_type(VC_HEVC) == 0x24 && codec_stream_type(VC_H264) == 0x1B, "codec -> stream type");
    CHECK(strcmp(codec_name(VC_HEVC), "hevc") == 0 && strcmp(codec_name(VC_H264), "h264") == 0 &&
          strcmp(codec_name(VC_UNKNOWN), "unknown") == 0 && strcmp(codec_name(VC_NONE), "none") == 0, "codec names");
    CHECK(strcmp(codec_stream_type_name(0x24), "hevc") == 0 && codec_stream_type_name(0x0F)[0] == 0, "stream type names");
}

static void test_rtmp(void) {
    // the H.264 chain is the string dvbt_tx_daemon.c passed to ffmpeg before phase H: no change for H.264
    CHECK(strcmp(codec_rtmp_bsf(VC_H264),
                 "h264_mp4toannexb,h264_metadata=aud=insert:tick_rate=60000/1001:fixed_frame_rate_flag=1") == 0,
          "H.264 RTMP filter chain changed: %s", codec_rtmp_bsf(VC_H264));
    CHECK(strcmp(codec_rtmp_bsf(VC_UNKNOWN), codec_rtmp_bsf(VC_H264)) == 0, "unknown codec must start as H.264");
    CHECK(!strstr(codec_rtmp_bsf_level(VC_H264, 1), "fixed_frame_rate_flag") && strstr(codec_rtmp_bsf_level(VC_H264, 1), "tick_rate") &&
          !strstr(codec_rtmp_bsf_level(VC_H264, 2), "tick_rate") && codec_rtmp_bsf_level(VC_HEVC, 2) == codec_rtmp_bsf(VC_HEVC),
          "H.264 RTMP filter chains after a refusal");
    {
        CodecLogScan r;
        const char* bad = "  Stream #0:0: Video: h264 (High), yuv420p\n[h264_metadata @ 0x493550] low_delay_hrd_flag does not match inferred value: 1, but should be 0.\n"
                          "[h264_metadata @ 0x493550] Failed to write extradata.\n";
        codec_log_reset(&r);
        CHECK(codec_log_feed(&r, bad, 60) == VC_H264 && !r.refused, "ffmpeg log: no refusal yet");
        codec_log_feed(&r, bad + 60, (int)strlen(bad) - 60);
        CHECK(r.refused, "ffmpeg log: refusal of the H.264 timing change");
        codec_log_reset(&r);
        CHECK(!r.refused, "ffmpeg log: reset");
    }
    CHECK(strcmp(codec_rtmp_bsf(VC_HEVC), "hevc_mp4toannexb,hevc_metadata=aud=insert") == 0,
          "HEVC RTMP filter chain: %s", codec_rtmp_bsf(VC_HEVC));
    CHECK(codec_rtmp_supported(VC_H264) && codec_rtmp_supported(VC_HEVC) && !codec_rtmp_supported(VC_MPEG2) &&
          !codec_rtmp_supported(VC_UNKNOWN), "codecs the RTMP remuxer can be started for");

    // ffmpeg's log for an enhanced-RTMP HEVC publisher while it was started with the H.264 filters
    static const char* hevc_log =
        "Input #0, flv, from 'rtmp://0.0.0.0:1935/live/key':\n"
        "  Metadata:\n"
        "    encoder         : obs-output module\n"
        "  Duration: 00:00:00.00, start: 0.000000, bitrate: N/A\n"
        "  Stream #0:0: Audio: aac (LC), 48000 Hz, stereo, fltp, 160 kb/s\n"
        "  Stream #0:1: Video: hevc (Main), yuv420p(tv, bt709), 1280x720, 2500 kb/s, 30 fps, 30 tbr, 1k tbn\n"
        "[mpegts @ 0x55] Codec 'hevc' (173) is not supported by the bitstream filter 'h264_mp4toannexb'. Supported codecs are: h264 (27)\n";
    CodecLogScan s;
    codec_log_reset(&s);
    int hit = 0, hits = 0;
    for (size_t i = 0; i < strlen(hevc_log); i += 7) {                 // arbitrary chunks, as read() gives them
        size_t n = strlen(hevc_log) - i < 7 ? strlen(hevc_log) - i : 7;
        int r = codec_log_feed(&s, hevc_log + i, (int)n);
        if (r) { hit = r; hits++; }
    }
    CHECK(hit == VC_HEVC && hits == 1 && s.found == VC_HEVC, "ffmpeg log, HEVC publisher: codec %s, %d reports", codec_name(hit), hits);

    static const char* h264_log =
        "Input #0, flv, from 'rtmp://0.0.0.0:1935/live/key':\r\n"
        "  Stream #0:0: Video: h264 (High), yuv420p(tv, bt709, progressive), 1280x720, 2500 kb/s, 30 fps\r\n"
        "  Stream #0:1: Audio: aac (LC), 48000 Hz, stereo, fltp, 160 kb/s\r\n"
        "Output #0, mpegts, to 'tcp://127.0.0.1:5000':\r\n"
        "  Stream #0:0: Video: hevc (never: the first video line wins)\r\n";
    codec_log_reset(&s);
    hit = codec_log_feed(&s, h264_log, (int)strlen(h264_log));
    CHECK(hit == VC_H264 && s.found == VC_H264, "ffmpeg log, H.264 publisher: codec %s", codec_name(hit));

    codec_log_reset(&s);
    static const char* noise = "frame=  100 fps= 30 Video: hevc\nStream mapping:\n  Stream #0:1 -> #0:0 (copy)\n";
    CHECK(codec_log_feed(&s, noise, (int)strlen(noise)) == 0, "ffmpeg log: lines without a stream description");
    static const char* other = "  Stream #0:0: Video: vp9 (Profile 0), yuv420p\n";
    codec_log_reset(&s);
    hit = codec_log_feed(&s, other, (int)strlen(other));
    CHECK(hit == 0 && !codec_rtmp_supported(hit), "ffmpeg log: a codec without a filter chain is not acted on");

    // the pump: through a non-blocking pipe, as rtmp_remux_thread reads ffmpeg's stderr
    int pfd[2];
    if (pipe(pfd) == 0) {
        (void)fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
        static const char* l1 = "  Stream #0:0: Video: he";
        static const char* l2 = "vc (Main 10), yuv420p10le\n";
        codec_log_reset(&s);
        int saved = dup(STDERR_FILENO), dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }           // the pump copies the log to stderr
        CHECK(codec_log_pump(pfd[0], &s) == 0, "pump: empty pipe");
        (void)!write(pfd[1], l1, strlen(l1));
        CHECK(codec_log_pump(pfd[0], &s) == 0, "pump: half a line");
        (void)!write(pfd[1], l2, strlen(l2));
        CHECK(codec_log_pump(pfd[0], &s) == VC_HEVC, "pump: the rest of the line");
        CHECK(codec_log_pump(pfd[0], &s) == 0, "pump: reported once");
        if (saved >= 0) { dup2(saved, STDERR_FILENO); close(saved); }
        close(pfd[0]); close(pfd[1]);
    }
}

// the daemon's log must not show stream keys, however ffmpeg's output is cut into reads
static void test_log_keys(void) {
    static const char* key = "Abc123_fake-KEY_4567";
    static char in[4096], out[8192];
    int n = snprintf(in, sizeof(in),
        "Input #0, flv, from 'rtmp://0.0.0.0:1935/live/%s':\n"
        "  Stream #0:0: Video: h264 (High), yuv420p\r\n"
        "[rtmp @ 0x463e30] Unexpected stream someone_elses, expecting %s\n"
        "Error opening input file rtmp://0.0.0.0:1935/live/%s.\n"
        "something new: %s!\n"
        "long ", key, key, key, key);
    while (n < 1024 * 2) {                        // the key lies across the end of the line buffer
        n += snprintf(in + n, sizeof(in) - (size_t)n, "%s ", key);
    }
    n += snprintf(in + n, sizeof(in) - (size_t)n, "\nExiting normally, received signal 15.");
    for (int step = 1; step <= 64; step = step < 8 ? step + 1 : step * 2) {
        char name[] = "/tmp/tb_codec_XXXXXX";
        int pfd[2], f = mkstemp(name), saved = dup(STDERR_FILENO), hit = 0;
        if (f < 0 || pipe(pfd) != 0) { CHECK(0, "keys: no pipe or file"); return; }
        unlink(name);
        (void)fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
        CodecLogScan s;
        codec_log_start(&s, key);
        dup2(f, STDERR_FILENO);
        for (int i = 0; i < n; i += step) {
            (void)!write(pfd[1], in + i, (size_t)(n - i < step ? n - i : step));
            int vc = codec_log_pump(pfd[0], &s);
            if (vc) hit = vc;
        }
        codec_log_feed(&s, "\n", 1);
        dup2(saved, STDERR_FILENO); close(saved);
        ssize_t r = pread(f, out, sizeof(out) - 1, 0);
        out[r > 0 ? r : 0] = 0;
        close(f); close(pfd[0]); close(pfd[1]);
        CHECK(hit == VC_H264, "keys, reads of %d: the codec is still found", step);
        CHECK(!strstr(out, "Abc123") && !strstr(out, "someone_elses"), "keys, reads of %d: a key in the log", step);
        CHECK(strstr(out, "from 'rtmp://0.0.0.0:1935/live/<key>':\n") && strstr(out, "Unexpected stream <other key>, expecting <key>\n") &&
              strstr(out, "something new: <key>!\n") && strstr(out, "  Stream #0:0: Video: h264 (High), yuv420p\n") &&
              strstr(out, "\nExiting normally, received signal 15.\n"), "keys, reads of %d: the rest of the log", step);
    }
    codec_log_redact("live stream lives", "live", out, sizeof(out));
    CHECK(strcmp(out, "<key> stream <key>s") == 0, "keys: exact key, %s", out);
    codec_log_redact("a b c", "a", out, sizeof(out));
    CHECK(strcmp(out, "a b c") == 0, "keys: a very short key is not searched for");
}

static void test_sniff(void) {
    static CodecSniff c;
    static TsOut o;
    int vpid = -1, st = -1;

    // nothing yet
    CHECK(codec_sniff_primary(&c, &vpid, &st) == VC_UNKNOWN && vpid == 0 && st == 0, "empty: unknown");
    CHECK(!codec_sniff_any_hevc(&c), "empty: no HEVC");

    // RTMP / test card file: ffmpeg's single program, PMT 0x640, video 0x641, audio 0x642; H.264
    uint16_t sid = 435, pmt = 0x640;
    feed_pat(&c, &o, 1, &sid, &pmt);
    CHECK(codec_sniff_primary(&c, NULL, NULL) == VC_UNKNOWN, "PAT only: still unknown");
    feed_pmt(&c, &o, 0x640, 435, 0x1B, 0x641, 0x642);
    for (int k = 0; k < 50; ++k) { feed_media(&c, 0x641); feed_media(&c, 0x642); feed_media(&c, 0x1FFF); }
    CHECK(codec_sniff_primary(&c, &vpid, &st) == VC_H264 && vpid == 0x641 && st == 0x1B,
          "H.264 program: %s pid 0x%x type 0x%x", codec_name(codec_sniff_primary(&c, NULL, NULL)), vpid, st);
    CHECK(!codec_sniff_any_hevc(&c), "H.264 program: no HEVC flag");

    // the publisher reconnects with HEVC on the same PIDs (the PAT is the same, the PMT changes)
    feed_pat(&c, &o, 1, &sid, &pmt);
    feed_pmt(&c, &o, 0x640, 435, 0x24, 0x641, 0x642);
    CHECK(codec_sniff_primary(&c, &vpid, &st) == VC_HEVC && vpid == 0x641 && st == 0x24,
          "HEVC on the same PIDs: %s pid 0x%x type 0x%x", codec_name(codec_sniff_primary(&c, NULL, NULL)), vpid, st);
    CHECK(codec_sniff_any_hevc(&c), "HEVC program: HEVC flag");
    CHECK(codec_get(&c.r_desc[0]) & 1, "HEVC program: registration descriptor seen");

    // a PMT with a wrong CRC is ignored (the last good one stays)
    {
        uint8_t sec[SI_MAX_SECTION];
        size_t l = build_pmt(sec, sizeof(sec), 435, 0x1B, 0x641, 0x642, 0);
        sec[l - 1] ^= 0x5A;
        feed_section(&c, &o, sec, l, 0x640);
        CHECK(codec_sniff_primary(&c, NULL, NULL) == VC_HEVC, "damaged PMT must be ignored");
    }

    // MPEG-TS on port 5000 from another encoder: other PIDs, and a PMT that needs two packets
    codec_sniff_reset(&c);
    CHECK(codec_sniff_primary(&c, NULL, NULL) == VC_UNKNOWN, "reset: unknown");
    sid = 1; pmt = 0x1000;
    feed_pat(&c, &o, 1, &sid, &pmt);
    {
        uint8_t sec[SI_MAX_SECTION], pk[8][188];
        // three long private streams ahead of the video make the section longer than one packet
        SiEs es[5];
        memset(es, 0, sizeof(es));
        for (int k = 0; k < 3; ++k) {
            es[k].stream_type = 0x06; es[k].pid = (uint16_t)(0x1F0 + k);
            es[k].desc[0] = 0xC0; es[k].desc[1] = 60; memset(&es[k].desc[2], 0x24, 60); es[k].desc_len = 62;
        }
        es[3].stream_type = 0x24; es[3].pid = 0x100;
        es[3].desc_len = (uint16_t)si_desc_registration(es[3].desc, "HEVC");
        es[4].stream_type = 0x0F; es[4].pid = 0x101;
        size_t l = si_build_pmt(sec, sizeof(sec), 1, 0, 0x100, es, 5);
        int n = si_section_to_ts(sec, l, 0x1000, &o.cc[0x1000], pk, 8);
        CHECK(n == 2, "two-packet PMT is %d packets (section %u bytes)", n, (unsigned)l);
        codec_sniff_pkt(&c, pk[0]);
        CHECK(codec_sniff_primary(&c, NULL, NULL) == VC_UNKNOWN, "half a PMT: still unknown");
        feed_media(&c, 0x100);
        for (int k = 1; k < n; ++k) codec_sniff_pkt(&c, pk[k]);
        CHECK(codec_sniff_primary(&c, &vpid, &st) == VC_HEVC && vpid == 0x100 && st == 0x24,
              "two-packet PMT: %s pid 0x%x", codec_name(codec_sniff_primary(&c, NULL, NULL)), vpid);
    }

    // the repeater multiplex: three services, H.264 / HEVC / no video
    codec_sniff_reset(&c);
    uint16_t sids[3] = {435, 436, 437}, pmts[3] = {0x640, 0x650, 0x660};
    feed_pat(&c, &o, 3, sids, pmts);
    feed_pmt(&c, &o, 0x660, 437, 0, 0, 0x662);
    CHECK(codec_sniff_primary(&c, NULL, NULL) == VC_NONE, "only an audio-only program read: none");
    feed_pmt(&c, &o, 0x650, 436, 0x24, 0x651, 0x652);
    feed_pmt(&c, &o, 0x640, 435, 0x1B, 0x641, 0x642);
    CHECK(codec_get(&c.r_n) == 3, "three programs, got %d", codec_get(&c.r_n));
    CHECK(codec_of_result(codec_get(&c.r_type[0])) == VC_H264 && codec_get(&c.r_vpid[0]) == 0x641 && codec_get(&c.r_sid[0]) == 435,
          "service 435: H.264 on 0x641");
    CHECK(codec_of_result(codec_get(&c.r_type[1])) == VC_HEVC && codec_get(&c.r_vpid[1]) == 0x651 && codec_get(&c.r_sid[1]) == 436,
          "service 436: HEVC on 0x651");
    CHECK(codec_of_result(codec_get(&c.r_type[2])) == VC_NONE && codec_get(&c.r_sid[2]) == 437, "service 437: no video");
    CHECK(codec_sniff_primary(&c, &vpid, NULL) == VC_H264 && vpid == 0x641, "multiplex: the first service's codec is reported");
    CHECK(codec_sniff_any_hevc(&c), "multiplex: an HEVC service sets the HEVC flag");

    // a service leaves the PAT: the ones that stay keep their result without a new PMT
    feed_pat(&c, &o, 2, &sids[1], &pmts[1]);
    CHECK(codec_get(&c.r_n) == 2 && codec_of_result(codec_get(&c.r_type[0])) == VC_HEVC && codec_get(&c.r_sid[0]) == 436,
          "PAT change: service 436 kept (n %d)", codec_get(&c.r_n));
    CHECK(codec_sniff_primary(&c, &vpid, NULL) == VC_HEVC && vpid == 0x651, "PAT change: HEVC is now the first video");
    feed_media(&c, 0x640);                               // the old PMT PID is media now: must not be parsed
    CHECK(codec_get(&c.r_n) == 2, "old PMT PID ignored");

    // a packet with transport_error_indicator is not parsed
    {
        uint8_t sec[SI_MAX_SECTION], pk[8][188];
        size_t l = build_pmt(sec, sizeof(sec), 436, 0x1B, 0x651, 0x652, 0);
        int n = si_section_to_ts(sec, l, 0x650, &o.cc[0x650], pk, 8);
        pk[0][1] |= 0x80;
        for (int k = 0; k < n; ++k) codec_sniff_pkt(&c, pk[k]);
        CHECK(codec_of_result(codec_get(&c.r_type[0])) == VC_HEVC, "packet with transport error must be ignored");
    }
}

int main(void) {
    test_names();
    test_rtmp();
    test_log_keys();
    test_sniff();
    if (g_fail) printf("tb_codec: %d of %d checks FAILED\n", g_fail, g_checks);
    else printf("tb_codec: all checks passed (%d checks)\n", g_checks);
    return g_fail ? 1 : 0;
}
