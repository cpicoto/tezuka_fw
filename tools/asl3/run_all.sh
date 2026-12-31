#!/usr/bin/env bash
# Runs every AllStarLink (ASL3) validation step that needs no board.
#
# Usage: tools/asl3/run_all.sh [output/<board>]        (default: output/plutoskyr2_dvbt_asl)

set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT=$(mktemp -d /tmp/asl3-run.XXXXXX) || exit 2
# The steps share nothing (each has its own files and UDP ports), so they run
# at the same time; their output is shown in order.
names=(); pids=()
step() {
	names+=("$1"); shift
	"$@" > "$OUT/${#names[@]}" 2>&1 &
	pids+=($!)
}
step "defconfig"        bash "$HERE/test_defconfig.sh"
step "built image"      bash "$HERE/test_image.sh" "$@"
step "emulated nodes"   bash "$HERE/test_emulated.sh" "$@"
step "node package"     bash "$HERE/test_node_package.sh" "$@"
step "DVB-T audio"      bash "$HERE/test_bridge.sh" "$@"
step "DVB-T to AllStar: a list decides" env PART=list bash "$HERE/test_rx_audio.sh" "$@"
step "DVB-T to AllStar: a program decides" env PART=api bash "$HERE/test_rx_audio.sh" "$@"
step "dashboard API"    bash "$HERE/test_api.sh" "$@"
step "voice of programs" bash "$HERE/test_voice.sh" "$@"
step "voice, USB radio" env WITH=usb bash "$HERE/test_voice.sh" "$@"
step "USB radio"        bash "$HERE/test_usb.sh" "$@"
step "FM radio"         bash "$HERE/test_fm.sh" "$@"
rc=0
for i in "${!names[@]}"; do
	wait "${pids[$i]}" || rc=1
	echo "===== ${names[$i]}"
	cat "$OUT/$((i + 1))"
	echo
done
if [ $rc -eq 0 ]; then echo "ALL PASSED"; else echo "SOME CHECKS FAILED"; fi
exit $rc
