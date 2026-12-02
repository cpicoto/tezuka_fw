#!/usr/bin/env python3
"""Build and stage the binaries the over-the-air test matrix (scripts/ci/matrix.py --artifacts DIR) needs.

  python scripts/ci/stage_artifacts.py [--ref feat/fmatv] [--out DIR] [--ffmpeg-arm /root/fmatv-ffmpeg]

Takes the committed tree of --ref (git archive: never a working copy another session may be editing), builds it
on Linux (directly, or in WSL on Windows) in a scratch dir under /tmp, and copies into --out:

  fmatv_arm            FM ATV board binary (static, needs the static ARM FFmpeg in --ffmpeg-arm)
  fmatv                FM ATV Linux host build (offline --iq: clip generation and decoding)
  make_clip.py         makes the clip loop seamlessly for "fmatv play"
  dvbt_rxmoded_arm     Pluto+ receive-mode daemon
  dvbt_tx_daemon_arm   DVB-T TX daemon with the radio-claim protocol
  dvbt_rx_daemon_arm   DVB-T RX daemon with the radio-claim protocol
  pl_demod_live        PC DVB-T demodulator (cs16 IQ -> soft bits)
  dvbt_rx_daemon       host build, decodes the soft bits to a TS (-i)
  iiod_capture         reads IQ through iiod like the app (tools/iiod_capture.c of THIS checkout; needs libiio-dev)
  manifest.json        ref, commit and SHA-256 of every file

Linux needs: gcc, g++, arm-linux-gnueabihf-gcc, the libav*/libsw* dev packages, libiio-dev, python3 + numpy.
"""
import argparse
import json
import os
import subprocess
import sys

R = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(R, "scripts", "ci"))
from hostlinux import linux, wsl_path, sha  # noqa: E402

FILES = ["fmatv_arm", "fmatv", "make_clip.py", "dvbt_rxmoded_arm", "dvbt_tx_daemon_arm", "dvbt_rx_daemon_arm",
         "pl_demod_live", "dvbt_rx_daemon", "iiod_capture"]

BUILD = r"""
set -euo pipefail
W="$1"; TAR="$2"; OUT="$3"; FF="$4"; IIOD="$5"; J=$(nproc)
rm -rf "$W"; mkdir -p "$W/src"; tar -xf "$TAR" -C "$W/src"; cd "$W/src"
log() { echo "  stage: $*"; }
log "board daemons (ARM)"
make -j"$J" sw/dvbt_rxmoded_arm sw/dvbt_tx_daemon_arm sw/dvbt_rx_daemon_arm > "$W/arm.log" 2>&1 || { tail -30 "$W/arm.log"; exit 1; }
log "PC demod + host RX daemon"
make -j"$J" sw/pl_demod_live sim/dvbt_rx_daemon > "$W/host.log" 2>&1 || { tail -30 "$W/host.log"; exit 1; }
log "fmatv host"
make -C app/fmatv B="$W/bh" > "$W/fmatv_host.log" 2>&1 || { tail -30 "$W/fmatv_host.log"; exit 1; }
log "fmatv ARM (FFmpeg from $FF)"
make -C app/fmatv arm B="$W/ba" FFMPEG_ARM="$FF" > "$W/fmatv_arm.log" 2>&1 || { tail -30 "$W/fmatv_arm.log"; exit 1; }
log "iiod_capture"
gcc -O2 -Wall "$IIOD" -liio -o "$W/iiod_capture"
mkdir -p "$OUT"
arm-linux-gnueabihf-strip -o "$OUT/fmatv_arm" "$W/ba/fmatv_arm"
for f in dvbt_rxmoded_arm dvbt_tx_daemon_arm dvbt_rx_daemon_arm; do arm-linux-gnueabihf-strip -o "$OUT/$f" "sw/$f"; done
cp "$W/bh/fmatv" "$OUT/fmatv"
cp app/fmatv/make_clip.py sw/pl_demod_live "$OUT/"
cp sim/dvbt_rx_daemon "$W/iiod_capture" "$OUT/"
chmod +x "$OUT"/fmatv* "$OUT"/dvbt_* "$OUT/pl_demod_live" "$OUT/iiod_capture"
file "$OUT/fmatv_arm" "$OUT/dvbt_rxmoded_arm" | sed 's/^/  stage: /'
rm -rf "$W"
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ref", default="feat/fmatv", help="branch / commit with the FM ATV + rxmoded sources")
    ap.add_argument("--out", default=os.environ.get("BENCH_ARTIFACTS") or os.path.join(R, "bench_out", "artifacts"))
    ap.add_argument("--ffmpeg-arm", default=os.environ.get("FFMPEG_ARM", "/root/fmatv-ffmpeg"),
                    help="Linux path of the static ARM FFmpeg (scripts/build_ffmpeg_arm.sh OUT_DIR)")
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    commit = subprocess.run(["git", "-C", R, "rev-parse", a.ref], capture_output=True, text=True, check=True).stdout.strip()
    tar = os.path.join(out, "src.tar")
    subprocess.run(["git", "-C", R, "archive", "--format=tar", "-o", tar, commit, "Makefile", "app", "sw", "sim"], check=True)
    print(f"staging {a.ref} ({commit[:10]}) into {out}", flush=True)
    work = f"/tmp/ww7-stage-{commit[:10]}-{os.getpid()}"
    try:
        linux(["bash", "-c", BUILD, "stage", work, wsl_path(tar), wsl_path(out), a.ffmpeg_arm,
               wsl_path(os.path.join(R, "tools", "iiod_capture.c"))], timeout=1800)
    finally:
        os.unlink(tar)
    man = {"ref": a.ref, "commit": commit, "files": {f: sha(os.path.join(out, f)) for f in FILES}}
    with open(os.path.join(out, "manifest.json"), "w") as f:
        json.dump(man, f, indent=1)
    for f in FILES:
        print(f"  {os.path.getsize(os.path.join(out, f)):>10d}  {f}")
    print(f"manifest: {os.path.join(out, 'manifest.json')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
