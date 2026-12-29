#!/bin/bash
# Tunes a TBS BDA tuner with VLC, records what it receives and prints the driver's lock messages.
# Windows, Git Bash. Receives only.
#   tbs_try.sh VLC_URL OUT.ts [SECONDS]
# DBGLOG=file: log of DebugView, started as administrator with: Dbgview.exe /k /v /t /l file
# Close every other program that uses the tuner first. Widths: 6 = 6 MHz, 1700000 = 1.7 MHz (not 1).
url=${1:?usage: tbs_try.sh VLC_URL OUT.ts [SECONDS]}; out=${2:?output file}; sec=${3:-20}
vlc=${VLC:-/c/Program Files/VideoLAN/VLC/vlc.exe}; mkdir -p "$(dirname "$out")"
out=$(cygpath -m "$(cd "$(dirname "$out")" && pwd)/$(basename "$out")"); rm -f "$out"
from=0; [ -n "$DBGLOG" ] && from=$(stat -c %s "$DBGLOG")
timeout $((sec + 8)) "$vlc" -I dummy --dummy-quiet --no-one-instance --run-time="$sec" --file-logging \
  --logfile="$out.log" -vv "$url" --sout "#std{access=file,mux=ts,dst=$out}" vlc://quit
echo "$(date +%T) $url: $(stat -c %s "$out" 2>/dev/null || echo 0) bytes, $(grep -c PMTCallBack "$out.log") PMT"
if [ -n "$DBGLOG" ]; then
  sleep 1
  tail -c +$((from + 1)) "$DBGLOG" | tr -d '\r\0' | cut -f2,3,4 | grep "	System	" | cut -f1,3 |
    grep -E "ocked|_integ_.*_Tune$|rflevel|signal" | grep -v pUnlock |
    awk -F'\t' '{k=$2; gsub(/[-0-9.]+/,"N",k); if (c[k]++ < 3) print}' | head -24
fi
