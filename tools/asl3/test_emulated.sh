#!/usr/bin/env bash
# Runs the node test (node_test.sh) on the build machine, with the image's
# own ARM binaries under user-mode emulation. No board is needed or touched.
#
# Usage: tools/asl3/test_emulated.sh [output/<board>]  (default: output/plutoskyr2_dvbt_asl)
#
# Needs qemu-arm-static (Debian/Ubuntu: package qemu-user-static), found on
# PATH or given as QEMU=/path/to/qemu-arm-static.

set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TOP="$(cd "$HERE/../.." && pwd)"
O="${1:-$TOP/output/plutoskyr2_dvbt_asl}"
O="$(cd "$O" 2> /dev/null && pwd)" || { echo "ERROR no such output directory: ${1:-}" >&2; exit 2; }

QEMU="${QEMU:-$(command -v qemu-arm-static || command -v qemu-arm || true)}"
[ -x "$QEMU" ] || { echo "ERROR qemu-arm-static not found (set QEMU=...)" >&2; exit 2; }

CONF_SRC=$(ls -d "$O"/build/asl3-app-rpt-*/configs/rpt 2> /dev/null | head -1)
[ -d "$CONF_SRC" ] || { echo "ERROR no ASL3 configs under $O/build (is asl3-app-rpt built?)" >&2; exit 2; }

export QEMU_LD_PREFIX="$O/target"
export AST="$QEMU $O/target/usr/sbin/asterisk"
export ROOT="$O/target"
export CONF_SRC
export EMULATED=1
if command -v python3 > /dev/null; then
	export AUDIO_CMD="python3 $HERE/usrp_audio.py"
fi
export WORK="${WORK:-$(mktemp -d /tmp/asl3-test.XXXXXX)}"

echo "image: $O"
echo "work:  $WORK"
exec sh "$HERE/node_test.sh"
