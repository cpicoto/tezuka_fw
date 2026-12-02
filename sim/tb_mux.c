// tb_mux.c - offline test of sw/dvbt_mux.h: N input TS files -> one CBR MPTS file
//
// usage: tb_mux <muxrate_bps> <seconds> <out.ts> <in.ts[@ppm]>... [-j jitter_ms] [-c src=kbps] [-d src]
//               [-a seconds=audio_index]...   (switch the default service's default audio at that time)
//
// Each input is paced by its own PCR (packet arrival times interpolated between PCRs, scaled by
// 1 + ppm * 1e-6 to emulate a different sender clock), plus uniform network jitter. Output packet k goes
// out at k * 1504 / muxrate seconds. An input that ends simply stops (its service turns "not running").
// Build: cc -O2 -Wall -Wextra -Isw sim/tb_mux.c -o tb_mux -lpthread -lm
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dvbt_mux.h"

typedef struct {
    uint8_t* data;
    long     n;
    double*  t_ns;
    long     next;
} Input;

static int load_input(const char* path, double ppm, Input* in) {
    FILE* f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    in->data = (uint8_t*)malloc((size_t)sz);
    if (!in->data || fread(in->data, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return -1; }
    fclose(f);
    in->n = sz / 188;
    in->t_ns = (double*)calloc((size_t)in->n, sizeof(double));
    // PCR samples on the first PCR PID
    int pcr_pid = -1;
    long* idx = (long*)malloc(sizeof(long) * (size_t)in->n);
    double* pv = (double*)malloc(sizeof(double) * (size_t)in->n);
    long np = 0;
    for (long k = 0; k < in->n; ++k) {
        const uint8_t* p = in->data + 188 * k;
        uint64_t pcr;
        if (p[0] != 0x47 || !mux_pcr_get(p, &pcr)) continue;
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        if (pcr_pid < 0) pcr_pid = pid;
        if (pid != pcr_pid) continue;
        idx[np] = k; pv[np] = (double)pcr / 27e6; np++;
    }
    if (np < 2) { fprintf(stderr, "%s: fewer than 2 PCRs\n", path); return -1; }
    double scale = 1.0 + ppm * 1e-6;
    long a = 0;                                       // PCR interval containing / nearest to k (k only grows)
    for (long k = 0; k < in->n; ++k) {
        while (a + 2 < np && idx[a + 1] <= k) a++;
        double t = pv[a] + (pv[a + 1] - pv[a]) * (double)(k - idx[a]) / (double)(idx[a + 1] - idx[a]);
        in->t_ns[k] = (t - pv[0]) * 1e9 * scale;
    }
    free(idx); free(pv);
    in->next = 0;
    fprintf(stderr, "[tb_mux] %s: %ld packets, %.2f s, PCR PID 0x%X, clock %+.0f ppm\n",
            path, in->n, in->t_ns[in->n - 1] / 1e9, pcr_pid, ppm);
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s <muxrate_bps> <seconds> <out.ts> <in.ts[@ppm]>... [-j ms] [-c src=kbps] [-d src]\n", argv[0]);
        return 2;
    }
    int muxrate = atoi(argv[1]);
    double secs = atof(argv[2]);
    const char* outp = argv[3];
    Input in[MUX_MAX_SRC];
    int n_in = 0;
    double jitter_ms = 2.0;
    int caps[MUX_MAX_SRC] = {0};
    int def_src = 0;
    double sw_t[16];                              // -a <seconds>=<audio index>: switch default_audio then
    int sw_a[16], n_sw = 0;
    for (int a = 4; a < argc; ++a) {
        if (!strcmp(argv[a], "-j") && a + 1 < argc) { jitter_ms = atof(argv[++a]); continue; }
        if (!strcmp(argv[a], "-a") && a + 1 < argc) {
            double t = 0; int idx = 0;
            if (sscanf(argv[++a], "%lf=%d", &t, &idx) == 2 && n_sw < 16) { sw_t[n_sw] = t; sw_a[n_sw++] = idx; }
            continue;
        }
        if (!strcmp(argv[a], "-c") && a + 1 < argc) { int s = 0, k = 0; if (sscanf(argv[++a], "%d=%d", &s, &k) == 2 && s >= 0 && s < MUX_MAX_SRC) caps[s] = k; continue; }
        if (!strcmp(argv[a], "-d") && a + 1 < argc) { def_src = atoi(argv[++a]); continue; }
        if (n_in >= MUX_MAX_SRC) break;
        char path[512];
        double ppm = 0;
        snprintf(path, sizeof(path), "%s", argv[a]);
        char* at = strrchr(path, '@');
        if (at) { ppm = atof(at + 1); *at = 0; }
        if (load_input(path, ppm, &in[n_in]) != 0) return 1;
        n_in++;
    }
    static Mux m;
    mux_init(&m);
    m.n_src = n_in;
    m.muxrate_bps = muxrate;
    m.default_src = def_src;
    m.dv.freq_hz = 1255000000U; m.dv.bw_mhz = 6.0; m.dv.mod_code = 0; m.dv.fec_code = 0; m.dv.gi_sel = 0;
    snprintf(m.callsign, sizeof(m.callsign), "AD7NP");
    const char* labels[2] = {"RTMP", "IAX"};
    for (int i = 0; i < n_in; ++i) {
        MuxSource* s = &m.src[i];
        s->enabled = 1;
        snprintf(s->kind, sizeof(s->kind), "file");
        snprintf(s->audio_lang[0], sizeof(s->audio_lang[0]), "eng");
        snprintf(s->audio_label[0], sizeof(s->audio_label[0]), "%s", labels[i < 2 ? i : 1]);
        if (i == 0) {                             // extra audio tracks on the main service (-a tests)
            snprintf(s->audio_lang[1], sizeof(s->audio_lang[1]), "spa");
            snprintf(s->audio_lang[2], sizeof(s->audio_lang[2]), "fra");
        }
        s->cap_kbps = caps[i];
    }
    FILE* fo = fopen(outp, "wb");
    if (!fo) { perror(outp); return 1; }
    const double T = 1504.0e9 / (double)muxrate;
    const long slots = (long)(secs * 1e9 / T);
    const time_t epoch = 1795780800;              // 2026-11-27 08:00:00 UTC
    srand(12345);
    double last_push[MUX_MAX_SRC] = {0};
    double next_ta[MUX_MAX_SRC];                  // jittered arrival of in[i].next, drawn once per packet
    int    have_ta[MUX_MAX_SRC] = {0};
    int sw_done = 0;
    for (long k = 0; k < slots; ++k) {
        int64_t t_slot = (int64_t)((double)k * T);
        while (sw_done < n_sw && (double)t_slot >= sw_t[sw_done] * 1e9) {
            pthread_mutex_lock(&m.lock);
            m.default_audio = sw_a[sw_done];
            pthread_mutex_unlock(&m.lock);
            fprintf(stderr, "t=%.3f s: default_audio=%d\n", sw_t[sw_done], sw_a[sw_done]);
            sw_done++;
        }
        for (int i = 0; i < n_in; ++i) {
            while (in[i].next < in[i].n) {
                if (!have_ta[i]) {
                    next_ta[i] = in[i].t_ns[in[i].next] + jitter_ms * 1e6 * ((double)rand() / RAND_MAX);
                    if (next_ta[i] < last_push[i]) next_ta[i] = last_push[i];   // in-order delivery
                    have_ta[i] = 1;
                }
                double ta = next_ta[i];
                if (ta > (double)t_slot) break;
                have_ta[i] = 0;
                last_push[i] = ta;
                mux_source_push(&m, i, in[i].data + 188 * in[i].next, 1, (int64_t)ta);
                in[i].next++;
            }
        }
        uint8_t out[188];
        mux_next(&m, out, t_slot, epoch + (time_t)(t_slot / 1000000000LL));
        fwrite(out, 1, 188, fo);
    }
    fclose(fo);
    static char js[16384];
    mux_status_json(&m, js, sizeof(js));
    printf("%s\n", js);
    return 0;
}
