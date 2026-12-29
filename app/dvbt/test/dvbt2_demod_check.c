// Host check of dvbt2_demod.h: the word stream of the FPGA T2 receive front end, as recorded
// by the Verilator bench (fpga/dvbt/sim/tb_t2_rx_core --rec), through dvbt2_demod_push() in
// pieces of random size, as the receive daemon will get it from the DMA.
//
//   dvbt2_demod_check REC.u32 [REC2.u32 ...] --ref IN.ts [--frames N] [--junk N] [--changes N]
//                     [--threads N] [--out OUT.ts]
//
// Several record files are played one after the other (a change of mode on the air). Checks:
//   - every byte given out is in whole packets that start with 0x47
//   - the output of each file occurs in --ref as one run (after the packets of its first frame
//     boundary), i.e. nothing is lost or repeated inside a file
//   - at least --frames frames decoded in all (default 1), none with a bad block
//   - --junk N puts N random words between the files (and before the first)
//   - --changes N: the number of mode changes that must have been seen (default: not checked)
// Exit code 0 and "dvbt2_demod_check: passed" when all hold.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dvbt2_demod.h"

static uint32_t rnd_state = 12345;
static uint32_t rnd(void) {
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return rnd_state >> 8;
}

static void* load(const char* path, size_t* n) {
    FILE* fp = fopen(path, "rb");
    long len;
    void* p;
    if (!fp) { fprintf(stderr, "cannot open %s\n", path); exit(2); }
    fseek(fp, 0, SEEK_END);
    len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    p = malloc((size_t)len + 1);
    if (!p || fread(p, 1, (size_t)len, fp) != (size_t)len) { fprintf(stderr, "cannot read %s\n", path); exit(2); }
    fclose(fp);
    *n = (size_t)len;
    return p;
}

// first occurrence of needle in hay, or -1
static long find(const uint8_t* hay, size_t hn, const uint8_t* needle, size_t nn) {
    size_t i;
    if (nn == 0 || nn > hn) return -1;
    for (i = 0; i + nn <= hn; i++)
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nn) == 0) return (long)i;
    return -1;
}

int main(int argc, char** argv) {
    const char *files[8], *ref_path = 0, *out_path = 0;
    int nfiles = 0, want_frames = 1, junk = 0, want_changes = -1, fail = 0, threads = 0, i;
    uint8_t *ref, *out;
    size_t ref_n = 0, out_n = 0, out_cap = 1 << 20;
    dvbt2_demod_t* d;
    const dvbt2_demod_status_t* s;
    static uint8_t ts[188 * 512];
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--ref") && i + 1 < argc) ref_path = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out_path = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) want_frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--junk") && i + 1 < argc) junk = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--changes") && i + 1 < argc) want_changes = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) threads = atoi(argv[++i]);
        else if (nfiles < 8) files[nfiles++] = argv[i];
    }
    if (!nfiles || !ref_path) {
        fprintf(stderr, "usage: dvbt2_demod_check REC.u32 [...] --ref IN.ts [--frames N] [--junk N] [--changes N] [--out OUT.ts]\n");
        return 2;
    }
    ref = (uint8_t*)load(ref_path, &ref_n);
    out = (uint8_t*)malloc(out_cap);
    d = dvbt2_demod_open();
    if (!d || !out) { fprintf(stderr, "out of memory\n"); return 2; }
    s = dvbt2_demod_status(d);
    if (threads > 0) dvbt2_demod_set_threads(d, threads);
    for (i = 0; i < nfiles; i++) {
        size_t bytes = 0, n, pos = 0, start = out_n, got;
        uint32_t* w = (uint32_t*)load(files[i], &bytes);
        uint32_t frames0 = s->frames;
        int k;
        n = bytes / 4;
        for (k = 0; k < junk; k++) {
            uint32_t j = (rnd() << 8) ^ rnd();
            got = dvbt2_demod_push(d, &j, 1, ts, sizeof ts);
            if (got) { printf("FAIL  %zu bytes came out of random words\n", got); fail = 1; }
        }
        while (pos < n || 1) {
            size_t chunk = pos < n ? 1 + rnd() % 9000 : 0;
            if (chunk > n - pos) chunk = n - pos;
            got = dvbt2_demod_push(d, w + pos, chunk, ts, (size_t)188 * (1 + rnd() % 512));
            pos += chunk;
            if (got % 188) { printf("FAIL  %zu bytes given out: not whole packets\n", got); fail = 1; }
            if (out_n + got > out_cap) {
                while (out_n + got > out_cap) out_cap *= 2;
                out = (uint8_t*)realloc(out, out_cap);
                if (!out) return 2;
            }
            memcpy(out + out_n, ts, got);
            out_n += got;
            if (pos >= n && got == 0) break;
        }
        free(w);
        for (n = start; n < out_n; n += 188)
            if (out[n] != 0x47) { printf("FAIL  file %d: packet at output byte %zu does not start with 0x47\n", i + 1, n); fail = 1; break; }
        if (out_n > start) {
            long at = find(ref, ref_n, out + start, out_n - start);
            if (at < 0) { printf("FAIL  file %d: its %zu output bytes do not occur in %s\n", i + 1, out_n - start, ref_path); fail = 1; }
            else printf("ok    file %d: %u frames, %zu bytes, found in the reference at byte %ld\n", i + 1, s->frames - frames0, out_n - start, at);
        } else {
            printf("FAIL  file %d: no output\n", i + 1);
            fail = 1;
        }
    }
    printf("status: locked %d, %u frames (%u bad, %u broken), L1 ok %u failed %u, %u mode changes, %llu records, %llu stray words,\n"
           "        %llu blocks (%llu bad), %llu packets (%llu CRC errors), %.1f dB, %llu TS bytes out, %llu dropped\n",
           s->locked, s->frames, s->frames_bad, s->frames_broken, s->l1_ok, s->l1_fail, s->mode_changes,
           (unsigned long long)s->records, (unsigned long long)s->stray_words, (unsigned long long)s->blocks,
           (unsigned long long)s->bad_blocks, (unsigned long long)s->packets, (unsigned long long)s->crc_errors,
           (double)s->mer_db, (unsigned long long)s->ts_bytes, (unsigned long long)s->ts_dropped);
    if ((int)s->frames < want_frames) { printf("FAIL  %u frames decoded, expected at least %d\n", s->frames, want_frames); fail = 1; }
    if (s->frames_bad || s->bad_blocks) { printf("FAIL  %u frames with bad blocks\n", s->frames_bad); fail = 1; }
    if (want_changes >= 0 && (int)s->mode_changes != want_changes) { printf("FAIL  %u mode changes, expected %d\n", s->mode_changes, want_changes); fail = 1; }
    if (out_path) {
        FILE* fp = fopen(out_path, "wb");
        if (fp) { fwrite(out, 1, out_n, fp); fclose(fp); }
    }
    dvbt2_demod_close(d);
    free(out);
    free(ref);
    printf("dvbt2_demod_check: %s\n", fail ? "FAILED" : "passed");
    return fail;
}
