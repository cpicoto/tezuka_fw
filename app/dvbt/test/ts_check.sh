#!/bin/bash
# ts_check.py finds the faults it is there for, and none in a good stream. Needs ffmpeg with libx264 and python3.
cd "$(dirname "$0")" || exit 1
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
FF=${FFMPEG:-ffmpeg}; PY=${PYTHON:-python3}; fail=0
V="-c:v libx264 -preset veryfast -tune zerolatency -pix_fmt yuv420p -g 25 -b:v 500k"
bars="-f lavfi -i smptebars=size=320x180:rate=25"
"$FF" -v error -y $bars -f lavfi -i sine=frequency=1300:sample_rate=48000 -t 8 $V -c:a aac -b:a 48k -f mpegts "$T/good.ts"
"$FF" -v error -y $bars -f lavfi -i anullsrc=r=48000 -t 8 $V -c:a aac -b:a 48k -f mpegts "$T/silent.ts"
"$FF" -v error -y $bars -t 8 $V -f mpegts "$T/nosound.ts"
"$FF" -v error -y -f lavfi -i sine=frequency=1300:sample_rate=16000 -t 12 -c:a aac -b:a 10k -ac 1 -pat_period 1 -f mpegts "$T/narrow.ts"
"$FF" -v error -y $bars -f lavfi -i sine=frequency=1300:sample_rate=48000 -t 8 -af "volume=0:enable='between(t,3,3.6)'" $V -c:a aac -b:a 48k -f mpegts "$T/hole.ts"
"$PY" - "$T" <<'P'
import sys
t = sys.argv[1]
g = open(t + "/good.ts", "rb").read()
open(t + "/gap.ts", "wb").write(g[:188 * 300] + g[188 * 303:])
b = bytearray(g); b[188 * 301 + 1] |= 0x80; open(t + "/marked.ts", "wb").write(b)
b = bytearray(g)                                    # the PCR runs two seconds ahead
for o in range(0, len(b), 188):
    if b[o + 3] & 0x20 and b[o + 4] and b[o + 5] & 0x10:
        v = int.from_bytes(b[o + 6:o + 10], "big") + 90000
        b[o + 6:o + 10] = v.to_bytes(4, "big")
open(t + "/late.ts", "wb").write(b)
P = 188
pid = lambda o: (g[o + 1] & 31) << 8 | g[o + 2]
plain = [o for o in range(P * 300, len(g) - P, P) if pid(o) == 256 and g[o + 3] >> 4 == 1 and not g[o + 1] & 0x40]
o = plain[0]                                        # a packet sent twice is allowed, 16 packets less are not
open(t + "/twice.ts", "wb").write(g[:o + P] + g[o:])
open(t + "/thrice.ts", "wb").write(g[:o + P] + g[o:o + P] + g[o:])
b = bytearray(g[:o + P] + g[o:]); b[o + P + 100] ^= 255; open(t + "/samecount.ts", "wb").write(b)
def drop(keep):                                     # leave packets out, and count the others anew
    cc, out = {}, bytearray()
    for o in range(0, len(g) - P + 1, P):
        if keep(o):
            p = bytearray(g[o:o + P]); i = pid(o)
            if p[3] & 0x10:
                cc[i] = (cc.get(i, -1) + 1) % 16; p[3] = p[3] & 0xF0 | cc[i]
            out += p
    return bytes(out)
vid = [o for o in range(0, len(g) - P + 1, P) if pid(o) == 256]
def pcr(o): return g[o + 3] & 0x20 and g[o + 4] and g[o + 5] & 0x10
half = vid[len(vid) // 2]
open(t + "/still.ts", "wb").write(drop(lambda o: pid(o) != 256 or o < half or pcr(o) and not g[o + 1] & 0x40))
b = bytearray(g)                                    # no PTS at the pictures
for o in vid:
    if g[o + 1] & 0x40:
        at = o + 4 + (1 + g[o + 4] if g[o + 3] & 0x20 else 0)
        if g[at:at + 3] == b"\0\0\1":
            b[at + 7] &= 0x3F
open(t + "/nopts.ts", "wb").write(b)
b = bytearray(g); k = 0                             # every PCR is marked as a jump
for o in range(0, len(b) - P + 1, P):
    if pcr(o): b[o + 5] |= 0x80
open(t + "/jumps.ts", "wb").write(b)
P
want() {    # PASS|FAIL, text that must be there, file, options
    local w=$1 x=$2 f=$3 o; shift 3
    o=$("$PY" ts_check.py "$T/$f.ts" --ffmpeg "$FF" "$@")
    if [[ $o == "$w "* && $o == *"$x"* ]]; then echo "ok   $f $*"; else echo "FAIL $f $*: $o"; fail=1; fi
}
want PASS "0 gaps" good --tone 1300 --seconds 7
want FAIL "Hz tone in 0 of" good --tone 1000
want FAIL "s of sound" good --tone 1300 --seconds 20
want FAIL "gaps, 0 bad" gap --tone 1300
want FAIL "1 bad packets" marked --tone 1300
want FAIL "ms late" late --tone 1300
want FAIL "Hz tone in 0 of" silent
want FAIL "no sound" nosound
want PASS "0 gaps" twice --tone 1300
want FAIL "1 gaps" thrice --tone 1300
want FAIL "1 gaps" samecount --tone 1300
want FAIL "Hz tone in" hole --tone 1300
want FAIL "pictures for" still --tone 1300
want FAIL "no video PTS" nopts --tone 1300
want FAIL "no audio PTS" jumps --tone 1300
want FAIL "no picture" narrow --tone 1300
want PASS "0 gaps" narrow --tone 1300 --no-video --seconds 11
[ $fail = 0 ] && echo "ALL PASS" || { echo "SOME CHECKS FAILED"; exit 1; }
