#!/usr/bin/env bash
# Packs the node test for a board: node_test.sh plus the ASL3 stock configs
# it starts from. Nothing is sent anywhere; the commands to copy and run it
# are printed, for you to run when the board is free.
#
# Usage: tools/asl3/make_board_bundle.sh [output/<board>] [bundle.tar.gz]

set -eu
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TOP="$(cd "$HERE/../.." && pwd)"
O="${1:-$TOP/output/plutoskyr2_dvbt_asl}"
OUT="${2:-$O/images/asl3-board-test.tar.gz}"

CONF_SRC=$(ls -d "$O"/build/asl3-app-rpt-*/configs/rpt 2> /dev/null | head -1)
[ -d "$CONF_SRC" ] || { echo "ERROR no ASL3 configs under $O/build (is asl3-app-rpt built?)" >&2; exit 2; }

D=$(mktemp -d)
mkdir -p "$D/asl3-test/configs"
cp "$HERE/node_test.sh" "$D/asl3-test/"
cp -r "$CONF_SRC/." "$D/asl3-test/configs/"
tar -C "$D" -czf "$OUT" asl3-test
echo "bundle: $OUT ($(stat -c %s "$OUT") bytes)"
cat <<EOF

On a board that runs an image built with the node (it must not be mid-contest:
the test adds CPU load for about a minute, but transmits nothing):

  scp $OUT root@<board-ip>:/tmp/
  ssh root@<board-ip> 'cd /tmp && tar xzf $(basename "$OUT") && sh asl3-test/node_test.sh'

It works in /tmp/asl3-test only; a reboot clears it.
EOF
