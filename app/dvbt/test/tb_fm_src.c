// dvbt_fm.h with a real ffmpeg at the speed of the signal: a transport stream in, line records out.
//   tb_fm_src FFMPEG FILE.ts BIT_RATE [-pal] [-gap] [-big] [-silent] [-ppm N] [-tone] [-raw FILE]
// The pictures of the file (test/fm_src.sh) carry their number as grey level, 40 + number mod 150, and a white one
// with 1 kHz sound for its first 100 ms once per 30 (PAL 25) pictures. Checked: order and number of the pictures,
// repeated and left out ones, sound against picture, and the format of the records.
#include "../src/dvbt_fm.h"

// -tone: 1 kHz all the time; the sound must have no step, also where pictures are left out.
#include <math.h>
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("  FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(int argc, char** argv) {
    int pal = 0, gap = 0, big = 0, silent = 0, tone = 0;
    double ppm = 0.0;
    FILE* raw = NULL;
    if (argc < 4) return 2;
    for (int i = 4; i < argc; ++i) {
        if (!strcmp(argv[i], "-pal")) pal = 1; else if (!strcmp(argv[i], "-gap")) gap = 1; else if (!strcmp(argv[i], "-big")) big = 1;
        else if (!strcmp(argv[i], "-silent")) silent = 1; else if (!strcmp(argv[i], "-tone")) tone = silent = 1; else if (!strcmp(argv[i], "-ppm")) ppm = atof(argv[++i]);
        else if (!strcmp(argv[i], "-raw")) raw = fopen(argv[++i], "wb");
    }
    signal(SIGPIPE, SIG_IGN);
    FILE* f = fopen(argv[2], "rb");
    if (!f) return 2;
    const double bps = atof(argv[3]) * (1.0 + ppm * 1e-6), fps = pal ? 25.0 : 30000.0 / 1001.0;
    const int per = pal ? 25 : 30, h = pal ? 576 : 480;
    static FmSrc s;
    if (fm_src_open(&s, argv[1], pal) != 0) return 2;
    uint32_t* w = malloc(fm_field_words(pal) * 4u);
    double t0 = fm_now(), t_key = 0.0, t_gap = 0.0, t_end = 0.0;
    uint64_t sent = 0, fields = 0, audio = 0, wrong_row = 0, order = 0, jumps = 0, shown = 0, flashes = 0;
    int last = -1, state = FM_WAIT;
    double flash_at = -1.0, beep_at = -1.0, quiet_since = 0.0, worst = 0.0, sum = 0.0;
    int n_sync = 0, prev_white = 0;
    double q1 = 0, q2 = 0, step = 0, step_at = 0;
    for (;;) {
        double t = fm_now();
        if (gap && !t_gap && sent * 1504.0 / bps > 5.0) t_gap = t;           // 1 s without input
        double pause = t_gap ? (t - t_gap < 1.0 ? t - t_gap : 1.0) : 0.0;
        while (!t_end && sent * 1504.0 / bps < t - t0 - pause) {
            uint8_t p[188];
            if (fread(p, 1, 188, f) != 188) { t_end = t; break; }
            fm_src_push(&s, p);
            sent++;
        }
        fm_src_pump(&s);
        if (!t_key) {
            state = fm_src_state(&s);
            if (state == FM_TOO_BIG || t_end) break;
            if (state == FM_READY) { t_key = t; printf("  first pictures after %.2f s\n", t - t0); }
        }
        if (t_end && t > t_end) break;
        if (t_key && t >= t_key + fields / (2.0 * fps)) {
            fm_src_field(&s, w);
            const int fld = (int)(fields & 1);
            double y = 0;
            for (int i = 0; i < h / 2; ++i) {
                const uint32_t* r = w + i * FMTX_REC_WORDS;
                const int n = (int)(r[0] >> 12 & 15);
                if (r[0] >> 16 != FMTX_REC_SYNC || (int)(r[0] & 0xFFF) != 2 * i + fld || n > FMTX_REC_AUDIO) wrong_row++;
                const int16_t* a = (const int16_t*)(r + 1);
                for (int k = 0; k < n; ++k, ++audio) {
                    const double ta = (double)audio / 48000.0;
                    const double d = fabs(a[k] - 2 * cos(6.283185307179586 / 48) * q1 + q2);      // 0 for a steady tone
                    if (ta > 0.2 && d > step) { step = d; step_at = ta; }
                    q2 = q1; q1 = a[k];
                    if (abs(a[k]) > 3000) {
                        if (ta - quiet_since > 0.3 && flash_at > -1.0) beep_at = ta;
                        quiet_since = ta;
                    }
                }
                y += ((const uint8_t*)(r + 3))[360];
            }
            y /= h / 2;
            if (!fld) {
                const double tv = (double)(fields / 2) / fps;
                int white = y > 220;
                if (white && !prev_white) { flash_at = tv; flashes++; }
                prev_white = white;
                if (!white) {
                    int num = (int)(y + 0.5) - 40;                          // 0..149, or a white one between two
                    if (last >= 0) {
                        int d = (num - last + 150) % 150;
                        if (d > 75) order++; else if (d > (ppm > 1000.0 ? 3 : 2)) jumps++;       // 1 = the next, 2 = over a white one or one left out
                    }
                    last = num;
                }
                shown++;
            }
            fields++;
            if (fld && beep_at >= 0.0 && flash_at >= 0.0 && fabs(beep_at - flash_at) < 0.5) {
                double d = beep_at - flash_at;
                sum += d; n_sync++;
                if (fabs(d) > fabs(worst)) worst = d;
                beep_at = -1.0;
            }
            if (raw) fwrite(w, 4, fm_field_words(pal), raw);
            continue;
        }
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    printf("  %llu pictures shown, %llu decoded, %llu repeated, %llu left out, %llu decoder starts, %llu packets dropped, input %dx%d\n",
           (unsigned long long)shown, (unsigned long long)s.n_pics, (unsigned long long)s.n_repeat, (unsigned long long)s.n_skip,
           (unsigned long long)s.n_starts, (unsigned long long)s.ts_drops, s.in_w, s.in_h);
    if (big) {
        CHECK(state == FM_TOO_BIG, "a picture that is too large was not refused");
    } else {
        CHECK(t_key > 0.0 && t_key - t0 < 2.5, "first picture late or missing");
        CHECK(shown > 100, "too few pictures");
        CHECK(!wrong_row, "%llu bad records", (unsigned long long)wrong_row);
        CHECK(!order, "%llu pictures out of order", (unsigned long long)order);
        CHECK(jumps <= (gap ? 1u : 0u), "%llu jumps", (unsigned long long)jumps);
        CHECK(gap ? s.n_repeat >= 15 && s.n_repeat <= 45 : s.n_repeat <= 2, "repeated pictures");
        CHECK(s.n_starts == 1 && !s.ts_drops, "decoder restarted or input lost");
        CHECK(audio == fm_audio_at(pal, shown) || audio == fm_audio_at(pal, shown) - (fm_audio_at(pal, shown) - fm_audio_at(pal, shown - 1)) / 2 - 1 ||
              fields & 1, "sound samples %llu", (unsigned long long)audio);
        if (!silent) {
            printf("  sound against picture: %d marks of %llu, mean %+.1f ms, worst %+.1f ms\n", n_sync, (unsigned long long)flashes, n_sync ? 1e3 * sum / n_sync : 0.0, 1e3 * worst);
            CHECK(n_sync >= 3 && n_sync + 2 >= (int)flashes, "sound marks missing");
            CHECK(fabs(worst) < 0.045, "sound out of step");
        }
        if (tone) {
            printf("  tone: largest step %.0f at %.2f s of %.1f s\n", step, step_at, (double)audio / 48000.0);
            CHECK(step < 600, "a click in the sound");       // a fade over 5 ms gives 300, a hard step 20000 or more
            CHECK(ppm < 1000.0 || s.n_skip >= 3, "no pictures left out: nothing tested");
        }
        (void)per;
    }
    fm_src_close(&s);
    printf("%s\n", fails ? "FAIL" : "PASS");
    return fails != 0;
}
