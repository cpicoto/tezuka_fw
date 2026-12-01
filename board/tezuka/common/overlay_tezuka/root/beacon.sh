#!/bin/bash
# beacon.sh -- beacon scheduler for tezuka_beacon, driven over MQTT.
#
#   cmd/beacon/config  <json>   merge into the configuration (persisted)
#   cmd/beacon/enable  0|1      enable / disable the periodic beacon
#   cmd/beacon/run     any      run one full beacon cycle now
#   cmd/beacon/test    <mode>   transmit one mode once now (cw, rtty, ...)
#   cmd/beacon/stop    any      abort the current transmission/cycle
#
#   state/beacon/config  state/beacon/status  state/beacon/bands
#   state/beacon/caps    (all retained JSON)

CONF=${BEACON_CONF:-/mnt/jffs2/beacon.json}
BIN=${BEACON_BIN:-/usr/bin/tezuka_beacon}
REQ=/tmp/beacon.req
ABORT=/tmp/beacon.abort
TXPID=/tmp/beacon_tx.pid
TXLOG=/tmp/beacon_tx.log
MODES="cw rtty ft8 q65 sstv fmtv amtv"

DEFAULT_CONF='{
 "enabled": false, "interval": 600, "callsign": "", "locator": "",
 "use_gps": true, "region": 1,
 "plan": "direct", "xvtr_lo": 0, "xvtr_side": "low",
 "off_a": 50000, "off_b": 40000, "tx2_level": 0.5,
 "gain": -10, "gain2": -10, "level": 0.7,
 "modes": {
  "cw":   {"enabled": true,  "freq": 144400000, "wpm": 20, "tail": 0,
           "text": "VVV DE {CALL} {LOC} {TIME}Z"},
  "rtty": {"enabled": false, "freq": 144600000, "baud": 45.45, "shift": 170,
           "text": "RYRYRY DE {CALL} {LOC} {DATE} {TIME}Z"},
  "ft8":  {"enabled": false, "freq": 144174000, "audio": 1500,
           "text": "CQ {CALL} {GRID4}"},
  "q65":  {"enabled": false, "freq": 144116000, "audio": 1500, "period": 60,
           "sub": "A", "text": "CQ {CALL} {GRID4}"},
  "sstv": {"enabled": false, "freq": 144500000, "sstv": "r36", "fm": false,
           "lines": "{CALL}|{LOC}|{DATE} {TIME}Z|{FREQ} MHZ"},
  "fmtv": {"enabled": false, "freq": 1255000000, "std": "pal", "dev": 2000000,
           "sound": 6500000, "duration": 30,
           "lines": "{CALL}|{LOC}|{DATE} {TIME}Z|FM-TV {FREQ} MHZ"},
  "amtv": {"enabled": false, "freq": 434250000, "std": "pal", "sound": 5500000,
           "duration": 30, "lines": "{CALL}|{LOC}|{DATE} {TIME}Z|AM-TV {FREQ} MHZ"}
 }
}'

# Amateur bands (Hz) per IARU region: name lo hi regions. The SDR covers
# 70 MHz .. 6 GHz directly; 10 GHz via the doubler plan or a transverter,
# 24 GHz via a transverter.
BANDS='4m 70000000 70500000 1
2m 144000000 146000000 1
2m 144000000 148000000 23
1.25m 222000000 225000000 2
70cm 430000000 440000000 13
70cm 420000000 450000000 2
33cm 902000000 928000000 2
23cm 1240000000 1300000000 123
13cm 2300000000 2450000000 123
9cm 3400000000 3475000000 1
9cm 3300000000 3500000000 23
6cm 5650000000 5850000000 123
3cm 10000000000 10500000000 123
1.2cm 24000000000 24250000000 123'

pub () {
	/usr/bin/mosquitto_pub -r -i "tezuka_beacon_p$$" -t "state/beacon/$1" -m "$2" 2>/dev/null
}

conf_get () {
	jq -r "$1" "$CONF" 2>/dev/null
}

# Status: current activity plus the outcome of the last transmission.
# Published (retained) only when it changes.
ST_STATE=idle ST_MODE="" ST_FREQ=0 NEXT=0
LAST_RESULT="" LAST_MODE="" LAST_MSG="" LAST_TIME=0 ST_PUBLISHED="" ST_KEY=""

status () { # state [mode freq]
	ST_STATE=$1 ST_MODE=${2:-} ST_FREQ=${3:-0}
	local js key="$1|${2:-}|${3:-0}|$NEXT|$LAST_TIME|$LAST_RESULT"
	[ "$key" = "$ST_KEY" ] && return
	ST_KEY=$key
	js=$(jq -cn --arg s "$ST_STATE" --arg m "$ST_MODE" --argjson f "${ST_FREQ:-0}" \
		--argjson next "${NEXT:-0}" --arg lr "$LAST_RESULT" --arg lm "$LAST_MODE" \
		--arg msg "$LAST_MSG" --argjson lt "${LAST_TIME:-0}" \
		'{state:$s, mode:$m, freq:$f, next:$next,
		  last:{result:$lr, mode:$lm, msg:$msg, time:$lt}}')
	[ "$js" = "$ST_PUBLISHED" ] && return
	ST_PUBLISHED=$js
	pub status "$js"
}

result () { # result mode msg
	LAST_RESULT=$1 LAST_MODE=$2 LAST_MSG=$3 LAST_TIME=$(date +%s)
}

init_conf () {
	mkdir -p "${CONF%/*}"
	if ! jq -e . "$CONF" >/dev/null 2>&1; then
		printf '%s\n' "$DEFAULT_CONF" > "$CONF"
	else
		# Add keys introduced by newer firmware, keep the user's values.
		local tmp="$CONF.tmp"
		jq --argjson d "$DEFAULT_CONF" '$d * .' "$CONF" > "$tmp" && mv "$tmp" "$CONF"
	fi
}

publish_conf () {
	pub config "$(jq -c . "$CONF")"
}

publish_bands () {
	local region
	region=$(conf_get '.region')
	pub bands "$(printf '%s\n' "$BANDS" | awk -v r="${region:-1}" '
		index($4, r) { printf "%s{\"name\":\"%s\",\"lo\":%s,\"hi\":%s}", n++ ? "," : "[", $1, $2, $3 }
		END { print n ? "]" : "[]" }')"
}

publish_caps () {
	local caps
	caps=$("$BIN" --info 2>/dev/null)
	[ -n "$caps" ] || caps='{"tx2":false,"interp":false,"rate":0}'
	pub caps "$caps"
}

in_band () { # freq
	local region
	region=$(conf_get '.region')
	printf '%s\n' "$BANDS" | awk -v f="$1" -v r="${region:-1}" '
		index($4, r) && f >= $2 && f <= $3 { ok = 1 } END { exit !ok }'
}

# ----------------------------------------------------------------------------
# Identity, position and time
# ----------------------------------------------------------------------------
LAT="" LON="" LOC="" CALL=""

resolve_identity () {
	local gps fix loc lat lon raw
	CALL=$(conf_get '.callsign')
	[ -n "$CALL" ] || CALL=$(timeout 3 fw_printenv -n call 2>/dev/null)
	CALL=${CALL^^}
	[ -n "$CALL" ] || CALL="NOCALL"
	LOC=$(conf_get '.locator')
	[ -n "$LOC" ] || LOC=$(timeout 3 fw_printenv -n locator 2>/dev/null)
	LAT="" LON=""
	gps=$(conf_get '.use_gps')
	if [ "$gps" = "true" ]; then
		raw=$(timeout 3 gpspipe -w -n 15 2>/dev/null | grep -m1 '"class":"TPV"')
		fix=$(printf '%s' "$raw" | awk -F'"mode":' 'NF>1{split($2,a,/[^0-9]/);print a[1]}')
		if [ "${fix:-0}" -ge 2 ]; then
			lat=$(printf '%s' "$raw" | awk -F'"lat":' 'NF>1{split($2,a,/[,}]/);print a[1]}')
			lon=$(printf '%s' "$raw" | awk -F'"lon":' 'NF>1{split($2,a,/[,}]/);print a[1]}')
			if [ -n "$lat" ] && [ -n "$lon" ]; then
				LAT=$lat LON=$lon
				LOC=$(awk -v la="$lat" -v lo="$lon" 'BEGIN {
					lo += 180; la += 90
					printf "%c%c%d%d%c%c", 65+int(lo/20), 65+int(la/10),
					       int((lo%20)/2), int(la%10), 65+int((lo%2)*12), 65+int((la%1)*24) }')
			fi
		fi
	fi
	LOC=${LOC^^}
	# No GPS: position from the centre of the locator square.
	if [ -z "$LAT" ] && [ ${#LOC} -ge 4 ]; then
		read -r LAT LON < <(awk -v l="$LOC" 'BEGIN {
			A = "ABCDEFGHIJKLMNOPQRSTUVWX"
			lo = (index(A, substr(l,1,1)) - 1) * 20 - 180 + substr(l,3,1) * 2
			la = (index(A, substr(l,2,1)) - 1) * 10 - 90 + substr(l,4,1)
			if (length(l) >= 6) {
				lo += (index(A, substr(l,5,1)) - 1) / 12 + 1/24
				la += (index(A, substr(l,6,1)) - 1) / 24 + 1/48
			} else { lo += 1; la += 0.5 }
			printf "%.4f %.4f\n", la, lo }')
	fi
}

expand () { # template freq mode
	local s="$1" mhz
	mhz=$(awk -v f="$2" 'BEGIN { printf "%.3f", f / 1e6 }')
	s=${s//\{CALL\}/$CALL}
	s=${s//\{LOC\}/$LOC}
	s=${s//\{GRID4\}/${LOC:0:4}}
	s=${s//\{LAT\}/$(printf '%.4f' "${LAT:-0}" 2>/dev/null)}
	s=${s//\{LON\}/$(printf '%.4f' "${LON:-0}" 2>/dev/null)}
	s=${s//\{TIME\}/$(date -u +%H:%M)}
	s=${s//\{HHMM\}/$(date -u +%H%M)}
	s=${s//\{DATE\}/$(date -u +%Y-%m-%d)}
	s=${s//\{FREQ\}/$mhz}
	s=${s//\{MODE\}/${3^^}}
	printf '%s' "$s"
}

# ----------------------------------------------------------------------------
# Transmission
# ----------------------------------------------------------------------------
tx_irq_count () {
	grep "7c42" /proc/interrupts 2>/dev/null | awk '{ s += $2 + $3 } END { print s + 0 }'
}

# Someone else (DATV, maia, iio clients) is streaming to the DAC.
tx_busy () {
	local a b
	[ -e /tmp/ptt_hold ] && return 1
	a=$(tx_irq_count)
	sleep 1
	b=$(tx_irq_count)
	[ "$b" -gt "$a" ]
}

tx_mode () { # mode
	local m="$1" j freq args=() now at period t
	j=$(jq -c --arg m "$m" '.modes[$m] // empty' "$CONF")
	[ -n "$j" ] || return 1
	freq=$(jq -r '.freq' <<<"$j" | awk '{ printf "%.0f", $1 }')

	if ! in_band "$freq"; then
		result error "$m" "$freq Hz is outside the amateur bands (region $(conf_get .region))"
		return 1
	fi
	if tx_busy; then
		result busy "$m" "transmitter in use by another application"
		return 1
	fi
	resolve_identity

	args=(--mode "$m" --freq "$freq"
	      --plan "$(conf_get .plan)" --gain "$(conf_get .gain)" --gain2 "$(conf_get .gain2)"
	      --level "$(conf_get .level)" --tx2-level "$(conf_get .tx2_level)")
	case "$(conf_get .plan)" in
	xvtr) args+=(--xvtr-lo "$(conf_get .xvtr_lo)" --xvtr-side "$(conf_get .xvtr_side)") ;;
	doubler)
		case "$m" in
		fmtv|amtv) ;;
		*) args+=(--off-a "$(conf_get .off_a)" --off-b "$(conf_get .off_b)") ;;
		esac ;;
	esac

	now=$(date +%s)
	at=$((now + 2))
	case "$m" in
	cw)
		args+=(--text "$(expand "$(jq -r .text <<<"$j")" "$freq" "$m")"
		       --wpm "$(jq -r .wpm <<<"$j")" --cw-tail "$(jq -r .tail <<<"$j")") ;;
	rtty)
		args+=(--text "$(expand "$(jq -r .text <<<"$j")" "$freq" "$m")"
		       --rtty-baud "$(jq -r .baud <<<"$j")" --rtty-shift "$(jq -r .shift <<<"$j")") ;;
	ft8|q65)
		period=15
		[ "$m" = q65 ] && period=$(jq -r .period <<<"$j")
		args+=(--text "$(expand "$(jq -r .text <<<"$j")" "$freq" "$m")" --audio "$(jq -r .audio <<<"$j")")
		[ "$m" = q65 ] && args+=(--q65-period "$period" --q65-sub "$(jq -r .sub <<<"$j")")
		# Next period boundary at least 3 s away (PTT and setup lead time).
		t=$(( (now + 3 + period - 1) / period * period ))
		# WSJT-X: start 0.5 s into the period (1 s for Q65 periods >= 60 s)
		if [ "$m" = q65 ] && [ "$period" -ge 60 ]; then at=$((t + 1)); else at="$t.5"; fi ;;
	sstv)
		args+=(--text "$(expand "$(jq -r .lines <<<"$j")" "$freq" "$m")" --sstv "$(jq -r .sstv <<<"$j")")
		[ "$(jq -r .fm <<<"$j")" = true ] && args+=(--fm) ;;
	fmtv|amtv)
		args+=(--text "$(expand "$(jq -r .lines <<<"$j")" "$freq" "$m")"
		       --tv "$(jq -r .std <<<"$j")" --duration "$(jq -r .duration <<<"$j")")
		t=$(jq -r '.sound // 0' <<<"$j")
		[ "${t%.*}" -gt 0 ] 2>/dev/null && args+=(--tv-sound "$t")
		[ "$m" = fmtv ] && args+=(--tv-dev "$(jq -r .dev <<<"$j")") ;;
	esac
	args+=(--at "$at")

	status tx "$m" "$freq"
	"$BIN" "${args[@]}" >"$TXLOG" 2>&1 &
	echo $! > "$TXPID"
	wait $!
	t=$?
	rm -f "$TXPID"
	if [ -e "$ABORT" ]; then
		result stopped "$m" "stopped by user"
		return 1
	fi
	if [ "$t" -ne 0 ]; then
		result error "$m" "$(grep -v '^ ' "$TXLOG" | tail -n 1)"
		return 1
	fi
	result ok "$m" "$(head -n 1 "$TXLOG")"
	return 0
}

run_cycle () {
	local m
	rm -f "$ABORT"
	for m in $MODES; do
		[ -e "$ABORT" ] && break
		[ "$(conf_get ".modes.$m.enabled")" = true ] || continue
		tx_mode "$m"
	done
}

# ----------------------------------------------------------------------------
# MQTT command handling (background)
# ----------------------------------------------------------------------------
conf_merge () { # jq filter args...
	local tmp="$CONF.tmp"
	if jq "$@" "$CONF" > "$tmp" 2>/dev/null && jq -e . "$tmp" >/dev/null 2>&1; then
		mv "$tmp" "$CONF"
		publish_conf
		publish_bands
		return 0
	fi
	rm -f "$tmp"
	return 1
}

handle_cmd () { # topic payload
	local cmd="${1#cmd/beacon/}" val="$2"
	case "$cmd" in
	config)
		jq -e 'type == "object"' <<<"$val" >/dev/null 2>&1 &&
			conf_merge --argjson v "$val" '. * $v' ;;
	enable)
		case "$val" in 1|true|on) val=true ;; *) val=false ;; esac
		conf_merge --argjson v "$val" '.enabled = $v'
		echo "wake" > "$REQ" ;;
	run)
		echo "run" > "$REQ" ;;
	test)
		case " $MODES " in *" $val "*) echo "test $val" > "$REQ" ;; esac ;;
	stop)
		touch "$ABORT"
		rm -f "$REQ"
		[ -f "$TXPID" ] && kill "$(cat "$TXPID")" 2>/dev/null ;;
	esac
}

# ----------------------------------------------------------------------------
# Main
# ----------------------------------------------------------------------------
if [ ! -x "$BIN" ]; then
	echo "beacon: $BIN missing" >&2
	exit 0
fi
init_conf
rm -f "$REQ" "$ABORT" "$TXPID"
publish_conf
publish_bands
publish_caps
status idle

(
	while true; do
		/usr/bin/mosquitto_sub -v -i "tezuka_beacon_s" -t "cmd/beacon/#" 2>/dev/null |
			while read -r topic payload; do
				handle_cmd "$topic" "$payload"
			done
		sleep 2
	done
) &

CONF_MTIME="" enabled=false interval=600
while true; do
	now=$(date +%s)
	mt=$(stat -c "%Y %s" "$CONF" 2>/dev/null || date -r "$CONF" +%s 2>/dev/null)
	if [ "$mt" != "$CONF_MTIME" ]; then
		CONF_MTIME=$mt
		read -r enabled interval < <(jq -r '"\(.enabled) \(.interval)"' "$CONF" 2>/dev/null)
		[ "${interval:-0}" -ge 60 ] 2>/dev/null || interval=600
		NEXT=0
	fi
	if [ -e "$REQ" ]; then
		req=$(cat "$REQ")
		rm -f "$REQ"
		case "$req" in
		run) run_cycle ;;
		test\ *) rm -f "$ABORT"; tx_mode "${req#test }" ;;
		esac
		NEXT=0
	fi
	if [ "$enabled" = true ]; then
		# Cycles start on multiples of the interval (e.g. every 10 min at :00).
		[ "$NEXT" -gt 0 ] || NEXT=$(( (now / interval + 1) * interval ))
		if [ "$now" -ge "$NEXT" ]; then
			run_cycle
			now=$(date +%s)
			NEXT=$(( (now / interval + 1) * interval ))
		fi
		status waiting
	else
		NEXT=0
		status disabled
	fi
	sleep 1
done
