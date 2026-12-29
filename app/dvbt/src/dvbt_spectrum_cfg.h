// dvbt_spectrum_cfg.h - settings of the spectrum picture service (dvbt_spectrum.c), shared with the receive
// daemon, whose /api/spectrum_service reads and writes them. doc/dvbt_spectrum_service.md
#ifndef DVBT_SPECTRUM_CFG_H
#define DVBT_SPECTRUM_CFG_H

#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPEC_CFG_FILE    "/boot/dvbt/spectrum.json"
#define SPEC_STATUS_FILE "/tmp/dvbt_spectrum.json"
#define SPEC_RX_FILE     "/tmp/dvbt_rx_state"      // "1" while a transport stream is received, "0" otherwise; kept by the receive daemon
#define SPEC_MAX_MARKERS 16

typedef struct { char label[16]; double mhz; uint32_t rgb; } SpecMarker;
typedef struct {
    int    enabled;
    char   name[33];            // the receiver's name; the service is "Receiver <name> Spectrum Analyzer"
    double low_mhz, high_mhz;   // 0 and 0: the received channel
    double top_db, bottom_db;
    double offset_db;           // added to the level; the default puts it near dBm, not calibrated
    double fps;                 // pictures with a new trace per second (the video itself has 25)
    int    kbps;                // video bit rate
    int    sweep;               // 1: retune in steps while nothing is received, for a plot wider than the channel
    char   host[64];
    int    port, program, pmt_pid, video_pid;
    int    n_markers;
    SpecMarker marker[SPEC_MAX_MARKERS];
} SpecCfg;

static inline void spec_cfg_default(SpecCfg* c) {
    memset(c, 0, sizeof(*c));
    c->top_db = -60; c->bottom_db = -150; c->offset_db = -176;
    c->fps = 2; c->kbps = 350;
    c->port = 5002; c->program = 100; c->pmt_pid = 4000; c->video_pid = 4001;
}

// ---- just enough JSON: objects, arrays, strings without \u, numbers, booleans -----------------------------
static inline const char* sj_ws(const char* p) { while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p; return p; }
// past the value at p, NULL when it is broken
static inline const char* sj_skip(const char* p) {
    p = sj_ws(p);
    if (*p == '"') {
        for (++p; *p && *p != '"'; ++p) if (*p == '\\' && *++p == '\0') return NULL;
        return *p ? p + 1 : NULL;
    }
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') { p = sj_skip(p); if (!p) return NULL; continue; }
            if (*p == '{' || *p == '[') depth++;
            else if ((*p == '}' || *p == ']') && --depth == 0) return p + 1;
            ++p;
        }
        return NULL;
    }
    const char* s = p;
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) ++p;
    return p > s ? p : NULL;
}
// the value of `key` in the object at p (its own keys only), NULL when it is not there
static inline const char* sj_get(const char* p, const char* key) {
    size_t n = strlen(key);
    p = sj_ws(p);
    if (*p != '{') return NULL;
    for (p = sj_ws(p + 1); *p == '"'; ) {
        const char *k = p + 1, *e = sj_skip(p);
        if (!e) return NULL;
        int hit = ((size_t)(e - 1 - k) == n && memcmp(k, key, n) == 0);
        p = sj_ws(e);
        if (*p != ':') return NULL;
        p = sj_ws(p + 1);
        if (hit) return p;
        p = sj_skip(p);
        if (!p) return NULL;
        p = sj_ws(p);
        if (*p == ',') p = sj_ws(p + 1);
    }
    return NULL;
}
// -1 wrong type, 0 not there, 1 read
static inline int sj_num(const char* o, const char* key, double* v) {
    const char* p = sj_get(o, key);
    char* e;
    if (!p) return 0;
    double d = strtod(p, &e);
    if (e == p || !isfinite(d)) return -1;
    *v = d;
    return 1;
}
static inline int sj_bool(const char* o, const char* key, int* v) {
    const char* p = sj_get(o, key);
    if (!p) return 0;
    if (strncmp(p, "true", 4) == 0) { *v = 1; return 1; }
    if (strncmp(p, "false", 5) == 0) { *v = 0; return 1; }
    return -1;
}
// Printable ASCII without " and \ only: the text goes into the picture, the service name and back into JSON
static inline int sj_str(const char* o, const char* key, char* v, size_t sz) {
    const char* p = sj_get(o, key);
    char t[128];
    size_t n = 0;
    if (!p) return 0;
    if (*p++ != '"') return -1;
    for (; *p != '"'; ++p) {
        if (*p < 0x20 || *p > 0x7E || *p == '\\' || n + 1 >= sz || n + 1 >= sizeof(t)) return -1;
        t[n++] = *p;
    }
    memcpy(v, t, n);
    v[n] = '\0';
    return 1;
}

#define SPEC_TRY(call, msg) do { if ((call) < 0) { snprintf(err, err_sz, "%s", msg); return -1; } } while (0)
#define SPEC_NEED(cond, msg) do { if (!(cond)) { snprintf(err, err_sz, "%s", msg); return -1; } } while (0)

static inline int spec_int(const char* b, const char* key, int* v, char* err, size_t err_sz) {
    double d;
    int r = sj_num(b, key, &d);
    if (r < 0 || (r > 0 && (d != floor(d) || d < 0 || d > 65535))) { snprintf(err, err_sz, "%s: a whole number", key); return -1; }
    if (r > 0) *v = (int)d;
    return 0;
}

// Change c by the keys that are in the JSON object b. 0 = ok; -1 = refused, c is unchanged, err says why
static inline int spec_cfg_apply(SpecCfg* c, const char* b, char* err, size_t err_sz) {
    SpecCfg n = *c;
    if (*sj_ws(b) != '{' || !sj_skip(b)) { snprintf(err, err_sz, "a JSON object is needed"); return -1; }
    SPEC_TRY(sj_bool(b, "enabled", &n.enabled), "enabled: true or false");
    SPEC_TRY(sj_bool(b, "sweep", &n.sweep), "sweep: true or false");
    SPEC_TRY(sj_str(b, "name", n.name, sizeof(n.name)), "name: up to 32 plain characters");
    SPEC_TRY(sj_num(b, "low_mhz", &n.low_mhz), "low_mhz: a number");
    SPEC_TRY(sj_num(b, "high_mhz", &n.high_mhz), "high_mhz: a number");
    SPEC_TRY(sj_num(b, "top_db", &n.top_db), "top_db: a number");
    SPEC_TRY(sj_num(b, "bottom_db", &n.bottom_db), "bottom_db: a number");
    SPEC_TRY(sj_num(b, "offset_db", &n.offset_db), "offset_db: a number");
    SPEC_TRY(sj_num(b, "fps", &n.fps), "fps: a number");
    SPEC_TRY(sj_str(b, "host", n.host, sizeof(n.host)), "host: an address");
    if (spec_int(b, "video_kbps", &n.kbps, err, err_sz) || spec_int(b, "port", &n.port, err, err_sz) ||
        spec_int(b, "program_number", &n.program, err, err_sz) || spec_int(b, "pmt_pid", &n.pmt_pid, err, err_sz) ||
        spec_int(b, "video_pid", &n.video_pid, err, err_sz)) return -1;
    const char* p = sj_get(b, "markers");
    if (p) {
        SPEC_NEED(*p == '[', "markers: a list");
        n.n_markers = 0;
        for (p = sj_ws(p + 1); *p && *p != ']'; ) {
            SpecMarker m = { "", 0, 0x40E070 };
            char col[8] = "";
            if (n.n_markers == SPEC_MAX_MARKERS) { snprintf(err, err_sz, "at most %d markers", SPEC_MAX_MARKERS); return -1; }
            if (*p != '{' || sj_str(p, "label", m.label, sizeof(m.label)) != 1 || sj_num(p, "freq_mhz", &m.mhz) != 1 ||
                m.mhz < 1 || m.mhz > 10000 || sj_str(p, "color", col, sizeof(col)) < 0) {
                snprintf(err, err_sz, "markers: each needs label (up to 15 characters) and freq_mhz; color is #rrggbb");
                return -1;
            }
            if (col[0]) {
                char* e;
                m.rgb = (uint32_t)strtoul(col + 1, &e, 16);
                SPEC_NEED(col[0] == '#' && strlen(col) == 7 && !*e, "marker color: #rrggbb");
            }
            n.marker[n.n_markers++] = m;
            p = sj_ws(sj_skip(p));
            if (*p == ',') p = sj_ws(p + 1);
        }
    }
    for (const char* h = n.host; *h; ++h)
        SPEC_NEED(isalnum((unsigned char)*h) || *h == '.' || *h == '-' || *h == ':', "host: an address or a host name");
    SPEC_NEED((n.low_mhz == 0 && n.high_mhz == 0) || (n.low_mhz >= 70 && n.high_mhz <= 6000 && n.high_mhz - n.low_mhz >= 0.5 &&
              n.high_mhz - n.low_mhz <= 60), "low_mhz and high_mhz: 70 to 6000, 0.5 to 60 MHz apart (both 0: the received channel)");
    SPEC_NEED(n.top_db - n.bottom_db >= 10 && n.top_db - n.bottom_db <= 200 && fabs(n.top_db) <= 300, "top_db and bottom_db: 10 to 200 dB apart");
    SPEC_NEED(fabs(n.offset_db) <= 400, "offset_db: -400 to 400");
    SPEC_NEED(n.fps >= 0.5 && n.fps <= 5, "fps: 0.5 to 5");
    SPEC_NEED(n.kbps >= 100 && n.kbps <= 2000, "video_kbps: 100 to 2000");
    SPEC_NEED(n.port >= 1, "port: 1 to 65535");
    SPEC_NEED(n.program >= 1, "program_number: 1 to 65535");
    SPEC_NEED(n.pmt_pid >= 32 && n.pmt_pid <= 8190 && n.video_pid >= 32 && n.video_pid <= 8190 && n.pmt_pid != n.video_pid,
              "pmt_pid and video_pid: two different PIDs from 32 to 8190");
    SPEC_NEED(!n.enabled || n.host[0], "host: the address of the repeater is needed");
    *c = n;
    return 0;
}

// The settings as JSON members, without the braces around them. Returns the length, 0 when it does not fit
static inline size_t spec_cfg_json(const SpecCfg* c, char* out, size_t sz) {
    size_t n = (size_t)snprintf(out, sz,
        "\"enabled\":%s,\"name\":\"%s\",\"low_mhz\":%.8g,\"high_mhz\":%.8g,\"top_db\":%.6g,\"bottom_db\":%.6g,\"offset_db\":%.6g,"
        "\"fps\":%.3g,\"video_kbps\":%d,\"sweep\":%s,\"host\":\"%s\",\"port\":%d,\"program_number\":%d,\"pmt_pid\":%d,\"video_pid\":%d,\"markers\":[",
        c->enabled ? "true" : "false", c->name, c->low_mhz, c->high_mhz, c->top_db, c->bottom_db, c->offset_db, c->fps, c->kbps,
        c->sweep ? "true" : "false", c->host, c->port, c->program, c->pmt_pid, c->video_pid);
    for (int i = 0; i < c->n_markers && n < sz; ++i)
        n += (size_t)snprintf(out + n, sz - n, "%s{\"label\":\"%s\",\"freq_mhz\":%.8g,\"color\":\"#%06x\"}", i ? "," : "",
                              c->marker[i].label, c->marker[i].mhz, (unsigned)c->marker[i].rgb);
    if (n < sz) n += (size_t)snprintf(out + n, sz - n, "]");
    return n < sz ? n : 0;
}

static inline const char* spec_env(const char* name, const char* other) {   // other places for the files: tests
    const char* e = getenv(name);
    return (e && e[0]) ? e : other;
}
static inline const char* spec_cfg_path(void) { return spec_env("DVBT_SPECTRUM_FILE", SPEC_CFG_FILE); }
static inline const char* spec_status_path(void) { return spec_env("DVBT_SPECTRUM_STATUS", SPEC_STATUS_FILE); }

// The saved settings, or the defaults. 0 = read, -1 = no valid file
static inline int spec_cfg_load(SpecCfg* c) {
    char b[4096], err[160];
    spec_cfg_default(c);
    FILE* f = fopen(spec_cfg_path(), "r");
    if (!f) return -1;
    size_t n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    b[n] = '\0';
    return spec_cfg_apply(c, b, err, sizeof(err));
}

#endif
