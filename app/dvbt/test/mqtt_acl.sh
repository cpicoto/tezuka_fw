#!/bin/bash
# DVB-T images without network SDR access: what a client on the network can make the board do over MQTT.
# Runs the broker with the board's rules, and the command loop of api_controller.sh with a parse_cmd that writes
# down what it was given. Needs mosquitto and its clients (MOSQ: folder with usr/sbin and usr/bin of an unpacked one).
cd "$(dirname "$0")/../../../board/tezuka/common/overlay_tezuka" || exit 1
B=${MOSQ:+$MOSQ/usr/sbin/}mosquitto; P=${MOSQ:+$MOSQ/usr/bin/}mosquitto_pub; S=${MOSQ:+$MOSQ/usr/bin/}mosquitto_sub
command -v "$B" > /dev/null && command -v "$P" > /dev/null || { echo "FAIL mqtt_acl.sh: no mosquitto here"; exit 1; }
T=$(mktemp -d); trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$T"' EXIT; fail=0; NET=18831; LOC=18832
chmod 755 "$T"; cp etc/mosquitto/dvbt.acl "$T/acl"; chmod 644 "$T/acl"
printf 'per_listener_settings true\nlistener %d 127.0.0.1\nallow_anonymous true\nlistener %d 127.0.0.1\nallow_anonymous true\nacl_file %s/acl\n' $LOC $NET "$T" > "$T/conf"
"$B" -c "$T/conf" > "$T/broker.log" 2>&1 &
CMD_SEQ_FILE=$T/seq
eval "$(sed -n '/^cmd_loop ()/,/^}/p;/^parse_cmd ()/,/^  local val/p' root/api_controller.sh)
 printf '%s=%q\n' \"\$cmd\" \"\$val\" >> \"$T/got\"; }"
eval "$(grep -o 'mosquitto_sub -F .* -i' root/api_controller.sh | sed 's/^mosquitto_sub/FMT=(/; s/ -i$/ )/')"
sleep 0.5; "$S" -p $LOC "${FMT[@]}" -t 'cmd/#' 2>/dev/null | cmd_loop &
sleep 0.5; : > "$T/got"
sent() { "$P" -p "$1" -t "$2" -s 2>/dev/null; sleep 0.15; }
empty() { "$P" -p "$1" -t "$2" -n; sleep 0.15; }
is() {   # name, what the board must have got (empty: nothing)
    local g; g=$(cat "$T/got"); : > "$T/got"
    if [ "$g" = "$2" ]; then echo "PASS $1"; else echo "FAIL $1: got '$g'"; fail=1; fi
}
# "refused" below means something only if commands arrive at all
printf hello | sent $NET cmd/operator/name; is "a permitted command arrives" "operator/name=hello"
[ $fail = 0 ] || { cat "$T/broker.log"; echo "FAILED: the broker or the loop does not run"; exit 1; }
for t in tx/active tx/frequency rx/frequency rx/loopback main/freq_correction main/ensm_mode system/clkref/source system/clkref/mode \
         system/kalibrate/run system/iqtape siggen/enable gpio/ptt; do printf 0 | sent $NET cmd/$t; is "network: $t refused" ""; done
printf 0 | sent $NET cmd/cmd/tx/active; is "network: a second cmd/ stays in the name" "cmd/tx/active=0"
printf 0 | sent $NET cmd/cmd/cmd/main/freq_correction; is "network: a third one too" "cmd/cmd/main/freq_correction=0"
printf 'test\ncmd/tx/active 0' | sent $NET cmd/operator/name; is "network: a line break starts no other command" "operator/name=$(printf %q $'test\ncmd/tx/active 0')"
printf 'a\nx30 cmd/tx/active\nb' | sent $NET cmd/operator/name; is "network: nor in the format of the loop" "operator/name=$(printf %q $'a\nx30 cmd/tx/active\nb')"
printf 'x\0y\\x0acmd/tx/active 0' | sent $NET cmd/operator/name; is "network: nor with a zero byte or an escape" "operator/name=$(printf %q 'xy\x0acmd/tx/active 0')"
printf 'My board' | sent $NET cmd/operator/name; is "network: a name with a space" "operator/name=My\\ board"
empty $NET cmd/operator/name; is "network: an empty name" "operator/name=''"
printf 1 | sent $LOC cmd/tx/active; is "board itself: tx/active" "tx/active=1"
empty $LOC cmd/system/getenv; is "board itself: an empty payload" "system/getenv=\\(null\\)"
printf '%s\n' '[{"a":"\u00fc %d \n"}]' | sent $LOC cmd/bandplan/data; is "board itself: JSON as it was sent" "bandplan/data=$(printf %q '[{"a":"\u00fc %d \n"}]')"
t0=$SECONDS; head -c 300000 /dev/zero | tr '\0' A | sent $LOC cmd/classifier/templates; for _ in $(seq 40); do [ -s "$T/got" ] && break; sleep 0.1; done
[ "$(wc -c < "$T/got")" = 300022 ]; if [ $? = 0 ]; then echo "PASS board itself: 300 kB in one message, $((SECONDS - t0)) s"; else echo "FAIL 300 kB: $(wc -c < "$T/got")"; fail=1; fi
[ $fail = 0 ] && echo "ALL PASS" || echo "FAILED"
exit $fail
