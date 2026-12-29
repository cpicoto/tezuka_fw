#!/bin/sh
# Loading the FPGA file with the DVB-T2 decoder (t2fpga/dvbt_t2fpga start) on a PC: ordinary files in place of the
# drivers and the FPGA manager. The transmit driver attaches only after the receive driver, as on the boards, and
# only from the attempt DDS_AT on. The LibreSDR's gpsdo_boot.sh runs as it is, on a small model of the clock control
# that the load resets. Needs no root. Use: test/t2fpga.sh [script]
S=${1:-$(dirname "$0")/../t2fpga/dvbt_t2fpga}
G=$(dirname "$0")/../../../board/tezuka/libre/overlay/usr/sbin/gpsdo_boot.sh
T=$(mktemp -d) && [ -d "$T" ] || exit 1
trap 'stop_clock; rm -rf "${T:?}"' EXIT; fail=0
stop_clock() { [ ! -e "$T/gpsdo.pid" ] || kill "$(cat "$T/gpsdo.pid")" 2> /dev/null; rm -f "${T:?}/gpsdo.pid"; }
export T; mkdir "$T/bin" || exit 1
DDS=79024000.cf-ad9361-dds-core-lpc

# the script with its paths under $T, and a command in place of the write to a driver's bind or unbind file
sed -e "s|^FW=/|FW=$T/|" -e "s|^MGR=/|MGR=$T/|" -e "s|^DRV=/|DRV=$T/|" -e "s|^PHY=/|PHY=$T/|" \
	-e 's|echo "$2" > "$DRV/$1/$3"|fake_bind "$1" "$2" "$3"|' "$S" > "$T/script"
[ "$(grep -c "=$T/" "$T/script")" = 4 ] && [ "$(grep -c fake_bind "$T/script")" = 1 ] ||
	{ echo "FAIL the script has changed, adapt this test"; exit 1; }

cat > "$T/bin/fake_bind" <<'EOF'
#!/bin/sh
D=${T:?}/sys/bus/platform/drivers
echo "$3 $2" >> "$T/log"
[ "$3" = bind ] || exec rm "$D/$1/$2"
[ "$2" != 7c400000.dma ] || rm -f "$T/ctrl" "$T/set"     # the FPGA file is in: its registers are reset
if [ "$1" = cf_axi_dds ]; then
	n=$(grep -c "^bind $2" "$T/log")
	[ -e "$D/cf_axi_adc/79020000.cf-ad9361-lpc" ] || [ "$DDS_EARLY" = 1 ] || { echo "No such device" >&2; exit 1; }
	[ "$n" -ge "$DDS_AT" ] || { echo "No such device" >&2; exit 1; }
fi
: > "$D/$1/$2"
EOF
cat > "$T/bin/devmem" <<'EOF'
#!/bin/sh
# the capability register, and the clock control: with REF a reference of 10 MHz, on frequency at the code 36000
[ "$1" != 0x43C30020 ] || { echo "$CAP"; exit; }
echo clock >> "$T/log"
ctrl=$(cat "$T/ctrl" 2> /dev/null || echo 0x0001F1F0); set=$(cat "$T/set" 2> /dev/null || echo 0x28000000)
if [ $((ctrl & 1)) = 1 ]; then dac=$((set & 0xFFFF)); else dac=$((set >> 16)); fi
ref=0; [ ! -e "$T/ref" ] || ref=1
err=$(((dac - 36000) / 52)); lock=0; [ $ref$((ctrl & 1))$((err / 3)) != 100 ] || lock=1
case "$1:$3" in
	0x43C00000:?*) echo "$3" > "$T/ctrl" ;;
	0x43C00004:?*) echo "$3" > "$T/set" ;;
	0x43C00000:) echo "$ctrl" ;;
	0x43C00004:) echo "$set" ;;
	0x43C00008:) printf '0x%08X\n' $dac ;;
	0x43C00010:) echo $((ref * 2 + lock)) ;;
	0x43C00018:) echo $((err & 0xFFFFFFFF)) ;;
esac
EOF
cat > "$T/bin/killall" <<'EOF'
#!/bin/sh
echo "kill $1" >> "$T/log"
[ -e "$T/gpsdo.pid" ] && kill "$(cat "$T/gpsdo.pid")" && exec /bin/sleep 0.2
EOF
sed -e "1a echo \$\$ > $T/gpsdo.pid" -e "s|/tmp/gpsdo_boot.log|$T/gpsdo.log|" -e '/logger -t/s|logger -t.*;|:;|' "$G" > "$T/gpsdo_boot.sh"
chmod +x "$T/gpsdo_boot.sh"
printf '#!/bin/sh\necho reboot >> "$T/log"\n' > "$T/bin/reboot"
printf '#!/bin/sh\n[ "$1" = 1 ] || exec /bin/sleep 0.1\necho sleep >> "$T/log"\n' > "$T/bin/sleep"
printf '#!/bin/sh\necho fpga\n' > "$T/bin/xz"
chmod +x "$T/bin/"*
PATH=$T/bin:$PATH
export DVBT_T2FPGA_CONF="$T/conf" DVBT_T2FPGA_BIT="$T/bit" DVBT_T2FPGA_ACTIVE="$T/active" DDS_AT DDS_EARLY CAP
export DVBT_T2FPGA_GPSDO="$T/none"

is() { if [ "$2" = "$3" ]; then echo "PASS $1"; else echo "FAIL $1: got '$2', expected '$3'"; fail=1; fi; }
there() { if [ -e "$1" ]; then echo yes; else echo no; fi; }

run() { # name DDS_AT DDS_EARLY CAP | expected: exit code, transmit driver, waits, active, trying file, restart
	DDS_AT=$2 DDS_EARLY=$3 CAP=$4
	rm -rf "${T:?}/conf" "${T:?}/sys" "${T:?}/active" "${T:?}/log"
	mkdir -p "$T/conf" "$T/sys/class/fpga_manager/fpga0" "$T/sys/bus/iio/devices/iio:device0"
	for d in cf_axi_adc/79020000.cf-ad9361-lpc cf_axi_dds/$DDS dma-axi-dmac/7c400000.dma dma-axi-dmac/7c420000.dma; do
		mkdir -p "$T/sys/bus/platform/drivers/${d%/*}"; : > "$T/sys/bus/platform/drivers/$d"
	done
	echo operating > "$T/sys/class/fpga_manager/fpga0/state"
	: > "$T/bit"; : > "$T/conf/t2_decoder"
	out=$(sh "$T/script" start 2>&1); rc=$?
	is "$1" "$rc $(there "$T/sys/bus/platform/drivers/cf_axi_dds/$DDS") $(grep -c sleep "$T/log") $(there "$T/active") $(there "$T/conf/t2_decoder.trying") $(grep -c reboot "$T/log")" "$5"
}

run "transmit driver back at once: no wait" 1 1 0x100 "0 yes 0 yes no 0"
run "back only after the receive driver: one more attempt" 1 0 0x100 "0 yes 1 yes no 0"
run "back at the last attempt" 6 0 0x100 "0 yes 5 yes no 0"
run "never back: failed, restart with the normal file" 99 0 0x100 "1 no 5 no yes 1"
case "$out" in *"no transmit driver"*FAIL*) echo "PASS and it says why" ;; *) echo "FAIL it does not say why: $out"; fail=1 ;; esac
run "no decoder in the FPGA file: failed as before" 1 1 0x0 "1 yes 0 no yes 1"
sh "$T/script" start > /dev/null; is "the next start skips the file" "$? $(grep -c reboot "$T/log")" "1 1"
is "a board without the clock control: nothing stopped or read" "$(grep -cE "kill|clock" "$T/log")" 0

dac() { printf '%d' "$(devmem 0x43C00008 32)"; }
settle() { # code, mode (1 = held by hand, 0 = loop): wait until the clock control is there
	n=0; while [ $((n += 1)) -lt 60 ]; do
		[ "$(dac) $(($(devmem 0x43C00000 32) & 1))" != "$1 $2" ] || break; /bin/sleep 0.1
	done
	/bin/sleep 0.3; echo "$(dac) $(($(devmem 0x43C00000 32) & 1))"
}
order() { # the stop comes before the first driver goes, and nobody reads the clock control until the last one is back
	awk '/^kill/ { k = 1 } /^unbind/ { if (!k) bad = 1; busy = 1 } /^clock/ { if (busy) c++ } /^bind/ { if (c) bad = 1 }
		END { print bad ? "wrong" : "right" }' "$T/log"
}
clock() { # name, reference before, reference after, code and mode expected before and after
	stop_clock; rm -f "${T:?}/ctrl" "${T:?}/set" "${T:?}/ref"; DVBT_T2FPGA_GPSDO=$T/gpsdo_boot.sh
	[ "$2" = 0 ] || : > "$T/ref"
	if [ "$2" = 0 ]; then "$T/gpsdo_boot.sh" > /dev/null 2>&1 & else "$T/gpsdo_boot.sh" > /dev/null 2>&1; fi
	is "$1: before the load" "$(settle $4)" "$4"
	[ "$3" = 1 ] || rm -f "${T:?}/ref"
	run "$1: loaded" 1 0 0x100 "0 yes 1 yes no 0"
	is "$1: order of the steps" "$(order)" right
	is "$1: after the load" "$(settle $5)" "$5"
}
clock "no reference, first run still waiting" 0 0 "35570 1" "35570 1"
clock "first run finished, then no reference" 1 0 "35986 0" "35570 1"
clock "with a reference" 1 1 "35986 0" "35986 0"
exit $fail
