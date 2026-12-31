#!/usr/bin/env bash
# Tests the node with a USB radio interface (RADIO=usb) on the build machine: its settings, the USB port as host,
# the rights on the USB devices, and the image's own Asterisk with chan_simpleusb, which finds no interface here.
# What only a board with an interface can show: the port really in host mode, sound, carrier detection, push to talk.
#
# Usage: tools/asl3/test_usb.sh [output/<board>]        (default: output/plutoskyr2_dvbt_asl)

set -u
# shellcheck source=tools/asl3/lib_node.sh
. "$(dirname "${BASH_SOURCE[0]}")/lib_node.sh"
A="$W/a/conf/node.conf"; R="$W/root"
# What asl_node sees of the board. Apart from $R: with a /sys there, libusb would not find the real one.
B="$W/board"
mkdir -p "$W/a/conf" "$R/usr/share" "$B/run" "$B/proc/asound" "$B/sys/bus/platform/devices/ci_hdrc.0" "$B/sys/class/udc/ci_hdrc.0"
for d in usr etc lib; do ln -s "../root/$d" "$B/$d"; done
export ASL_ROOT="$B"
cp -a "$O/target/usr/share/alsa" "$R/usr/share/" 2> /dev/null; check "ALSA's configuration is in the image" $?
export ALSA_CONFIG_DIR="$R/usr/share/alsa"
node() { ASL_CONF="$W/a/conf" ASL_RUN="$W/a/run" "$R/usr/sbin/asl_node" "$@" 2>&1; }
SIM=; trap '[ -z "$SIM" ] || kill "$SIM"; node stop > /dev/null' EXIT

# --------------------------------------------------------------- the settings
base='NODE=1986\nIAX_PORT=14607\nCALLSIGN=N0CALL\nIAX_BIND=127.0.0.1\nLOOKUP=file\nRADIO=usb\n'
try() { printf "$base$2" > "$A"; expect "$1" "$(node check)" "$3"; }
try "a USB radio needs no other setting" "" 'node 1986'
expect "DVB-T keeps the radio chip" "$(node radio)" '^dvbt$'
try "a wrong carrier signal is refused" "USB_COS=vox\n" 'USB_COS must be'
try "a wrong level is refused" "USB_TX_LEVEL=1000\n" 'USB_TX_LEVEL must be'
try "a wrong gain setting is refused" "USB_RX_BOOST=1\n" 'USB_RX_BOOST must be'
try "a wrong tone setting is refused" "USB_DTMF=1\n" 'USB_DTMF must be'
try "a wrong port setting is refused" "USB_HOST=yes\n" 'USB_HOST must be'
printf "$base" > "$A"
expect "the dashboard can change them" "$(printf 'USB_COS=usb\nUSB_RX_LEVEL=321\nUSB_TX_LEVEL=654\nUSB_RX_BOOST=yes\n' | node json set)" '^\{"ok":true\}$'
expect "and reads them back" "$(node json config)" '"usb_host":"auto","usb_cos":"usb","usb_rx_level":"321","usb_tx_level":"654","usb_rx_boost":true,"usb_dtmf":false'

# ------------------------------------------- the radio module on its serial port
Q="$W/sa818"; usb() { node json status | grep -o '"usb":{[^}]*}'; }
rset() { printf "$1" | node json usb_radio_set; }
expect "without the serial port nothing is known of the radio" "$(node json usb_radio)" '^\{"ok":true,"connected":false,"known":false\}$'
expect "and it cannot be set" "$(rset 'SQUELCH=2\n')" '"ok":false.*turn the plug over'
python3 "$TOP/tools/asl3/sa818_sim.py" "$B" "$Q" > "$Q.out" & SIM=$!
until_ok 10 grep -q ready "$Q.out"
expect "the radio's settings are read" "$(node json usb_radio)" '^\{"ok":true,"connected":true,"known":true,"width":"narrow","tx_mhz":"435.0000","rx_mhz":"435.0000","tx_tone":"none","squelch":"1","rx_tone":"none"\}$'
if grep -q DMOSET "$Q.log"; then fail "reading changes nothing"; else pass "reading changes nothing"; fi
expect "the status has the port and the frequency" "$(usb)" '"serial":true,"mhz":"435.0000"'
T="$B/sys/class/tty/ttyUSB1"; mkdir -p "$T" "$B/sys/usbsim/1-2/1-2:1.0/ttyUSB1"; ln -s "$B/sys/usbsim/1-2/1-2:1.0/ttyUSB1" "$T/device"; ln -s /dev/null "$B/dev/ttyUSB1"
echo 1a86 > "$B/sys/usbsim/1-2/idVendor"; echo 55d4 > "$B/sys/usbsim/1-2/idProduct"
expect "another adapter of the same maker does not matter" "$(node json usb_radio)" '"connected":true,"known":true'
echo 7523 > "$B/sys/usbsim/1-2/idProduct"; : > "$Q.log"
expect "with two of the same kind none is asked" "$(node json usb_radio)" '"ok":false.*more than one USB serial adapter'
if [ -s "$Q.log" ]; then fail "and none gets a command"; else pass "and none gets a command"; fi
rm -r "$T" "$B/sys/usbsim/1-2" "$B/dev/ttyUSB1"
expect "frequency, tones, width and squelch are set" "$(rset 'RX_MHZ=446.05\nTX_MHZ=441.05\nWIDTH=wide\nRX_TONE=100.0\nTX_TONE=D023N\nSQUELCH=4\n')" '"width":"wide","tx_mhz":"441.0500","rx_mhz":"446.0500","tx_tone":"D023N","squelch":"4","rx_tone":"100.0"'
expect "in the module's own form" "$(cat "$Q")" '^1,441.0500,446.0500,023N,4,0012$'
expect "a tone may be written shorter" "$(rset 'RX_TONE=100\nTX_TONE=67\n')" '"ok":true.*"tx_tone":"67.0".*"rx_tone":"100.0"'
rset 'TX_TONE=D023N\n' > /dev/null
expect "one setting alone leaves the others" "$(rset 'SQUELCH=2\n'; cat "$Q")" '^1,441.0500,446.0500,023N,2,0012$'
expect "the last tone of the list is right" "$(rset 'TX_TONE=250.3\n'; cat "$Q")" '^1,441.0500,446.0500,0038,2,0012$'
expect "and the first" "$(rset 'TX_TONE=67.0\nRX_TONE=none\n'; cat "$Q")" '^1,441.0500,446.0500,0001,2,0000$'
: > "$Q.log"; rset 'SQUELCH=2\n' > /dev/null; if grep -q DMOSET "$Q.log"; then fail "what it has already is not written again"; else pass "what it has already is not written again"; fi
expect "the volume is set" "$(rset 'VOLUME=6\n'; cat "$Q.log")" '^AT.DMOSETVOLUME=6$'
: > "$Q.log"
for x in RX_MHZ=433,0 TX_MHZ=460 'TX_MHZ=441.0,0000' RX_TONE=69.3 TX_TONE=D999N TX_TONE=0012 SQUELCH=9 VOLUME=0 WIDTH=25 PASSWORD=x; do
	expect "refused: $x" "$(rset "$x\n")" '^\{"ok":false'
done
if grep -q DMOSET "$Q.log"; then fail "none of that reached the radio"; else pass "none of that reached the radio"; fi
expect "a frequency of another band is refused by the radio" "$(rset 'RX_MHZ=146.52\n')" '"ok":false.*radio refused'
echo noise > "$Q.mode"; expect "a stray line before the answer does not matter" "$(node json usb_radio)" '"known":true,"width":"wide"'
echo other > "$Q.mode"; expect "a radio that takes other settings is reported" "$(rset 'SQUELCH=5\n')" '"ok":false.*other settings'
echo silent > "$Q.mode"; expect "and one that does not answer" "$(node json usb_radio)" '"ok":false.*does not answer'
kill "$SIM"; wait "$SIM" 2> /dev/null; SIM=; rm -rf "$B/sys/class/tty" "$B/sys/usbsim" "$B/dev"
expect "with the plug back, the last reading is shown" "$(node json usb_radio)" '"connected":false,"known":true,"width":"narrow","tx_mhz":"433.0000"'
echo 'wide 1 2 "x 3 4' > "$W/a/conf/usb_radio"; expect "but not a file that is damaged" "$(node json usb_radio)" '"known":false\}$'
rm "$W/a/conf/usb_radio"

# --------------------------------------------------------- the node, the port
ROLE="$B/sys/bus/platform/devices/ci_hdrc.0/role"; UDC="$B/sys/class/udc/ci_hdrc.0/state"
echo gadget > "$ROLE"; echo powered > "$UDC"
usb() { node json status | grep -o '"usb":{[^}]*}'; }
up() { node cli "core waitfullybooted" | grep -q 'fully booted'; }
# as after S21misc on a board with a saved password: the group file of an older image
sed -i 's/^\(audio:.*:\).*/\1/' "$R/etc/group"
node start; until_ok 90 up; check "the node starts without an interface" $?
expect "an older group file is put right" "$(grep ^audio: "$R/etc/group")" '^audio:x:[0-9]+:asterisk$'
expect "the port is left alone unless forced" "$(cat "$ROLE")" '^gadget$'
expect "the page says that the port is not a host" "$(usb)" 'no_host'
echo host > "$ROLE"; expect "then that nothing is found" "$(usb)" 'no_device'
mkdir "$B/proc/asound/card2"; echo 1234:5678 > "$B/proc/asound/card2/usbid"
expect "another sound card is not a radio interface" "$(usb)" 'no_device'
echo 0d8c:0014 > "$B/proc/asound/card2/usbid"; expect "nor is one of C-Media that the driver does not take" "$(usb)" 'no_device'
for x in 000d 0012 6a01 013a; do echo 0d8c:$x > "$B/proc/asound/card2/usbid"; expect "0d8c:$x is" "$(usb)" 'ready'; done
expect "both drivers are loaded" "$(node cli module show like usb)" 'chan_simpleusb.so .*Running'
expect "and the one they share" "$(node cli module show like usb)" 'res_usbradio.so .*Running'
expect "the node's radio is the USB interface" "$(node cli rpt show channels 1986)" '^rxchannel *: *SimpleUSB/1986'
expect "with the levels of the settings" "$(grep mixer "$W/a/run/etc/simpleusb.conf"; grep txmix "$W/a/run/etc/simpleusb.conf")" 'rxmixerset = 321'
expect "and its carrier signal" "$(cat "$W/a/run/etc/simpleusb.conf")" '^carrierfrom = usb$'
expect "and its gain" "$(cat "$W/a/run/etc/simpleusb.conf")" '^rxboost = yes$'
tones() { sed -n '/^\[1986\](node-main)/,/^\[/p' "$W/a/run/etc/rpt.conf"; }
expect "telephone tones do not command the node" "$(tones)" '^functions = functions-none$'
expect "without an interface new levels are saved, and it says when they count" "$(printf 'USB_RX_LEVEL=400\nUSB_RX_BOOST=no\n' | node json set)" '"ok":false.*are saved'
expect "they are in the driver's settings" "$(cat "$W/a/run/etc/simpleusb.conf")" 'rxmixerset = 400'
expect "and in node.conf" "$(cat "$A")" '^USB_RX_LEVEL=400'
expect "nor are levels lost that come with the list of callsigns" "$(printf 'DVBT_RX_ALLOW=W1AW\nUSB_RX_LEVEL=410\n' | node json set)" '"ok":false.*levels are saved'
expect "they are in the driver's settings too" "$(cat "$W/a/run/etc/simpleusb.conf")" 'rxmixerset = 410'
expect "the meter says that nothing is connected" "$(node json meter)" '^\{"ok":true,"connected":false,"rx":\{"on":false,"peak":-96.0,"average":-96,"clip":0\},"tx":\{"on":false'
expect "the driver says that it finds no interface" "$(cat "$W"/a/run/log/*)" 'Channel 1986: .*(USB|device)'
pid=$(cat "$W/a/run/run/asterisk.pid")
expect "Asterisk is not root" "$(grep ^Uid "/proc/$pid/status")" "^Uid:[[:space:]]*$(awk -F: '$1 == "asterisk" {print $3}' "$R/etc/passwd")[[:space:]]"
expect "and may use sound and USB devices" "$(grep ^Groups "/proc/$pid/status")" "[[:space:]]$(awk -F: '$1 == "audio" {print $3}' "$R/etc/group")([[:space:]]|\$)"
sleep 10; up && [ "$(cat "$W/a/run/run/asterisk.pid")" = "$pid" ]; check "it goes on running without an interface" $?

# ------------------------------------------------------- a USB port that freezes
C="$B/proc/asound/card2/pcm0c/sub0"; mkdir -p "$C"; echo run > "$W/usbmode"; echo host > "$ROLE"
# before it another chip of the same maker, and an interface that nobody has open
mkdir -p "$B/proc/asound/card0" "$B/proc/asound/card1/pcm0c/sub0"; echo 0d8c:0014 > "$B/proc/asound/card0/usbid"
echo 0d8c:000c > "$B/proc/asound/card1/usbid"; echo closed > "$B/proc/asound/card1/pcm0c/sub0/status"
port() { # what the kernel says of a port that works, is frozen, gives no sound, or whose sound chip nobody has open
	local n=1000 p=48000 m; while m=$(cat "$W/usbmode" 2> /dev/null) && [ "$m" != end ]; do
		case $m in run|closed) n=$((n + 200)); p=$((p + 9600)) ;; deaf) n=$((n + 200)); p=0 ;; esac
		printf ' 34:     %d          0 GIC-0  53 Level     e0002000.usb\n 35:  77  0 GIC-0  54 Level  eth0\n' $n > "$W/irq" && mv "$W/irq" "$B/proc/interrupts"
		if [ "$m" = closed ] || [ "$m" = idle ]; then echo closed; else printf 'state: RUNNING\nhw_ptr      : %d\nappl_ptr    : 5\n' $p; fi > "$W/st" && mv "$W/st" "$C/status"
		sleep 0.2
	done
}
is_role() { [ "$(cat "$ROLE")" = "$1" ]; }
port & PORT=$!; sleep 6; expect "a port that works is not reset" "$(cat "$ROLE") $(usb)" '^host .*"state":"ready".*"resets":0'
echo idle > "$W/usbmode"; sleep 5; expect "nor one whose sound chip nobody has open" "$(cat "$ROLE") $(usb)" '^host .*"resets":0'
if chattr +i "$ROLE" 2> /dev/null; then
	echo run > "$W/usbmode"; sleep 2; echo frozen > "$W/usbmode"; sleep 6; x=$(usb); echo run > "$W/usbmode"; chattr -i "$ROLE"
	expect "a port that cannot be switched off is not said to be off" "$x" '"state":"ready".*"resets":0'
	expect "the log has it once" "$(grep -c 'cannot be switched off' "$W/a/run/log/restarts.log")" '^1$'
	[ ! -e "$B/run/asl_usb_off" ]; check "and nothing waits to be switched on" $?
else
	echo "      | skipped: a port that cannot be switched (chattr does not work here)"
fi
echo run > "$W/usbmode"; sleep 2; echo frozen > "$W/usbmode"
until_ok 6 is_role gadget; check "a frozen port is switched off within seconds" $?
echo run > "$W/usbmode"; until_ok 6 is_role host; check "and on again" $?
sleep 1; expect "the page counts it" "$(usb)" '"state":"ready".*"resets":1'
expect "the log has it" "$(cat "$W/a/run/log/restarts.log")" 'USB port froze: reset'
echo deaf > "$W/usbmode"; until_ok 9 is_role gadget; check "a port without sound is reset too" $?
echo run > "$W/usbmode"; until_ok 6 is_role host; check "and works again" $?
sleep 2; echo frozen > "$W/usbmode"; until_ok 6 is_role gadget; echo run > "$W/usbmode"; sleep 6
expect "at the third time it stays off" "$(cat "$ROLE")" '^gadget$'
expect "and the page says so" "$(usb)" '"state":"frozen".*"resets":3'
node stop > /dev/null; sed -i 's/^RADIO=.*/RADIO=dvbt/' "$A"; node start
expect "without the USB radio a start leaves the port alone" "$(cat "$ROLE")" '^gadget$'; node stop > /dev/null
sed -i 's/^RADIO=.*/RADIO=usb/' "$A"; echo configured > "$UDC"; node start
expect "with a computer on it too, and the page goes on saying it" "$(cat "$ROLE") $(usb)" '^gadget .*"state":"frozen"'
node stop > /dev/null; echo powered > "$UDC"; node start; expect "a start of the node switches it on again" "$(cat "$ROLE") $(usb)" '^host .*"state":"ready".*"resets":0'
echo end > "$W/usbmode"; wait "$PORT"; rm -rf "$B/proc/asound/card2/pcm0c" "$B"/proc/asound/card[01] "$B/proc/interrupts"
t0=$SECONDS; node stop > /dev/null; check "a stop just after a start ends the node" $?
sleep 1; if [ $((SECONDS - t0)) -gt 25 ] || pgrep -f "$W/root/usr/sbin/(asterisk|asl_node)" > /dev/null; then fail "in good time, and leaves nothing behind"; else pass "in good time, and leaves nothing behind"; fi

echo USB_DTMF=yes >> "$A"; node start; if tones | grep -q '^functions'; then fail "unless they are allowed"; else pass "unless they are allowed"; fi
expect "which the dashboard sees" "$(node json config)" '"usb_dtmf":true'; node stop > /dev/null
echo USB_HOST=force >> "$A"; echo gadget > "$ROLE"; echo configured > "$UDC"
expect "a port with a computer on it is not forced" "$(node start; cat "$ROLE")" '^gadget$'; node stop > /dev/null
echo powered > "$UDC"; node start; expect "a free port is" "$(cat "$ROLE")" '^host$'; node stop > /dev/null
sed -i 's/^RADIO=.*/RADIO=dvbt/' "$A"; node start; expect "without the USB radio the port is given back" "$(cat "$ROLE")" '^gadget$'
until_ok 90 up; if node cli module show like usb | grep -q '\.so'; then fail "and no USB driver is loaded"; else pass "and no USB driver is loaded"; fi
expect "nor may Asterisk use the devices" "$(grep ^Groups "/proc/$(cat "$W/a/run/run/asterisk.pid")/status")" '^Groups:[[:space:]]*$'
node stop > /dev/null

# ------------------------------------------- the rights, by the image's own mdev
mkdir -p "$R"/bin "$R/dev" "$R"/sys/devices/{u,s,v} "$R"/sys/dev/char "$R/sys/dev/block"
cp "$W/qemu" "$R/qemu"; cp -a "$O/target/bin/busybox" "$R/bin/"; cp "$O/target/etc/mdev.conf" "$R/etc/"
echo 189:1 > "$R/sys/devices/u/dev"; printf 'MAJOR=189\nMINOR=1\nDEVNAME=bus/usb/001/002\n' > "$R/sys/devices/u/uevent"
echo 116:9 > "$R/sys/devices/s/dev"; printf 'MAJOR=116\nMINOR=9\nDEVNAME=snd/pcmC2D0p\n' > "$R/sys/devices/s/uevent"
echo 189:10 > "$R/sys/devices/v/dev"; printf 'MAJOR=189\nMINOR=10\nDEVNAME=bus/usb/001/011\n' > "$R/sys/devices/v/uevent"
echo 0d8c > "$R/sys/devices/u/idVendor"; echo 0012 > "$R/sys/devices/u/idProduct"; echo 0bda > "$R/sys/devices/v/idVendor"; echo 2838 > "$R/sys/devices/v/idProduct"
# the script of the rule runs in the image's busybox too: each program it needs is a small one that starts that
printf '#include <unistd.h>\n#include <string.h>\nint main(int c, char** v) { char* a[32] = {"/qemu", "/bin/busybox"}; char* b = strrchr(v[0], 47); a[2] = b ? b + 1 : v[0];\nfor (int i = 1; i < c && i < 28; i++) a[i + 2] = v[i]; execv(a[0], a); return 127; }\n' > "$W/bb.c"
gcc -static -O1 "$W/bb.c" -o "$R/bin/sh" || { echo "ERROR no static program can be built" >&2; exit 2; }
cp "$R/bin/sh" "$R/bin/chgrp"; mkdir -p "$R/lib/mdev"; cp "$O/target/lib/mdev/usb_radio.sh" "$R/lib/mdev/"
ln -s ../../devices/v "$R/sys/dev/char/189:10"
ln -s ../../devices/u "$R/sys/dev/char/189:1"; ln -s ../../devices/s "$R/sys/dev/char/116:9"
other() { stat -c '%g %a' "$R/dev/bus/usb/001/011" 2>&1; }
gid=$(awk -F: '$1 == "audio" {print $3}' "$R/etc/group")
rights() { stat -c '%g %a' "$R/dev/bus/usb/001/002" "$R/dev/snd/pcmC2D0p" 2>&1 | tr '\n' ' '; }
chroot "$R" /qemu /bin/busybox mdev -s; expect "at start the devices belong to the group audio" "$(rights)" "^$gid 660 $gid 660 \$"
expect "but not a USB device that is no radio interface" "$(other)" "^0 660\$"
rm -rf "$R/dev/bus" "$R/dev/snd"
ACTION=add DEVPATH=/devices/u DEVNAME=bus/usb/001/002 SUBSYSTEM=usb MAJOR=189 MINOR=1 chroot "$R" /qemu /bin/busybox mdev
ACTION=add DEVPATH=/devices/s DEVNAME=snd/pcmC2D0p SUBSYSTEM=sound MAJOR=116 MINOR=9 chroot "$R" /qemu /bin/busybox mdev
expect "and when one is plugged in" "$(rights)" "^$gid 660 $gid 660 \$"
ACTION=add DEVPATH=/devices/v DEVNAME=bus/usb/001/011 SUBSYSTEM=usb MAJOR=189 MINOR=10 chroot "$R" /qemu /bin/busybox mdev
expect "and that not either" "$(other)" "^0 660\$"

echo
echo "$NPASS passed, $NFAIL failed. Logs: $W"
rm -r "${W:?}/root" "${W:?}/board" "${W:?}/qemu"
[ "$NFAIL" -eq 0 ]
