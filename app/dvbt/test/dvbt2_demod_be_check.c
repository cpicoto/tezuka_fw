// Host check of dvbt2_demod_be.h: the word stream behind the hardware DVB-T2 back end
// (rtl/dvbt2_rx_be.v: P2 symbol records, FEC block records, frame records), as recorded from the
// Verilator chain bench (test/dvbt2_demod_be_rec.sh), through dvbt2_demod_be_push() in pieces of
// random size, as the receive daemon gets it from the DMA.
//
//   dvbt2_demod_be_check REC.u32 [REC2.u32 ...] --ref IN.ts [--frames N] [--junk N] [--changes N]
//                        [--cfg-changes N] [--cfg ppi,syms,fc,l1post,mod,cod,plpcells,ti ...]
//                        [--noflag N] [--flip M] [--unsupported N] [--out OUT.ts]
//
// Several recordings are played one after the other (a change of mode on the air). Checks:
//   - every byte given out is in whole packets that start with 0x47
//   - the output of each file occurs in --ref as one run: nothing lost or repeated inside a file
//   - at least --frames frames in all (default 1), no bad block, no packet CRC error, no FEC
//     block out of sequence
//   - --junk N: N random words before each file, and up to N between any two records of it, some
//     of them made to look like the first word of a FEC block record
//   - --changes N: mode changes that must have been seen; --cfg-changes N: times the hardware
//     configuration must have been given out (callback)
//   - --cfg: the configuration expected for each file, in file order (what the bench wrote to
//     the back end's inputs when it made the recording)
//   - --noflag N: every Nth FEC block record gets its "parity checks passed" bit cleared and
//     --flip M of its bits inverted (default 5, BCH corrects 12): the blocks must still decode,
//     and be counted (be_ldpc_fail, bch_corrected)
//   - --unsupported N: the first N recordings are of signals the hardware does not handle (P2
//     records only): the configuration must say so and nothing may come out of them
// Exit code 0 and "dvbt2_demod_be_check: passed" when all hold.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dvbt2_demod_be.h"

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

// the callback: what a driver would write to the hardware
static dvbt2_be_cfg_t seen[64];
static int n_seen;
static void on_config(void* user, const dvbt2_be_cfg_t* c) {
    (void)user;
    if (n_seen < 64) seen[n_seen] = *c;
    n_seen++;
    if (c->supported)
        printf("      configuration %d: cfg_ppi %u, cfg_data_symbols %u, cfg_fc %u, cfg_l1post_cells %u, cfg_mod %u, cfg_cod %u, "
               "cfg_plp_cells %u, cfg_ti %u, cfg_max_iter %u\n",
               n_seen, c->ppi, c->data_symbols, c->fc, c->l1post_cells, c->mod, c->cod, c->plp_cells, c->ti, c->max_iter);
    else
        printf("      configuration %d: not for the hardware (%s)\n", n_seen, c->reason);
}

// Length of the record at w[0] in a clean recording, 0 = not a record
static size_t record_len(const uint32_t* w, size_t left) {
    int len = dvbt2_demod_be_header(w[0]);
    if (len < 0) len = left > 1 ? 2 + ((int)(w[1] & 0x3fffu) + 31) / 32 : 0;
    return len > 0 && (size_t)len <= left ? (size_t)len : 0;
}

int main(int argc, char** argv) {
    const char *files[8], *ref_path = 0, *out_path = 0, *cfgs[8];
    int nfiles = 0, ncfgs = 0, want_frames = 1, junk = 0, want_changes = -1, want_cfg = -1, noflag = 0, flip = 5, unsupported = 0, fail = 0, i;
    long touched = 0, flipped = 0, junk_words = 0, fakes = 0;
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
        else if (!strcmp(argv[i], "--cfg-changes") && i + 1 < argc) want_cfg = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cfg") && i + 1 < argc) { if (ncfgs < 8) cfgs[ncfgs++] = argv[++i]; else i++; }
        else if (!strcmp(argv[i], "--noflag") && i + 1 < argc) noflag = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--flip") && i + 1 < argc) flip = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--unsupported") && i + 1 < argc) unsupported = atoi(argv[++i]);
        else if (argv[i][0] == '-' && argv[i][1] == '-') { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
        else if (nfiles < 8) files[nfiles++] = argv[i];
    }
    if (!nfiles || (!ref_path && unsupported < nfiles)) {
        fprintf(stderr, "usage: dvbt2_demod_be_check REC.u32 [...] --ref IN.ts [options], see the source\n");
        return 2;
    }
    ref = ref_path ? (uint8_t*)load(ref_path, &ref_n) : 0;
    out = (uint8_t*)malloc(out_cap);
    d = dvbt2_demod_open();
    if (!d || !out) { fprintf(stderr, "out of memory\n"); return 2; }
    s = dvbt2_demod_status(d);
    dvbt2_demod_be_enter(d, on_config, 0);
    for (i = 0; i < nfiles; i++) {
        size_t bytes = 0, n, m = 0, pos = 0, start = out_n, got, a;
        uint32_t *raw = (uint32_t*)load(files[i], &bytes), *w;
        uint32_t frames0 = s->frames;
        int k, seen0 = n_seen, nblk = 0;
        n = bytes / 4;
        // the stream as the DMA would carry it, with the junk and the damage asked for
        w = (uint32_t*)malloc(((size_t)junk * (n / 3 + 2) + n + 16) * 4);
        if (!w) return 2;
        for (k = 0; k < junk; k++) w[m++] = (rnd() << 8) ^ rnd();
        junk_words += junk;
        for (a = 0; a < n;) {
            size_t len = record_len(raw + a, n - a);
            if (!len) { printf("FAIL  file %d: word %zu of the recording starts no record (0x%08x)\n", i + 1, a, raw[a]); fail = 1; break; }
            memcpy(w + m, raw + a, len * 4);
            if (noflag > 0 && (raw[a] >> 20) == DVBT2_BE_MAGIC && ((raw[a] >> 18) & 3u) == 1u && ++nblk % noflag == 0) {
                int kbits = (int)(raw[a + 1] & 0x3fffu), e;
                w[m] &= ~(1u << 17);
                for (e = 0; e < flip; e++) {
                    // distinct bits: one in each of `flip` equal parts of the block
                    int bit = kbits / flip * e + (int)(rnd() % (uint32_t)(kbits / flip));
                    w[m + 2 + (size_t)(bit / 32)] ^= 1u << (8 * ((bit / 8) % 4) + 7 - (bit % 8));
                }
                touched++;
                flipped += flip;
            }
            m += len;
            a += len;
            if (junk > 0 && a < n && (rnd() & 1)) {
                int cnt = 1 + (int)(rnd() % (uint32_t)junk);
                for (k = 0; k < cnt; k++) w[m++] = (rnd() << 8) ^ rnd();
                junk_words += cnt;
                // a word that looks like the first of a FEC block record, right before a real record
                if ((rnd() % 3) == 0) { w[m++] = (DVBT2_BE_MAGIC << 20) | (1u << 18) | (rnd() & 0x3ffffu); junk_words++; fakes++; }
            }
        }
        free(raw);
        n = m;
        while (pos < n || 1) {
            size_t chunk = pos < n ? 1 + rnd() % 9000 : 0;
            if (chunk > n - pos) chunk = n - pos;
            got = dvbt2_demod_be_push(d, w + pos, chunk, ts, (size_t)188 * (1 + rnd() % 512));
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
        if (i < unsupported) {
            const dvbt2_be_cfg_t* c = dvbt2_demod_be_config(d);
            if (out_n > start) { printf("FAIL  file %d: %zu bytes came out of a signal the hardware does not handle\n", i + 1, out_n - start); fail = 1; }
            if (!c->valid || c->supported || s->be_supported || s->locked) { printf("FAIL  file %d: not reported as outside the hardware\n", i + 1); fail = 1; }
            else printf("ok    file %d: L1 decoded, reported as not for the hardware (%s), nothing given out\n", i + 1, c->reason);
        } else if (out_n > start) {
            long at = find(ref, ref_n, out + start, out_n - start);
            if (at < 0) { printf("FAIL  file %d: its %zu output bytes do not occur in %s\n", i + 1, out_n - start, ref_path); fail = 1; }
            else printf("ok    file %d: %u frames, %zu bytes, found in the reference at byte %ld\n", i + 1, s->frames - frames0, out_n - start, at);
        } else {
            printf("FAIL  file %d: no output\n", i + 1);
            fail = 1;
        }
        if (i < ncfgs) {
            // the configuration in force at the end of the file against the bench's
            const dvbt2_be_cfg_t* c = dvbt2_demod_be_config(d);
            char got_s[96];
            snprintf(got_s, sizeof got_s, "%u,%u,%u,%u,%u,%u,%u,%u", c->ppi, c->data_symbols, c->fc, c->l1post_cells, c->mod, c->cod, c->plp_cells, c->ti);
            if (!c->valid || !c->supported || strcmp(got_s, cfgs[i])) { printf("FAIL  file %d: configuration %s, the bench wrote %s\n", i + 1, got_s, cfgs[i]); fail = 1; }
            else printf("ok    file %d: configuration %s as the bench wrote it\n", i + 1, got_s);
        }
        if (n_seen == seen0 && i == 0) { printf("FAIL  file %d: no configuration was given out\n", i + 1); fail = 1; }
    }
    printf("status: locked %d, hardware mode %d, %u frames (%u bad, %u broken), L1 ok %u failed %u, %u mode changes, %u configurations,\n"
           "        %llu records (%llu P2, %llu frame), %llu stray words (%ld junk words put in, %ld of them like a block header),\n"
           "        %llu blocks (%llu bad, %llu LDPC failed, %llu overrun, %llu out of sequence, %llu dropped), %llu bits corrected by BCH,\n"
           "        %llu packets (%llu CRC errors), %.1f dB, %llu TS bytes out, %llu dropped\n",
           s->locked, s->be_supported, s->frames, s->frames_bad, s->frames_broken, s->l1_ok, s->l1_fail, s->mode_changes, s->be_cfg_changes,
           (unsigned long long)s->records, (unsigned long long)s->be_p2_records, (unsigned long long)s->be_frame_records,
           (unsigned long long)s->stray_words, junk_words, fakes, (unsigned long long)s->blocks, (unsigned long long)s->bad_blocks,
           (unsigned long long)s->be_ldpc_fail, (unsigned long long)s->be_overrun, (unsigned long long)s->be_seq_errors,
           (unsigned long long)s->be_dropped, (unsigned long long)s->bch_corrected, (unsigned long long)s->packets,
           (unsigned long long)s->crc_errors, (double)s->mer_db, (unsigned long long)s->ts_bytes, (unsigned long long)s->ts_dropped);
    if (unsupported < nfiles) {
        if ((int)s->frames < want_frames) { printf("FAIL  %u frames decoded, expected at least %d\n", s->frames, want_frames); fail = 1; }
        if (s->frames_bad || s->bad_blocks) { printf("FAIL  %u frames with bad blocks\n", s->frames_bad); fail = 1; }
        if (s->crc_errors || s->bad_headers) { printf("FAIL  %llu packet CRC errors, %llu bad BB headers\n", (unsigned long long)s->crc_errors, (unsigned long long)s->bad_headers); fail = 1; }
        if (s->be_seq_errors) { printf("FAIL  %llu FEC blocks out of sequence\n", (unsigned long long)s->be_seq_errors); fail = 1; }
        if (s->mer_db < 5.0f || s->mer_db > 60.0f) { printf("FAIL  MER %.1f dB from the frame records\n", (double)s->mer_db); fail = 1; }
    }
    if (junk > 0 && s->stray_words != (uint64_t)junk_words) { printf("FAIL  %llu stray words counted, %ld put in\n", (unsigned long long)s->stray_words, junk_words); fail = 1; }
    if (want_changes >= 0 && (int)s->mode_changes != want_changes) { printf("FAIL  %u mode changes, expected %d\n", s->mode_changes, want_changes); fail = 1; }
    if (want_cfg >= 0 && (n_seen != want_cfg || (int)s->be_cfg_changes != want_cfg)) { printf("FAIL  %d configurations given out, expected %d\n", n_seen, want_cfg); fail = 1; }
    if (noflag > 0) {
        // blocks dropped before a new configuration took may have been among the damaged ones
        if (s->be_ldpc_fail > (uint64_t)touched || s->be_ldpc_fail + s->be_dropped < (uint64_t)touched || s->be_ldpc_fail == 0) {
            printf("FAIL  %llu blocks counted as LDPC failed, %ld were marked\n", (unsigned long long)s->be_ldpc_fail, touched);
            fail = 1;
        }
        if (s->bch_corrected != s->be_ldpc_fail * (uint64_t)flip) {
            printf("FAIL  BCH corrected %llu bits, %llu marked blocks with %d wrong bits each went through\n", (unsigned long long)s->bch_corrected,
                   (unsigned long long)s->be_ldpc_fail, flip);
            fail = 1;
        }
        (void)flipped;
    }
    if (out_path) {
        FILE* fp = fopen(out_path, "wb");
        if (fp) { fwrite(out, 1, out_n, fp); fclose(fp); }
    }
    dvbt2_demod_close(d);
    free(out);
    free(ref);
    printf("dvbt2_demod_be_check: %s\n", fail ? "FAILED" : "passed");
    return fail;
}
