// dvbt_codec.h - video codec of a program (H.264 / HEVC pass-through, doc/dvbt2/implementation_plan.md phase H)
//
// The board never encodes or decodes video: it passes the elementary stream through. Three things need
// to know which codec that stream is, and all three are here so the daemons only call in:
//
//   1. Names: PMT stream_type -> "h264" / "hevc" / ... for the status JSON and the pages.
//
//   2. CodecSniff: reads the PAT and the PMTs of a transport stream, one packet at a time, and keeps the
//      first video stream of every program (PID, stream_type). The transmit daemon feeds it the packets
//      it sends to the modulator, whatever their origin (RTMP, MPEG-TS on port 5000, a test card file,
//      the repeater multiplexer with its aux input and remote feeds), so the status says what is on air.
//      The receive daemon feeds it the decoded stream. The results are plain ints written with atomic
//      stores: one writer thread, any number of readers, no lock.
//
//   3. The RTMP remuxer: ffmpeg takes its bitstream filters on the command line, before it has seen the
//      stream, and a filter for the wrong codec makes it exit. codec_rtmp_bsf() gives the filter chain
//      for a codec; CodecLogScan reads ffmpeg's log (its "Stream #0:0: Video: hevc ..." line) so the
//      supervisor learns the publisher's codec and, when it is not the one ffmpeg was started for,
//      starts it again with the right chain. The H.264 chain is the one the daemon always used.
//
// Header-only, no dependency on the other dvbt_*.h files; exercised by test/tb_codec.c.
#ifndef DVBT_CODEC_H
#define DVBT_CODEC_H

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// ---- names -------------------------------------------------------------------------------------------
enum {
    VC_UNKNOWN = 0,   // not known (yet), or a stream_type this file has no name for
    VC_NONE,          // the program has no video stream
    VC_MPEG1,
    VC_MPEG2,
    VC_MPEG4,         // MPEG-4 part 2
    VC_H264,
    VC_HEVC,
    VC_VVC
};

#define CODEC_ST_H264 0x1B
#define CODEC_ST_HEVC 0x24

// PMT stream_type -> VC_* (VC_UNKNOWN: not a video stream type known here)
static inline int codec_of_stream_type(unsigned t) {
    switch (t) {
        case 0x01: return VC_MPEG1;
        case 0x02: return VC_MPEG2;
        case 0x10: return VC_MPEG4;
        case 0x1B: return VC_H264;
        case 0x24: return VC_HEVC;
        case 0x33: return VC_VVC;
        default:   return VC_UNKNOWN;
    }
}

static inline unsigned codec_stream_type(int vc) {
    switch (vc) {
        case VC_MPEG1: return 0x01;
        case VC_MPEG2: return 0x02;
        case VC_MPEG4: return 0x10;
        case VC_H264:  return 0x1B;
        case VC_HEVC:  return 0x24;
        case VC_VVC:   return 0x33;
        default:       return 0;
    }
}

static inline const char* codec_name(int vc) {
    switch (vc) {
        case VC_NONE:  return "none";
        case VC_MPEG1: return "mpeg1";
        case VC_MPEG2: return "mpeg2";
        case VC_MPEG4: return "mpeg4";
        case VC_H264:  return "h264";
        case VC_HEVC:  return "hevc";
        case VC_VVC:   return "vvc";
        default:       return "unknown";
    }
}

// name of a stream_type for the status JSON: a video codec name, or "" when it is not video
static inline const char* codec_stream_type_name(unsigned t) {
    int vc = codec_of_stream_type(t);
    return vc == VC_UNKNOWN ? "" : codec_name(vc);
}

// ---- RTMP remuxer: bitstream filters per codec ----------------------------------------------------------
// FLV / RTMP carries length-prefixed NAL units; MPEG-TS wants Annex B with an access unit delimiter in
// front of every access unit. The H.264 string is the one the daemon has always passed (unchanged).
// HEVC: no tick_rate rewrite (the H.264 one forces a 59.94 field rate into the VUI for receivers that
// need it; for HEVC the encoder's own VPS / VUI timing is passed through).
#define CODEC_RTMP_BSF_H264 "h264_mp4toannexb,h264_metadata=aud=insert:tick_rate=60000/1001:fixed_frame_rate_flag=1"
#define CODEC_RTMP_BSF_HEVC "hevc_mp4toannexb,hevc_metadata=aud=insert"

// Some encoders (NVENC, for one) write a VUI with fixed_frame_rate_flag 0 and no HRD. ffmpeg's h264_metadata
// then sets the flag but not low_delay_hrd_flag, which must be its opposite, and refuses the stream
// ("low_delay_hrd_flag does not match inferred value"). After such a refusal the remuxer is started with less
// to change: level 1 leaves the flag alone, level 2 changes no timing at all.
#define CODEC_RTMP_BSF_H264_1 "h264_mp4toannexb,h264_metadata=aud=insert:tick_rate=60000/1001"
#define CODEC_RTMP_BSF_H264_2 "h264_mp4toannexb,h264_metadata=aud=insert"
#define CODEC_RTMP_BSF_LEVELS 3

static inline const char* codec_rtmp_bsf_level(int vc, int level) {
    if (vc == VC_HEVC) return CODEC_RTMP_BSF_HEVC;
    return level <= 0 ? CODEC_RTMP_BSF_H264 : level == 1 ? CODEC_RTMP_BSF_H264_1 : CODEC_RTMP_BSF_H264_2;
}
static inline const char* codec_rtmp_bsf(int vc) { return codec_rtmp_bsf_level(vc, 0); }

// codecs the RTMP remuxer has a filter chain for
static inline int codec_rtmp_supported(int vc) { return vc == VC_H264 || vc == VC_HEVC; }

// ffmpeg log reader. Feed it the bytes of ffmpeg's stderr; it returns the codec named by the first
// "Video: <name>" of a "Stream #" line (the input dump comes before any output is set up), once.
#define CODEC_LOG_KEY_MAX 48
typedef struct {
    char line[1024];
    int  len;
    int  cut;                        // 1 = the line did not fit, its end was dropped
    int  echo;                       // 1 = write each complete line to stderr, without the stream keys
    char key[CODEC_LOG_KEY_MAX];     // the stream key in use, never written
    int  found;                      // VC_* of the video stream, 0 until seen
    int  refused;                    // 1 = h264_metadata could not write the changed parameter sets
    int  output;                     // 1 = the output is open: codec and filters are right
} CodecLogScan;

static inline void codec_log_reset(CodecLogScan* s) {
    s->len = 0; s->cut = 0; s->echo = 0; s->key[0] = 0; s->found = 0; s->refused = 0;
    s->output = 0;
}
static inline void codec_log_start(CodecLogScan* s, const char* key) {
    codec_log_reset(s);
    snprintf(s->key, sizeof(s->key), "%s", key ? key : "");
}

// Copy a line of ffmpeg's log without stream keys. ffmpeg prints them in the address it listens on
// ("rtmp://0.0.0.0:1935/live/<key>") and when a publisher comes with another one ("Unexpected stream
// <theirs>, expecting <ours>"). The publisher's is hidden too: it may be the key of another service.
static inline void codec_log_redact(const char* in, const char* key, char* out, size_t cap) {
    static const char unexp[] = "Unexpected stream ", app[] = "live/";
    size_t kl = key ? strlen(key) : 0, o = 0;
    if (!cap) return;
    while (*in && o + 1 < cap) {
        const char* put = NULL;
        size_t skip = 0;
        if (strncmp(in, unexp, sizeof(unexp) - 1) == 0) {
            put = "Unexpected stream <other key>, expecting <key>";
            skip = strlen(in);
        } else if (strncmp(in, app, sizeof(app) - 1) == 0) {
            put = "live/<key>";
            skip = sizeof(app) - 1;
            skip += strcspn(in + skip, " \t'\",");
        } else if (kl >= 4 && strncmp(in, key, kl) == 0) {     // shorter ones would match ordinary words
            put = "<key>";
            skip = kl;
        }
        if (!put) { out[o++] = *in++; continue; }
        while (*put && o + 1 < cap) out[o++] = *put++;
        in += skip;
    }
    out[o] = 0;
}

static inline void codec_log_echo(CodecLogScan* s) {
    char out[sizeof(s->line) + 256];
    if (!s->echo || s->len == 0) return;
    // a key at the cut would no longer be recognized: leave out as much as a key is long
    if (s->cut) s->len -= CODEC_LOG_KEY_MAX;
    s->line[s->len] = 0;
    codec_log_redact(s->line, s->key, out, sizeof(out) - 1);
    size_t n = strlen(out), off = 0;
    out[n++] = '\n';
    while (off < n) {
        ssize_t w = write(STDERR_FILENO, out + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        off += (size_t)w;
    }
}

static inline int codec_log_line(const char* line) {
    const char* st = strstr(line, "Stream #");
    if (!st) return 0;
    const char* v = strstr(st, "Video: ");
    if (!v) return 0;
    v += 7;
    size_t n = 0;
    while (v[n] && v[n] != ' ' && v[n] != ',' && v[n] != '(' && v[n] != '\r' && v[n] != '\n') n++;
    if (n == 4 && memcmp(v, "h264", 4) == 0) return VC_H264;
    if (n == 4 && memcmp(v, "hevc", 4) == 0) return VC_HEVC;
    if (n == 3 && memcmp(v, "vvc", 3) == 0) return VC_VVC;
    if (n == 10 && memcmp(v, "mpeg2video", 10) == 0) return VC_MPEG2;
    if (n == 10 && memcmp(v, "mpeg1video", 10) == 0) return VC_MPEG1;
    if (n == 5 && memcmp(v, "mpeg4", 5) == 0) return VC_MPEG4;
    return VC_UNKNOWN;
}

// returns the codec (VC_*) the first time a video stream line is complete, else 0
static inline int codec_log_feed(CodecLogScan* s, const char* data, int n) {
    int hit = 0;
    for (int i = 0; i < n; ++i) {
        char c = data[i];
        if (c == '\n' || c == '\r') {
            s->line[s->len] = 0;
            if (strncmp(s->line, "[h264_metadata @", 16) == 0 && strstr(s->line, "Failed to write extradata")) s->refused = 1;
            if (strncmp(s->line, "Output #0", 9) == 0) s->output = 1;
            if (!s->found && s->len > 0) {
                int vc = codec_log_line(s->line);
                if (vc) { s->found = vc; hit = vc; }
            }
            codec_log_echo(s);
            s->len = 0;
            s->cut = 0;
        } else if (s->len < (int)sizeof(s->line) - 1) {
            s->line[s->len++] = c;
        } else {
            s->cut = 1;
        }
    }
    return hit;
}

// Read what is waiting on fd (ffmpeg's stderr through a non-blocking pipe), scan it, and copy its
// complete lines to this process's stderr without the stream keys. Returns like codec_log_feed().
static inline int codec_log_pump(int fd, CodecLogScan* s) {
    int hit = 0;
    char buf[2048];
    if (fd < 0) return 0;
    s->echo = 1;
    for (int rounds = 0; rounds < 32; ++rounds) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        int vc = codec_log_feed(s, buf, (int)r);
        if (vc) hit = vc;
    }
    return hit;
}

// ---- CodecSniff: the video stream of every program, from PAT / PMT ----------------------------------------
#define CODEC_MAX_PROG 4            // as many as the multiplexer has services

typedef struct { uint8_t buf[1024]; int len, need; } CodecSecAsm;

typedef struct {
    uint16_t    sid, pmt_pid;
    uint32_t    pmt_crc;             // CRC of the PMT section the result was taken from (0 = none yet)
    CodecSecAsm as;
} CodecProg;

typedef struct {
    // parser state: the feeding thread only
    CodecSecAsm pat;
    uint32_t    pat_crc;
    int         n_prog;
    CodecProg   prog[CODEC_MAX_PROG];
    // results: atomic ints, any thread may read them
    int         r_n;                          // programs in the PAT
    int         r_sid[CODEC_MAX_PROG];
    int         r_type[CODEC_MAX_PROG];       // video stream_type; 0 = PMT read, no video; -1 = no PMT yet
    int         r_vpid[CODEC_MAX_PROG];
    int         r_desc[CODEC_MAX_PROG];       // bit 0: HEVC registration descriptor, bit 1: HEVC video descriptor
} CodecSniff;

static inline void codec_put(int* p, int v) { __atomic_store_n(p, v, __ATOMIC_RELAXED); }
static inline int  codec_get(const int* p)  { return __atomic_load_n(p, __ATOMIC_RELAXED); }

// Forget everything (the stream stopped or changed owner). Call from the feeding thread, or while it is idle.
static inline void codec_sniff_reset(CodecSniff* c) {
    codec_put(&c->r_n, 0);
    c->pat.len = c->pat.need = 0;
    c->pat_crc = 0;
    c->n_prog = 0;
}

static inline uint32_t codec_crc32(const uint8_t* d, int len) {     // CRC-32/MPEG-2; 0 over a whole section
    uint32_t crc = 0xFFFFFFFFu;
    for (int i = 0; i < len; ++i) {
        crc ^= (uint32_t)d[i] << 24;
        for (int b = 0; b < 8; ++b) crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x04C11DB7u : (crc << 1);
    }
    return crc;
}

static inline void codec_sniff_section(CodecSniff* c, int idx, const uint8_t* sec, int len) {
    if (len < 12 || !(sec[1] & 0x80) || !(sec[5] & 1)) return;      // long form, current_next = 1
    uint32_t crc = ((uint32_t)sec[len - 4] << 24) | ((uint32_t)sec[len - 3] << 16) | ((uint32_t)sec[len - 2] << 8) | sec[len - 1];
    if (idx < 0) {                                                  // PAT
        if (sec[0] != 0x00) return;
        if (c->pat_crc && crc == c->pat_crc) return;                // the same PAT again (the usual case)
        if (codec_crc32(sec, len) != 0) return;
        CodecProg old[CODEC_MAX_PROG];
        int old_n = c->n_prog, old_type[CODEC_MAX_PROG], old_vpid[CODEC_MAX_PROG], old_desc[CODEC_MAX_PROG];
        memcpy(old, c->prog, sizeof(old));
        for (int k = 0; k < old_n; ++k) {
            old_type[k] = codec_get(&c->r_type[k]); old_vpid[k] = codec_get(&c->r_vpid[k]); old_desc[k] = codec_get(&c->r_desc[k]);
        }
        int n = 0;
        for (int i = 8; i + 4 <= len - 4 && n < CODEC_MAX_PROG; i += 4) {
            uint16_t sid = (uint16_t)((sec[i] << 8) | sec[i + 1]);
            uint16_t pmt = (uint16_t)(((sec[i + 2] & 0x1F) << 8) | sec[i + 3]);
            if (sid == 0) continue;                                 // network PID
            CodecProg* p = &c->prog[n];
            int type = -1, vpid = 0, desc = 0, kept = 0;
            for (int k = 0; k < old_n; ++k)                         // a program that stays keeps its result
                if (old[k].sid == sid && old[k].pmt_pid == pmt) { *p = old[k]; type = old_type[k]; vpid = old_vpid[k]; desc = old_desc[k]; kept = 1; break; }
            if (!kept) { memset(p, 0, sizeof(*p)); p->sid = sid; p->pmt_pid = pmt; }
            codec_put(&c->r_sid[n], sid); codec_put(&c->r_type[n], type);
            codec_put(&c->r_vpid[n], vpid); codec_put(&c->r_desc[n], desc);
            n++;
        }
        c->n_prog = n;
        c->pat_crc = crc;
        codec_put(&c->r_n, n);
        return;
    }
    CodecProg* p = &c->prog[idx];
    if (sec[0] != 0x02 || (uint16_t)((sec[3] << 8) | sec[4]) != p->sid) return;
    if (p->pmt_crc && crc == p->pmt_crc) return;
    if (codec_crc32(sec, len) != 0) return;
    int pil = ((sec[10] & 0x0F) << 8) | sec[11];
    int i = 12 + pil, end = len - 4;
    int type = 0, vpid = 0, desc = 0;
    while (i + 5 <= end) {
        unsigned st = sec[i];
        int pid = ((sec[i + 1] & 0x1F) << 8) | sec[i + 2];
        int esl = ((sec[i + 3] & 0x0F) << 8) | sec[i + 4];
        if (i + 5 + esl > end) break;
        if (codec_of_stream_type(st) != VC_UNKNOWN) {               // the first video stream is the program's
            type = (int)st; vpid = pid;
            for (int d = i + 5; d + 2 <= i + 5 + esl; d += 2 + sec[d + 1]) {
                if (d + 2 + sec[d + 1] > i + 5 + esl) break;
                if (sec[d] == 0x05 && sec[d + 1] >= 4 && memcmp(&sec[d + 2], "HEVC", 4) == 0) desc |= 1;
                if (sec[d] == 0x38) desc |= 2;
            }
            break;
        }
        i += 5 + esl;
    }
    p->pmt_crc = crc;
    codec_put(&c->r_vpid[idx], vpid); codec_put(&c->r_desc[idx], desc); codec_put(&c->r_type[idx], type);
}

static inline void codec_sniff_bytes(CodecSniff* c, int idx, CodecSecAsm* a, const uint8_t* d, int n) {
    int i = 0;
    while (i < n && a->need > 0) {
        if (a->len < 3) {
            a->buf[a->len++] = d[i++];
            if (a->len == 3) {
                int tot = 3 + (((a->buf[1] & 0x0F) << 8) | a->buf[2]);
                if (tot > (int)sizeof(a->buf) || tot < 12) { a->need = 0; a->len = 0; return; }
                a->need = tot;
            }
            continue;
        }
        int k = a->need - a->len;
        if (k > n - i) k = n - i;
        memcpy(a->buf + a->len, d + i, (size_t)k);
        a->len += k; i += k;
        if (a->len == a->need) {
            codec_sniff_section(c, idx, a->buf, a->len);
            a->need = 0; a->len = 0;
            if (i < n && d[i] != 0xFF) a->need = 3;                 // another section in this packet
            if (idx < 0) return;                                    // the program list may have changed
        }
    }
}

// One 188-byte TS packet. Cheap for everything but PAT / PMT packets (a few PID compares).
static inline void codec_sniff_pkt(CodecSniff* c, const uint8_t* p) {
    if (p[0] != 0x47 || (p[1] & 0x80)) return;                      // sync, transport_error_indicator
    uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
    int idx = -2;
    if (pid == 0) idx = -1;
    else for (int k = 0; k < c->n_prog; ++k) if (c->prog[k].pmt_pid == pid) { idx = k; break; }
    if (idx == -2) return;
    CodecSecAsm* a = idx < 0 ? &c->pat : &c->prog[idx].as;
    int afc = (p[3] >> 4) & 3, off = 4;
    if (!(afc & 1)) return;
    if (afc == 3) off += 1 + p[4];
    if (off >= 188) return;
    const uint8_t* d = p + off;
    int n = 188 - off;
    if (p[1] & 0x40) {                                              // payload_unit_start: pointer field
        int ptr = d[0];
        if (1 + ptr > n) { a->need = 0; a->len = 0; return; }
        if (a->need > 0) codec_sniff_bytes(c, idx, a, d + 1, ptr);
        if (idx >= 0 && (idx >= c->n_prog || c->prog[idx].pmt_pid != pid)) return;
        a->need = 3; a->len = 0;
        codec_sniff_bytes(c, idx, a, d + 1 + ptr, n - 1 - ptr);
    } else if (a->need > 0) {
        codec_sniff_bytes(c, idx, a, d, n);
    }
}

// ---- results (any thread) -----------------------------------------------------------------------------
static inline int codec_of_result(int type) {
    return type < 0 ? VC_UNKNOWN : type == 0 ? VC_NONE : codec_of_stream_type((unsigned)type);
}

// The codec of the stream as a whole: the first program that has video (service 1 in mux mode).
// VC_UNKNOWN until a PMT was read; VC_NONE when every program read so far has no video.
static inline int codec_sniff_primary(const CodecSniff* c, int* vpid, int* stream_type) {
    int n = codec_get(&c->r_n), any_pmt = 0;
    if (vpid) *vpid = 0;
    if (stream_type) *stream_type = 0;
    for (int k = 0; k < n && k < CODEC_MAX_PROG; ++k) {
        int t = codec_get(&c->r_type[k]);
        if (t > 0) {
            if (vpid) *vpid = codec_get(&c->r_vpid[k]);
            if (stream_type) *stream_type = t;
            return codec_of_stream_type((unsigned)t);
        }
        if (t == 0) any_pmt = 1;
    }
    return any_pmt ? VC_NONE : VC_UNKNOWN;
}

// 1 when any program carries HEVC (receivers with only an H.264 decoder show no picture for it)
static inline int codec_sniff_any_hevc(const CodecSniff* c) {
    int n = codec_get(&c->r_n);
    for (int k = 0; k < n && k < CODEC_MAX_PROG; ++k)
        if (codec_get(&c->r_type[k]) == CODEC_ST_HEVC) return 1;
    return 0;
}

#endif // DVBT_CODEC_H
