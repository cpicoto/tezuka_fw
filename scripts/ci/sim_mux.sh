#!/usr/bin/env bash
# Offline repeater-multiplexer regression (Linux / WSL, needs gcc + ffmpeg + python3).
# Two synthetic sources (a 720p "RTMP-like" programme and a 640x360 5 fps "spectrum + IAX" programme) are
# muxed by sim/tb_mux at the 6 MHz QPSK 1/2 mux rate with clock offsets and network jitter; the output is
# checked against TR 101 290 limits by tools/ts_si_check.py and must list and decode both services.
#   SECS=60 scripts/ci/sim_mux.sh
set -u
R="$(cd "$(dirname "$0")/../.." && pwd)"; T="${TMPDIR:-/tmp}/sim_mux"; mkdir -p "$T"; cd "$R"
SECS="${SECS:-60}"; MUXRATE=4524064
fail=0; ok() { echo "PASS  $1"; }; bad() { echo "FAIL  $1"; fail=1; }

gcc -O2 -std=gnu11 -Wall -Wextra -Werror -Isw sim/tb_mux.c -o "$T/tb_mux" -lpthread -lm && ok "build tb_mux (host)" || bad "build tb_mux"
if command -v arm-linux-gnueabihf-gcc >/dev/null 2>&1; then
  arm-linux-gnueabihf-gcc -O2 -std=gnu11 -Wall -Wextra -Werror -Isw -fsyntax-only sim/tb_mux.c && ok "tb_mux ARM syntax" || bad "tb_mux ARM syntax"
fi

D=$((SECS + 5))
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=1280x720:rate=30" -f lavfi -i "sine=f=1000:r=48000" \
  -t $D -c:v libx264 -preset veryfast -tune zerolatency -b:v 2200k -maxrate 2200k -bufsize 1100k -g 30 -pix_fmt yuv420p \
  -c:a aac -b:a 128k -ac 2 -f mpegts -mpegts_service_id 1 "$T/rtmp_like.ts" && ok "make source 1 (720p30 H.264 + AAC)" || bad "make source 1"
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc=size=640x360:rate=5" -f lavfi -i "sine=f=440:r=48000" \
  -t $D -c:v libx264 -preset veryfast -b:v 300k -maxrate 300k -bufsize 300k -g 10 -pix_fmt yuv420p \
  -c:a aac -b:a 64k -ac 1 -f mpegts -mpegts_service_id 1 "$T/spectrum_iax.ts" && ok "make source 2 (360p5 H.264 + AAC mono)" || bad "make source 2"

"$T/tb_mux" $MUXRATE "$SECS" "$T/mux_out.ts" "$T/rtmp_like.ts@-40" "$T/spectrum_iax.ts@+60" -j 3 > "$T/tb_mux.log" 2>&1 \
  && ok "tb_mux ${SECS} s, sources at -40 / +60 ppm, 3 ms jitter" || { bad "tb_mux run"; tail -5 "$T/tb_mux.log"; }

# the checker's exit status decides (non-zero on a failed check, and on any crash or unreadable input)
if python3 tools/ts_si_check.py "$T/mux_out.ts" --muxrate $MUXRATE --json "$T/mux_check.json" > "$T/si.log" 2>&1; then
  si_rc=0; else si_rc=$?; fi
grep -E "^(PASS|FAIL)|== " "$T/si.log" | sed 's/^/  /'
if [ $si_rc = 0 ]; then ok "ts_si_check (TR 101 290 tables / CRC / CC / PCR)"
else bad "ts_si_check exit $si_rc (TR 101 290 tables / CRC / CC / PCR)"; tail -5 "$T/si.log"; fi

n=$(ffprobe -v error -show_entries program=program_id -of csv=p=0 "$T/mux_out.ts" | grep -oE "^[0-9]+" | sort -u | wc -l)
[ "$n" = 2 ] && ok "ffprobe: 2 programs" || bad "ffprobe: $n programs (want 2)"
for p in 435 436; do
  # the file ends mid-frame: decode all but the last second
  e=$(ffmpeg -hide_banner -v error -t $((SECS - 1)) -i "$T/mux_out.ts" -map "0:p:$p:v" -map "0:p:$p:a" -f null - 2>&1 | grep -vc "^$" || true)
  [ "$e" = 0 ] && ok "service $p decodes with 0 errors" || bad "service $p: $e decode errors"
done

# Default-audio switching: one service with three MP2 tracks (eng 400 Hz, spa 1 kHz, fra 2.5 kHz). Switching
# default_audio must re-list the PMT with that track first under a new version (receivers such as the HiDes
# IRDs play the first audio listed), within one PMT repetition, with every section's CRC valid.
python3 tools/pmt_timeline.py --self-test > "$T/pmt_selftest.log" 2>&1 \
  && ok "pmt_timeline self-test (section assembly across packets, mux audio classification)" \
  || { bad "pmt_timeline self-test"; cat "$T/pmt_selftest.log"; }
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=1280x720:rate=30000/1001" \
  -f lavfi -i "sine=f=400:r=48000" -f lavfi -i "sine=f=1000:r=48000" -f lavfi -i "sine=f=2500:r=48000" \
  -map 0:v -map 1:a -map 2:a -map 3:a -t 20 -c:v libx264 -preset veryfast -b:v 1800k -maxrate 1800k -bufsize 900k \
  -g 30 -bf 0 -pix_fmt yuv420p -c:a mp2 -b:a 128k -ac 2 -mpegts_service_id 1 -f mpegts "$T/three_audio.ts" \
  && ok "make source (H.264 + 3 MP2 tracks)" || bad "make three-audio source"
"$T/tb_mux" $MUXRATE 18 "$T/audio_sw.ts" "$T/three_audio.ts" -a 5=1 -a 10=2 -a 14=0 > "$T/audio_sw.log" 2>&1 \
  && ok "tb_mux 18 s, default_audio 0 -> 1 @5 s -> 2 @10 s -> 0 @14 s" || bad "tb_mux audio-switch run"
if python3 tools/pmt_timeline.py "$T/audio_sw.ts" --muxrate $MUXRATE --json > "$T/audio_sw.json"; then
  python3 - "$T/audio_sw.json" <<'PY' && ok "PMT re-lists the default audio first, new version per switch" || bad "default-audio PMT switching"
import json, sys
c = [x for x in json.load(open(sys.argv[1]))["changes"] if x["first_audio"]]
want = [(0.0, 0x642, "eng"), (5.0, 0x644, "spa"), (10.0, 0x645, "fra"), (14.0, 0x642, "eng")]
assert len(c) == len(want), [(x["t"], hex(x["first_audio"])) for x in c]
for x, (t, pid, lang) in zip(c, want):
    assert x["first_audio"] == pid and x["first_audio_lang"] == lang, x
    assert t <= x["t"] <= t + 0.2, ("switch too slow", t, x["t"])
    assert {e["pid"] for e in x["es"]} == {0x641, 0x642, 0x644, 0x645, 0x643}, x["es"]
vers = [x["version"] for x in c]
assert all(b == (a + 1) % 32 for a, b in zip(vers, vers[1:])), vers
for x in c:
    print(f"  t={x['t']:6.3f} s  v{x['version']}  first audio 0x{x['first_audio']:03X} {x['first_audio_lang']}")
PY
else bad "pmt_timeline (bad CRC or no PMT)"; fi

[ $fail = 0 ] && echo "=== MUX SIM: ALL PASSED ===" || echo "=== MUX SIM: FAILURES ==="
exit $fail
