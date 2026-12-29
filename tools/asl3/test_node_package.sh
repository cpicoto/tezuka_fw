#!/usr/bin/env bash
# Tests the node package (package/asl3-node) on the build machine: the settings
# reader, and asl_node starting, linking, restarting and stopping the image's
# own Asterisk under user-mode emulation. No board is needed or touched.
#
# Nothing is sent to AllStarLink: every node here has LOOKUP=file, listens on
# 127.0.0.1, posts no statistics, and the one that registers does so with
# registrar.invalid, a name that never resolves.
#
# Usage: tools/asl3/test_node_package.sh [output/<board>]
#        (default: output/plutoskyr2_dvbt_asl)
# Needs qemu-arm-static, like test_emulated.sh, and root, because the node
# gives up root for its own user.

set -u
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
cp -a "$O/target/usr/sbin/asterisk" "$O/target/usr/sbin/asl_node" "$W/root/usr/sbin/"
# Users are added while the image is packed: take them from the packed image.
for f in passwd group; do
	cpio -i --quiet --to-stdout "etc/$f" < "$O/images/rootfs.cpio" > "$W/root/etc/$f" 2> /dev/null
done
export QEMU_LD_PREFIX="$W/root" ASL_ROOT="$W/root"
export ASL_AST="$W/qemu $W/root/usr/sbin/asterisk"

# node <a|b> <asl_node arguments>
node() { local n=$1; shift; ASL_CONF="$W/$n/conf" ASL_RUN="$W/$n/run" "$W/root/usr/sbin/asl_node" "$@" 2>&1; }
cleanup() { for n in a b; do node $n stop > /dev/null; done; }
trap cleanup EXIT
mkdir -p "$W/a/conf" "$W/b/conf"

# ---------------------------------------------------------- settings reader
A="$W/a/conf/node.conf"
out=$(node a start); rc=$?
if [ $rc -eq 3 ] && [ ! -e "$W/a/run" ]; then pass "without node.conf nothing is started"
else fail "without node.conf nothing is started (status $rc)"; fi

good() { printf "$2" > "$A"; expect "accepted: $1" "$(node a check)" "$3"; }
bad() {
	printf "$2" > "$A"; out=$(node a check); rc=$?
	if [ $rc -eq 1 ] && grep -q "$3" <<< "$out"; then pass "refused: $1"
	else fail "refused: $1 (status $rc: $out)"; fi
}
good "a private node" 'NODE=1999\nCALLSIGN=N0CALL\n' 'node 1999, N0CALL, port 4569, registration no, statistics no, lookup dns'
good "a Windows file with a byte order mark, quotes, spaces and no last line end" \
	'\357\273\277# x\r\n NODE = "63999" \r\nCALLSIGN=N0CALL\r\nPASSWORD="a$b`c"' 'node 63999, N0CALL, .*registration yes'
good "a private node with a password is not registered" 'NODE=1999\nCALLSIGN=N0CALL\nPASSWORD=x\nSTATS=yes\n' 'registration no, statistics no'
bad "no node number" 'CALLSIGN=N0CALL\n' 'NODE must'
bad "a node number with letters" 'NODE=19x9\nCALLSIGN=N0CALL\n' 'NODE must'
bad "no callsign" 'NODE=1999\n' 'CALLSIGN must'
bad "a callsign with a space" 'NODE=1999\nCALLSIGN=N0 CALL\n' 'CALLSIGN must'
bad "a password that would split the registration line" 'NODE=63999\nCALLSIGN=N0CALL\nPASSWORD=a@b\n' 'PASSWORD has'
bad "a port outside the range" 'NODE=1999\nCALLSIGN=N0CALL\nIAX_PORT=80\n' 'IAX_PORT must'
bad "a misspelled setting" 'NODE=1999\nCALLSIGN=N0CALL\nPASWORD=x\n' 'unknown setting'
printf 'NODE=1999\nCALLSIGN=N0CALL\nPASSWORD=s3cret:x\n' > "$A"
if node a check | grep -q s3cret; then fail "a wrong password is not printed"; else pass "a wrong password is not printed"; fi
printf 'NODE=$(touch %s/ran)\nCALLSIGN=`touch %s/ran`\n' "$W" "$W" > "$A"; node a check > /dev/null
if [ -e "$W/ran" ]; then fail "commands in node.conf are not run"; else pass "commands in node.conf are not run"; fi
printf 'NODE=1999\nCALLSIGN=N0CALL\n' > "$A"
expect "the image's own shell reads the settings the same way" \
	"$(ASL_CONF="$W/a/conf" "$W/qemu" "$O/target/bin/busybox" ash "$W/root/usr/sbin/asl_node" check 2>&1)" 'node 1999, N0CALL, port 4569'

# -------------------------------------------------------------- two nodes
# Node a has a public-style number so that it registers, with a server that
# does not exist.
cat > "$A" <<EOF
NODE=63999
CALLSIGN=N0CALL
PASSWORD=test-password
REGISTRAR=registrar.invalid
IAX_PORT=14569
IAX_BIND=127.0.0.1
LOOKUP=file
EOF
cat > "$W/b/conf/node.conf" <<EOF
NODE=1998
CALLSIGN=N0CALL
IAX_PORT=14570
IAX_BIND=127.0.0.1
LOOKUP=file
EOF
printf '[nodes](+)\r\n1998 = radio@127.0.0.1:14570/1998,127.0.0.1\r\n' > "$W/a/conf/rpt.local.conf"
printf '[nodes](+)\n63999 = radio@127.0.0.1:14569/63999,127.0.0.1\n' > "$W/b/conf/rpt.local.conf"
printf '[tester](iaxrpt)\r\nsecret = not-a-secret\r\n' > "$W/a/conf/iax.local.conf"

up() { node "$1" cli "core waitfullybooted" | grep -q 'fully booted'; }
apid() { cat "$W/$1/run/run/asterisk.pid" 2> /dev/null; }
node a start; until_ok 90 up a; check "asl_node starts the node" $?
node b start; until_ok 90 up b; check "a second node starts" $?

expect "the node number from node.conf is a local node" "$(node a cli rpt localnodes)" '(^|[^0-9])63999'
expect "it is a hub node: no radio channel" "$(node a cli rpt show channels 63999)" '^rxchannel *: *Local/pseudo'
uid=$(awk -F: '$1 == "asterisk" {print $3}' "$W/root/etc/passwd")
if [ -n "$uid" ] && [ "$(awk '/^Uid:/ {print $2 $3 $4}' "/proc/$(apid a)/status")" = "$uid$uid$uid" ]; then pass "Asterisk does not run as root"
else fail "Asterisk does not run as root"; fi
open=$(find "$W/a/run/etc" -type f -perm /007 | wc -l)
if [ "$open" = 0 ] && [ "$(stat -c %a "$W/a/run")" = 750 ]; then pass "other users cannot read the node's configuration"
else fail "other users cannot read the node's configuration"; fi
expect "the password makes one registration" "$(node a cli rpt show registrations)" '^1 HTTP registration'
expect "a private node has no registration" "$(node b cli rpt show registrations)" '^0 HTTP'
expect "an IAX client added in iax.local.conf is known" "$(node a cli iax2 show users)" '^tester '
if node a cli iax2 show users | grep -q '^allstar'; then fail "no shared public login"; else pass "no shared public login"; fi
if node a cli module show like chan_ | grep -q 'usrp\|simpleusb\|echolink'; then fail "no radio or audio driver is loaded"
else pass "no radio or audio driver is loaded"; fi
# the UDP and TCP sockets of node a's process, by inode
socks=$(ls -l "/proc/$(apid a)/fd" | sed -n 's/.*socket:\[\([0-9]*\)\]/\1/p')
listen=$(for i in $socks; do awk -v i="$i" '$10 == i {print FILENAME, $2, $4}' /proc/net/udp /proc/net/udp6 /proc/net/tcp /proc/net/tcp6; done |
	awk '$1 ~ /udp/ || $3 == "0A" {print $2}' | sort -u | tr '\n' ' ')
if [ "$listen" = "0100007F:38E9 " ]; then pass "the only open port is the link port, on the address asked for"
else fail "the only open port is the link port, on the address asked for (found: $listen)"; fi

linked() { node "$1" cli rpt lstats "$2" | grep -q "$3.*ESTABLISHED"; }
node a cli rpt cmd 63999 ilink 3 1998 > /dev/null
until_ok 30 linked a 63999 1998; check "it links to the other node" $?
# The time announcement: greeting, "the time is", hour and minute, a.m. or p.m.
node a cli logger add channel verbose.log 'verbose(5),warning' > /dev/null
node a cli rpt cmd 63999 status 12 xxx > /dev/null
V="$W/a/run/log/verbose.log"
until_ok 30 grep -q "Playing 'digits/[ap]-m" "$V"; check "the node speaks the time to the end" $?
expect "with ASL3's own announcements" "$(cat "$V")" "Playing 'rpt/thetimeis"
if grep -q "does not exist in any format" "$W"/a/run/log/*.log; then fail "no sound file is missing"; else pass "no sound file is missing"; fi

# ------------------------------------------------------- crash and restart
old=$(apid a); kill -9 "$old"
back() { up a && [ "$(apid a)" != "$old" ]; }
until_ok 90 back; check "Asterisk is started again after a crash" $?
expect "the restart is noted" "$(node a status)" 'asterisk ended with status 137'

# --------------------------------------------------- allow list, stop, start
S="$W/a/conf/astdb.sqlite3"
node a cli database put allowlist/63999 1998 test > /dev/null
if [ -e "$S" ]; then fail "the card is not written while the node runs"; else pass "the card is not written while the node runs"; fi
old=$(apid a); node a stop > /dev/null; rc=$?
if [ $rc -eq 0 ] && [ ! -e "/proc/$old" ] && ! pgrep -f "$W/a/run" > /dev/null; then pass "asl_node stops the node and leaves nothing behind"
else fail "asl_node stops the node and leaves nothing behind (status $rc)"; fi
node a status > /dev/null; [ $? -eq 3 ]; check "status says it is not running" $?
[ -s "$S" ]; check "the allow list is kept on the card" $?
mv "$W/a/run" "$W/a/run.before"        # a reboot empties /run
node a start; until_ok 90 up a; check "it starts again after a reboot" $?
expect "the allow list survived the reboot" "$(node a cli database show allowlist)" '/allowlist/63999/1998'
node b cli rpt cmd 1998 ilink 3 63999 > /dev/null
until_ok 30 linked b 1998 63999; check "an incoming link works" $?

# b must drop its link first: it ignores an order to connect where it is connected.
node b cli rpt cmd 1998 ilink 1 63999 > /dev/null
alone() { node b cli rpt xnode 1998 | grep -q 'RPT_NUMLINKS=0'; }
until_ok 30 alone; check "it unlinks" $?
# The same call again, with node 1998 listed at another address (192.0.2.1 is reserved for examples).
printf '[nodes](+)\n1998 = radio@192.0.2.1:14570/1998,192.0.2.1\n' > "$W/a/conf/rpt.local.conf"
node a restart > /dev/null; until_ok 90 up a; check "it restarts with changed settings" $?
node b cli rpt cmd 1998 ilink 3 63999 > /dev/null
refused() { grep -q 'does not match link IP' "$W/a/run/log/messages.log"; }
if until_ok 30 refused && ! node a cli rpt lstats 63999 | grep -q '1998.*ESTABLISHED'; then pass "a caller with the wrong address is refused"
else fail "a caller with the wrong address is refused"; fi

node a stop > /dev/null; check "node a stops" $?
node b stop > /dev/null; check "node b stops" $?
trap - EXIT
if grep -Elq 'Segmentation|stack smashing|buffer overflow|double free' "$W"/[ab]/run*/log/*; then fail "no crash or memory-check message in the logs"
else pass "no crash or memory-check message in the logs"; fi
# (once a node is shutting down, app_rpt cannot announce that a link went away)
errors=$(for f in "$W"/[ab]/run*/log/messages.log; do sed '/Refusing due to active shutdown/,$d' "$f"; done |
	grep ' ERROR' | grep -v 'registrar\.invalid')
if [ -z "$errors" ]; then pass "no error is logged besides the made-up registration server"
else fail "no error is logged besides the made-up registration server"; cut -c1-160 <<< "$errors" | head -8 | sed 's/^/      | /'; fi
echo "INFO  warnings and errors logged by node a:"
grep -hE 'WARNING|ERROR' "$W"/a/run*/log/messages.log | sed 's/^\[[^]]*\] //; s/\[[0-9]*\]//' | cut -c1-150 | sort | uniq -c | sort -rn | head -10 | sed 's/^/      | /'

echo
echo "$NPASS passed, $NFAIL failed. Logs: $W/<a|b>/run*/log"
rm -r "${W:?}/root" "${W:?}/qemu"
[ "$NFAIL" -eq 0 ]
