#!/bin/bash
# The decoder in front of the FM ATV transmitter (src/dvbt_fm.h) with a real ffmpeg: NTSC and PAL, H.264 and MPEG-2,
# without sound, smaller pictures, a pause in the input, pictures that are too large, a sender with another clock.
# Needs ffmpeg with libx264. Use: make tb_fm_src && test/fm_src.sh
cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
FF=${FFMPEG:-$(command -v ffmpeg)}; fail=0
make_ts() {   # NAME SIZE RATE PER_FLASH SECONDS SOUND VIDEO_OPTIONS
    local n=$1 s=$2 r=$3 p=$4 t=$5 a=$6; shift 6
    local snd=(); [ "$a" = 1 ] && snd=(-map 1:a -c:a aac -b:a 128k)
    "$FF" -v error -y -f lavfi -i "color=black:s=32x32:r=$r,format=yuv420p,geq=lum='if(lt(mod(N,$p),1),235,40+mod(N,150))':cb=128:cr=128,scale=$s:flags=neighbor" \
        -f lavfi -i "aevalsrc='0.5*sin(6283.185*t)*lt(mod(t,$p/($r)),0.1)':s=48000" -t "$t" -map 0:v "${snd[@]}" "$@" -pix_fmt yuv420p \
        -f mpegts -muxrate 3000000 -pcr_period 20 "$T/$n.ts" || echo "FAIL making $n"
}
X="-c:v libx264 -profile:v main -bf 0 -g 30 -b:v 1500k -maxrate 1500k -bufsize 750k -preset veryfast"
N=30000/1001
make_ts ntsc 720x480 $N 30 9 1 $X &
make_ts mute 720x480 $N 30 6 0 $X &
make_ts pal 720x576 25 25 9 1 $X &
make_ts mpeg2 720x480 $N 30 7 1 -c:v mpeg2video -b:v 2000k -maxrate 2000k -bufsize 1000k -g 15 -bf 0 &
make_ts small 352x240 $N 30 7 1 $X &
make_ts hd 1280x720 30 30 4 1 $X &
"$FF" -v error -y -f lavfi -i "color=gray:s=720x480:r=$N" -f lavfi -i "aevalsrc='0.5*sin(6283.185307*t)':s=48000" -t 22 -map 0:v -map 1:a -c:a mp2 -b:a 192k $X -pix_fmt yuv420p \
    -f mpegts -muxrate 3000000 -pcr_period 20 "$T/tone.ts" &
wait
run() { local n=$1; shift; { echo "== $n: $*"; ./tb_fm_src "$FF" "$T/$1.ts" 3000000 "${@:2}" 2>"$T/$n.err" || { echo "FAILED"; tail -n 6 "$T/$n.err"; }; } > "$T/$n.out"; }
run 1-ntsc ntsc & run 2-no-sound mute -silent & run 3-pal pal -pal & run 4-mpeg2 mpeg2 & run 5-small small &
run 6-too-large hd -big & run 7-pause ntsc -gap & run 8-fast-sender ntsc -ppm 20000 &
run 9-tone tone -tone & run 91-tone-fast tone -tone -ppm 20000 &
wait
cat "$T"/*.out
grep -q FAILED "$T"/*.out && { echo "SOME CHECKS FAILED"; exit 1; }
echo "ALL PASS"
