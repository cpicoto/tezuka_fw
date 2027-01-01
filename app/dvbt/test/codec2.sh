#!/bin/bash
# dvbt_c2enc with the real codec: files, a program that talks over the network, and the way through the multiplexer
# at 12.5 kHz. Needs a build of https://github.com/drowe67/codec2 (checked with 1.2.0, as in Buildroot, and 2.0.0):
#   cmake -S codec2 -B build && cmake --build build
#   test/codec2.sh <codec2 source> <its build directory>
# The frames in the stream must be those of the library's own c2enc.
cd "$(dirname "$0")/.." || exit 1
S=$1; B=$2; T=$(mktemp -d); fail=0
[ -x "$B/src/c2enc" ] || { echo "usage: $0 <codec2 source> <build directory>"; exit 2; }
trap 'kill $P 2>/dev/null; rm -rf "$T"' EXIT
mkdir -p "$T/codec2" && cp "$S/src/codec2.h" "$B/codec2/version.h" "$T/codec2/"
lib=$(ls "$B"/src/libcodec2.a "$B"/src/libcodec2.so 2> /dev/null | head -n 1)
${CC:-gcc} -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -I"$T" -o "$T/dvbt_c2enc" src/dvbt_c2enc.c "$lib" -Wl,-rpath,"$B/src" -lm || exit 1
make -s tb_c2ts || exit 1
py() { python3 test/codec2_check.py "$@" || fail=1; }
head -c 47000 "$S/raw/hts1a.raw" > "$T/1.raw"               # 2.9375 s: no whole number of frames
cp "$S/raw/hts2a.raw" "$T/2.raw" || exit 1
for m in 3200 2400 1600 1400 1300 1200 700C; do
    for i in 1 2; do "$B/src/c2enc" $m "$T/$i.raw" "$T/$i.bit" 2> /dev/null; done
    "$T/dvbt_c2enc" -t "$T/o.ts" -m $m -c W1AW_TEST "$T/1.raw" "$T/2.raw" || fail=1
    py read "$T/o.ts" $m W1AW_TEST "$T/1.bit" "$T/2.bit"
    ./tb_c2ts "$T/o.ts" "$T/air.ts" || fail=1
    py read "$T/air.ts" $m W1AW_TEST "$T/1.bit" "$T/2.bit"
done
python3 - "$T" <<'P'
import sys, wave
d = sys.argv[1]
for name, rate in (("ok", 8000), ("bad", 16000)):
    w = wave.open("%s/%s.wav" % (d, name), "wb"); w.setparams((1, 2, rate, 0, "NONE", "")); w.writeframes(open(d + "/1.raw", "rb").read()); w.close()
P
"$T/dvbt_c2enc" -t "$T/w.ts" -c K1ABC "$T/ok.wav" && "$T/dvbt_c2enc" -t "$T/r.ts" -c K1ABC "$T/1.raw" && cmp "$T/w.ts" "$T/r.ts" && echo "PASS  a WAV file is read as its samples" || { echo "FAIL  WAV"; fail=1; }
"$T/dvbt_c2enc" -t "$T/b.ts" "$T/bad.wav" 2> /dev/null && { echo "FAIL  16 kHz taken"; fail=1; } || echo "PASS  a WAV file of 16 kHz is refused"
"$T/dvbt_c2enc" -p 25651 -o 25652 -s "$T" -l 2 & P=$!
sleep 0.3
py live 25651 "$T/codec2.sock" 25652 "$T/live.ts" "$T/1.raw"
kill -0 $P || fail=1
kill $P; wait $P 2> /dev/null
if [ "$(id -u)" = 0 ]; then test/codec2_api.sh "$T/dvbt_c2enc" "$T/1.raw" || fail=1; else echo "SKIP  the transmit daemon: needs root"; fi
[ $fail = 0 ] && echo "ALL PASS" || echo "FAILED"
exit $fail
