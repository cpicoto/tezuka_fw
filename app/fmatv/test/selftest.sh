#!/bin/sh
# Host loopback test: fmatv tx -> cs16 file -> fmatv rx, for PAL and NTSC.
# Checks the colour bars of the test pattern and the 1 kHz audio tone.
# Usage: test/selftest.sh   (from app/fmatv; needs make, cc and python3)
set -e
cd "$(dirname "$0")/.."
make -s HOST=1
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
for s in pal ntsc; do
    ./fmatv tx -s $s -o "$T/$s.cs16" --fields 40 --tone 1000 2>/dev/null
    ./fmatv rx -s $s -i "$T/$s.cs16" -v "$T/$s.rgb" -a "$T/$s.pcm" 2>/dev/null
    python3 test/check.py $s "$T/$s.rgb" "$T/$s.pcm"
done
echo "fmatv selftest: PASS"
