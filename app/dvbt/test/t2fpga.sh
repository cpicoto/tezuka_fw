#!/bin/sh
# Loading the FPGA file with the DVB-T2 decoder (t2fpga/dvbt_t2fpga start) on a PC: ordinary files in place of the
# drivers and the FPGA manager. The transmit driver attaches only after the receive driver, as on the boards, and
# only from the attempt DDS_AT on. Needs no root. Use: test/t2fpga.sh [script]
S=${1:-$(dirname "$0")/../t2fpga/dvbt_t2fpga}
T=$(mktemp -d) && [ -d "$T" ] || exit 1
trap 'rm -rf "${T:?}"' EXIT; fail=0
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
if [ "$1" = cf_axi_dds ]; then
	n=$(grep -c "^bind $2" "$T/log")
	[ -e "$D/cf_axi_adc/79020000.cf-ad9361-lpc" ] || [ "$DDS_EARLY" = 1 ] || { echo "No such device" >&2; exit 1; }
	[ "$n" -ge "$DDS_AT" ] || { echo "No such device" >&2; exit 1; }
fi
: > "$D/$1/$2"
EOF
printf '#!/bin/sh\necho $CAP\n' > "$T/bin/devmem"
printf '#!/bin/sh\necho reboot >> "$T/log"\n' > "$T/bin/reboot"
printf '#!/bin/sh\necho sleep >> "$T/log"\n' > "$T/bin/sleep"
printf '#!/bin/sh\necho fpga\n' > "$T/bin/xz"
chmod +x "$T/bin/"*
PATH=$T/bin:$PATH
export DVBT_T2FPGA_CONF="$T/conf" DVBT_T2FPGA_BIT="$T/bit" DVBT_T2FPGA_ACTIVE="$T/active" DDS_AT DDS_EARLY CAP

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
exit $fail
