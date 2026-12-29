#!/usr/bin/env bash
# Runs every AllStarLink (ASL3) validation step that needs no board.
#
# Usage: tools/asl3/run_all.sh [output/<board>]        (default: output/plutoskyr2_dvbt_asl)

set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rc=0
step() {
	echo "===== $1"
	shift
	"$@" || rc=1
	echo
}
step "defconfig"        bash "$HERE/test_defconfig.sh"
step "built image"      bash "$HERE/test_image.sh" "$@"
step "emulated nodes"   bash "$HERE/test_emulated.sh" "$@"
if [ $rc -eq 0 ]; then echo "ALL PASSED"; else echo "SOME CHECKS FAILED"; fi
exit $rc
