# Sourced by test_node_package.sh, test_bridge.sh and test_api.sh: finds the image, counts results
# and makes a copy of the image's node that can run on the build machine.
#
# Sets W (work directory), O (output directory), QEMU, and the ASL_* and QEMU
# variables that asl_node and the emulator read.

TOP="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
O="${1:-$TOP/output/plutoskyr2_dvbt_asl}"
O="$(cd "$O" 2> /dev/null && pwd)" || { echo "ERROR no such output directory: ${1:-}" >&2; exit 2; }
QEMU="${QEMU:-$(command -v qemu-arm-static || command -v qemu-arm || true)}"
[ -x "$QEMU" ] || { echo "ERROR qemu-arm-static not found (set QEMU=...)" >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo "ERROR run this as root" >&2; exit 2; }
[ -x "$O/target/usr/sbin/asl_node" ] || { echo "ERROR no asl_node in $O/target (is asl3-node built?)" >&2; exit 2; }

NPASS=0; NFAIL=0
pass() { echo "PASS  $1"; NPASS=$((NPASS + 1)); }
fail() { echo "FAIL  $1"; NFAIL=$((NFAIL + 1)); }
check() { if [ "$2" = 0 ]; then pass "$1"; else fail "$1"; fi; }
expect() { # "<what>" "<text>" "<pattern>"
	if grep -Eq "$3" <<< "$2"; then pass "$1"
	else fail "$1"; head -8 <<< "$2" | sed 's/^/      | /'; fi
}
until_ok() { local t=$1; shift; for ((i = 0; i < t; i++)); do "$@" && return 0; sleep 1; done; return 1; }

# A copy the unprivileged user can read, wherever the output directory is.
W=$(mktemp -d /tmp/asl3-node.XXXXXX) || exit 2
chmod 755 "$W"
mkdir -p "$W/root/usr/share" "$W/root/usr/sbin" "$W/root/etc"
cp "$QEMU" "$W/qemu"
cp -a "$O/target/lib" "$W/root/"
cp -a "$O/target/usr/lib" "$W/root/usr/"
cp -a "$O/target/usr/share/asl3-node" "$W/root/usr/share/"
cp -a "$O/target/usr/sbin/asterisk" "$O/target/usr/sbin/asl_node" \
	"$O/target/usr/sbin/asl_dvbt_bridge" "$O/target/usr/sbin/asl_dvbt_rx" "$W/root/usr/sbin/"
# Users are added while the image is packed: take them from the packed image.
for f in passwd group; do
	cpio -i --quiet --to-stdout "etc/$f" < "$O/images/rootfs.cpio" > "$W/root/etc/$f" 2> /dev/null
done
export QEMU_LD_PREFIX="$W/root" ASL_ROOT="$W/root"
export ASL_RX="$W/qemu $W/root/usr/sbin/asl_dvbt_rx"
export ASL_AST="$W/qemu $W/root/usr/sbin/asterisk" ASL_BRIDGE="$W/qemu $W/root/usr/sbin/asl_dvbt_bridge"
