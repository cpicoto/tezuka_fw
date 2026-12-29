#!/bin/sh
# AllStarLink (ASL3) node test: starts two private hub nodes (1999 and 1998)
# on localhost, links them over IAX2 and checks what a node needs to work.
#
# The same script runs in two places:
#   - under ARM emulation on the build machine (tools/asl3/test_emulated.sh)
#   - on a board, from a bundle made by tools/asl3/make_board_bundle.sh
#
# It is safe for a station that is on the air:
#   - no registration and no node lookup: nothing is sent to AllStarLink
#   - IAX2 and the manager port listen on 127.0.0.1 only
#   - the only audio channel is chan_usrp, which sends to 127.0.0.1 only: no
#     radio driver is loaded and nothing can key a transmitter. chan_usrp
#     cannot be told to listen on localhost alone, so while the test runs UDP
#     ports 32001 and 32002 accept audio from the network into the two test
#     nodes; that audio goes nowhere but the other test node
#   - everything it writes is under $WORK (default /tmp/asl3-test)
#   - it refuses to run when an Asterisk is already running on the board
#
# Environment:
#   AST        command that runs Asterisk            (default: asterisk)
#   ROOT       prefix of the target root filesystem  (default: empty = this machine)
#   CONF_SRC   directory with the ASL3 stock configs (default: <script dir>/configs)
#   WORK       scratch directory                     (default: /tmp/asl3-test)
#   EMULATED   1 = running under qemu: resource limits are reported, not enforced
#   RSS_MAX_KB memory limit for one node, board only (default: 65536)
#   CPU_MAX_PCT idle CPU limit for one linked node, board only (default: 10)
#   IDLE_SECS  length of the idle measurement        (default: 10)
#   AUDIO_CMD  optional command run while the nodes are linked; it gets the
#              UDP port node 1999 listens on and the port node 1998 sends to,
#              and must exit 0 when audio crossed the link (usrp_audio.py)
#
# Exit status: 0 when every check passed, 1 otherwise, 2 when it could not run.

AST="${AST:-asterisk}"
ROOT="${ROOT:-}"
CONF_SRC="${CONF_SRC:-$(dirname "$0")/configs}"
WORK="${WORK:-/tmp/asl3-test}"
EMULATED="${EMULATED:-0}"
RSS_MAX_KB="${RSS_MAX_KB:-65536}"
CPU_MAX_PCT="${CPU_MAX_PCT:-10}"
IDLE_SECS="${IDLE_SECS:-10}"
BOOT_WAIT="${BOOT_WAIT:-90}"

MODDIR="$ROOT/usr/lib/asterisk/modules"
VARLIB="$ROOT/usr/lib/asterisk"
IAX_A=4569; AMI_A=5038      # node 1999
IAX_B=4570; AMI_B=5039      # node 1998
# chan_usrp audio ports (UDP, localhost): each node listens on RX and sends to TX
USRP_RX_A=32001; USRP_TX_A=34001
USRP_RX_B=32002; USRP_TX_B=34002

NPASS=0; NFAIL=0
PID_1999=; PID_1998=

pass() { echo "PASS  $1"; NPASS=$((NPASS + 1)); }
fail() { echo "FAIL  $1"; NFAIL=$((NFAIL + 1)); }
info() { echo "INFO  $1"; }
die()  { echo "ERROR $1" >&2; exit 2; }

# expect "<what>" "<text>" "<pattern>": pass when the text has the pattern
expect() {
	if printf '%s\n' "$2" | grep -Eq "$3"; then
		pass "$1"
	else
		fail "$1"
		printf '%s\n' "$2" | head -8 | sed 's/^/      | /'
	fi
}

rx() { n=$1; shift; $AST -C "$WORK/$n/etc/asterisk.conf" -rx "$*" 2>&1; }

mkconf() {
	n=$1; iax=$2; ami=$3; urx=$4; utx=$5; d="$WORK/$n"
	mkdir -p "$d/etc" "$d/db" "$d/spool" "$d/run" "$d/log" || die "cannot write $d"
	cp -r "$CONF_SRC/." "$d/etc/"

	cat > "$d/etc/asterisk.conf" <<EOF
[directories]
astetcdir => $d/etc
astmoddir => $MODDIR
astvarlibdir => $VARLIB
astdatadir => $VARLIB
astdbdir => $d/db
astkeydir => $d/db
astspooldir => $d/spool
astrundir => $d/run
astlogdir => $d/log
[options]
verbose = 3
EOF

	# modules.conf: leave out what this image does not carry (USB radio, ...)
	while IFS= read -r line; do
		case "$line" in
		load*=*|require*=*) m=${line#*=}; m=${m%%;*}; m=$(echo $m) ;;
		*) m= ;;
		esac
		case "$line" in
		noload*=*) nl=${line#*=}; nl=${nl%%;*}; nl=$(echo $nl) ;;
		*) nl= ;;
		esac
		if [ -n "$m" ] && [ ! -f "$MODDIR/$m" ]; then
			echo "; not in this image: $m"
		elif [ "$nl" = chan_usrp.so ]; then
			# the stock list says noload: it is the node's audio channel here
			echo "load = chan_usrp.so"
		else
			printf '%s\n' "$line"
		fi
	done < "$CONF_SRC/modules.conf" > "$d/etc/modules.conf"

	# rpt.conf: both nodes known locally, no lookup on the network, and audio
	# over chan_usrp (UDP on localhost) in place of a USB radio
	while IFS= read -r line; do
		case "$line" in
		"1999 = radio@"*)
			echo "1999 = radio@127.0.0.1:$IAX_A/1999,NONE"
			echo "1998 = radio@127.0.0.1:$IAX_B/1998,NONE" ;;
		"[1999](node-main)"*) echo "[$n](node-main)" ;;
		"rxchannel = SimpleUSB/"*) echo "rxchannel = USRP/127.0.0.1:$utx:$urx" ;;
		"node_lookup_method"*) echo "node_lookup_method = file" ;;
		*) printf '%s\n' "$line" ;;
		esac
	done < "$CONF_SRC/rpt.conf" > "$d/etc/rpt.conf"

	# no registration with AllStarLink
	grep -v '^[ 	]*register[ 	]*=>' "$CONF_SRC/rpt_http_registrations.conf" \
		> "$d/etc/rpt_http_registrations.conf"

	# IAX2 and the manager on localhost only, one port pair per node
	while IFS= read -r line; do
		case "$line" in
		"bindport = "*) echo "bindport = $iax"; echo "bindaddr = 127.0.0.1" ;;
		*) printf '%s\n' "$line" ;;
		esac
	done < "$CONF_SRC/iax.conf" > "$d/etc/iax.conf"
	sed "s/^port = .*/port = $ami/" "$CONF_SRC/manager.conf" > "$d/etc/manager.conf"

	# the safety conditions, checked on what was written
	if grep -h -v '^[ 	]*;' "$d/etc/"*.conf | grep -q '^[ 	]*register[ 	]*=>'; then
		die "a register line is still active in $d/etc"
	fi
	grep -q '^bindaddr = 127.0.0.1' "$d/etc/iax.conf" || die "IAX2 is not bound to localhost"
	grep -q '^bindaddr = 127.0.0.1' "$d/etc/manager.conf" || die "the manager is not bound to localhost"
	grep -q "^\[$n\](node-main)" "$d/etc/rpt.conf" || die "node $n is not in rpt.conf"
	grep -q "^rxchannel = USRP/127.0.0.1:" "$d/etc/rpt.conf" || die "node $n has no USRP channel"
	grep -q "^load = chan_usrp.so" "$d/etc/modules.conf" || die "chan_usrp is not in the module list"
}

start() {
	n=$1; d="$WORK/$n"
	$AST -C "$d/etc/asterisk.conf" -f > "$d/log/console.txt" 2>&1 &
	eval "PID_$n=$!"
	i=0
	while [ $i -lt "$BOOT_WAIT" ]; do
		if rx "$n" "core waitfullybooted" | grep -q "fully booted"; then
			return 0
		fi
		sleep 1; i=$((i + 1))
	done
	return 1
}

stop() {
	n=$1; eval "pid=\$PID_$n"
	[ -n "$pid" ] || return 1
	rx "$n" "core stop now" > /dev/null
	wait "$pid"; rc=$?
	eval "PID_$n="
	return $rc
}

cleanup() {
	for pid in $PID_1999 $PID_1998; do
		kill "$pid" 2> /dev/null
	done
}
trap cleanup EXIT INT TERM

# wait_for <seconds> <node> "<cli command>" "<pattern>" [absent]
wait_for() {
	t=$1; n=$2; cmd=$3; pat=$4; want=${5:-present}
	i=0
	while [ $i -lt "$t" ]; do
		out=$(rx "$n" "$cmd")
		if printf '%s\n' "$out" | grep -Eq "$pat"; then
			[ "$want" = present ] && return 0
		else
			[ "$want" = absent ] && return 0
		fi
		sleep 1; i=$((i + 1))
	done
	return 1
}

# timing_check "<what>": three one-second timer tests; at least two must give
# 49 to 51 ticks. One sample alone is not reliable under emulation, where a
# single test was seen to count 5 ticks once in about thirty runs.
timing_check() {
	good=0; seen=
	for i in 1 2 3; do
		t=$(rx 1999 "timing test" | sed -n 's/.*we got \([0-9]*\) timer ticks.*/\1/p')
		seen="$seen ${t:-none}"
		case "$t" in 49|50|51) good=$((good + 1)) ;; esac
	done
	if [ $good -ge 2 ]; then pass "$1 (ticks:$seen)"
	else fail "$1 (ticks:$seen)"; fi
}

rss_kb()    { sed -n 's/^VmRSS:[ 	]*\([0-9]*\).*/\1/p' "/proc/$1/status"; }
cpu_ticks() { cut -d' ' -f14,15 "/proc/$1/stat" | { read u s; echo $((u + s)); }; }
mem_avail() { sed -n 's/^MemAvailable:[ 	]*\([0-9]*\).*/\1/p' /proc/meminfo; }
dvbt_pids() { for p in dvbt_tx_daemon dvbt_rx_daemon; do pidof $p 2> /dev/null; done | tr '\n' ' '; }

# ---------------------------------------------------------------- preparation

[ -f "$CONF_SRC/rpt.conf" ] || die "no ASL3 configs in $CONF_SRC"
[ -f "$MODDIR/app_rpt.so" ] || die "no app_rpt.so in $MODDIR: this image has no node"
if [ "$EMULATED" != 1 ] && pidof asterisk > /dev/null 2>&1; then
	die "an Asterisk is already running here; this test will not run next to it"
fi

mkdir -p "$WORK" || die "cannot write $WORK"
mkconf 1999 $IAX_A $AMI_A $USRP_RX_A $USRP_TX_A
mkconf 1998 $IAX_B $AMI_B $USRP_RX_B $USRP_TX_B

MEM_BEFORE=$(mem_avail)
DVBT_BEFORE=$(dvbt_pids)

# ---------------------------------------------------------------------- tests

expect "asterisk runs and is 22.x" "$($AST -V 2>&1)" '^Asterisk 22\.'

if start 1999; then pass "node 1999 starts"; else fail "node 1999 starts"; fi
if start 1998; then pass "node 1998 starts"; else fail "node 1998 starts"; fi

for m in app_rpt res_rpt_http_registrations chan_usrp chan_iax2 bridge_softmix \
	res_timing_timerfd; do
	expect "module $m is running" "$(rx 1999 "module show like $m")" "$m\.so.*Running"
done
expect "module chan_echolink is in the image" "$(ls "$MODDIR")" '^chan_echolink\.so$'

# The node stanza sets rxchannel over the value in the template it inherits.
# Stock Asterisk returns the template's value; ASL3's patched Asterisk does not.
expect "a node setting overrides its template (rxchannel is USRP)" \
	"$(rx 1999 "rpt show channels 1999")" '^rxchannel *: *[Uu][Ss][Rr][Pp]/'
expect "node 1999 is a local node" "$(rx 1999 "rpt localnodes")" '(^|[^0-9])1999([^0-9]|$)'
expect "node 1999 answers a stats request" "$(rx 1999 "rpt stats 1999")" 'Uptime|Keyups'
timing_check "timer gives 50 ticks a second"
codecs=$(rx 1999 "core show translation")
for c in ulaw alaw gsm adpcm g726; do
	expect "codec $c is available" "$codecs" "(^|[^a-z0-9])$c([^a-z0-9]|$)"
done
expect "no registration is configured" "$(rx 1999 "rpt show registrations")" \
	'^0 |No |^Host *Username *Perceived *Refresh *State *$|registrations\.$'

# link 1999 -> 1998 (ilink 3 = connect, transceive)
rx 1999 "rpt cmd 1999 ilink 3 1998" > /dev/null
if wait_for 30 1999 "rpt lstats 1999" '1998.*ESTABLISHED'; then
	pass "link 1999 -> 1998 is established (outgoing side)"
else
	fail "link 1999 -> 1998 is established (outgoing side)"
	rx 1999 "rpt lstats 1999" | sed 's/^/      | /'
fi
if wait_for 10 1998 "rpt lstats 1998" '1999.*ESTABLISHED'; then
	pass "link 1999 -> 1998 is established (incoming side)"
else
	fail "link 1999 -> 1998 is established (incoming side)"
fi
expect "node 1998 counts one link" "$(rx 1998 "rpt xnode 1998")" 'RPT_NUMLINKS=1'
expect "the link runs over IAX2" "$(rx 1999 "iax2 show channels")" '127\.0\.0\.1'

# audio: into node 1999 by chan_usrp, across the link, out of node 1998
if [ -n "${AUDIO_CMD:-}" ]; then
	out=$($AUDIO_CMD $USRP_RX_A $USRP_TX_B 2>&1); rc=$?
	if [ $rc -eq 0 ]; then pass "audio crosses the link ($out)"
	else fail "audio crosses the link"; printf '%s\n' "$out" | sed 's/^/      | /'; fi
else
	info "no AUDIO_CMD: audio through the link is not tested in this run"
fi

# resources, measured on node 1999 while it is linked and idle
pid=$PID_1999
if [ -n "$pid" ] && [ -r "/proc/$pid/stat" ]; then
	t0=$(cpu_ticks "$pid"); sleep "$IDLE_SECS"; t1=$(cpu_ticks "$pid")
	rss=$(rss_kb "$pid")
	pct=$(( (t1 - t0) / IDLE_SECS ))    # 100 ticks a second: ticks/s = percent of one core
	if [ "$EMULATED" = 1 ]; then
		info "emulator process: ${rss} kB resident, ${pct}% of a core idle (not the board's figures)"
	else
		info "node 1999: ${rss} kB resident, ${pct}% of a core while linked and idle"
		if [ "$rss" -le "$RSS_MAX_KB" ]; then pass "memory of one node <= ${RSS_MAX_KB} kB"
		else fail "memory of one node <= ${RSS_MAX_KB} kB (is ${rss})"; fi
		if [ "$pct" -le "$CPU_MAX_PCT" ]; then pass "idle CPU of one node <= ${CPU_MAX_PCT}%"
		else fail "idle CPU of one node <= ${CPU_MAX_PCT}% (is ${pct})"; fi
	fi
fi
timing_check "timer still gives 50 ticks a second after audio, while linked"

# unlink (ilink 1 = disconnect)
rx 1999 "rpt cmd 1999 ilink 1 1998" > /dev/null
if wait_for 30 1998 "rpt xnode 1998" 'RPT_NUMLINKS=0'; then
	pass "unlink clears the link"
else
	fail "unlink clears the link"
fi

MEM_RUNNING=$(mem_avail)

if stop 1999; then pass "node 1999 stops cleanly"; else fail "node 1999 stops cleanly"; fi
if stop 1998; then pass "node 1998 stops cleanly"; else fail "node 1998 stops cleanly"; fi

bad=$(grep -El 'Segmentation|stack smashing|buffer overflow detected|double free|Assertion' \
	"$WORK"/*/log/* 2> /dev/null)
if [ -z "$bad" ]; then pass "no crash or memory-check message in the logs"
else fail "crash or memory-check message in: $bad"; fi

if [ "$EMULATED" != 1 ]; then
	info "free memory: ${MEM_BEFORE} kB before, ${MEM_RUNNING} kB with both nodes running"
	if [ -n "$DVBT_BEFORE" ]; then
		if [ "$DVBT_BEFORE" = "$(dvbt_pids)" ]; then pass "the DVB-T daemons kept running (same processes)"
		else fail "the DVB-T daemons changed while the nodes ran"; fi
	else
		info "no DVB-T daemon was running, so nothing to compare"
	fi
fi

echo
echo "$NPASS passed, $NFAIL failed. Logs: $WORK/<node>/log"
[ "$NFAIL" -eq 0 ]
