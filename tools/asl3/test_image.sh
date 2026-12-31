#!/usr/bin/env bash
# Static checks on a built image that carries the AllStarLink (ASL3) node.
# Nothing is executed from the image; see test_emulated.sh for that.
#
# Usage: tools/asl3/test_image.sh [output/<board>]     (default: output/plutoskyr2_dvbt_asl)
#
# Environment:
#   RAMDISK_MAX_MB  largest uramdisk.image.xz accepted            (default: 36)
#   BOOT_PART_MB    size of the smallest /boot partition in use   (default: 118)

set -u
TOP="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
O="${1:-$TOP/output/plutoskyr2_dvbt_asl}"
O="$(cd "$O" 2> /dev/null && pwd)" || { echo "ERROR no such output directory: ${1:-}" >&2; exit 2; }
RAMDISK_MAX_MB="${RAMDISK_MAX_MB:-36}"
BOOT_PART_MB="${BOOT_PART_MB:-118}"

T="$O/target"
MODDIR="$T/usr/lib/asterisk/modules"
KEEP="$TOP/package/asl3-app-rpt/modules.keep"
ASL_MODULES="app_rpt chan_usrp chan_echolink res_rpt_http_registrations res_usbradio chan_simpleusb"

for tool in file readelf; do
	command -v $tool > /dev/null || { echo "ERROR $tool is needed" >&2; exit 2; }
done

NPASS=0; NFAIL=0
pass() { echo "PASS  $1"; NPASS=$((NPASS + 1)); }
fail() { echo "FAIL  $1"; NFAIL=$((NFAIL + 1)); }
info() { echo "INFO  $1"; }
ok()   { if "${@:2}" > /dev/null 2>&1; then pass "$1"; else fail "$1"; fi; }

cfg() { grep -q "^$1=y" "$O/.config"; }

# ------------------------------------------------------------- configuration
ok "the image is configured with the node (BR2_PACKAGE_ASL3_APP_RPT)" cfg BR2_PACKAGE_ASL3_APP_RPT
ok "Asterisk is selected" cfg BR2_PACKAGE_ASTERISK
ok "the DVB-T package is still selected" cfg BR2_PACKAGE_DVBT

# Parts of the DVB-T package are picked by the defconfig's name, so a name
# ending in _asl can lose them without any build error.
defconfig=$(sed -n 's/^BR2_DEFCONFIG="\(.*\)"/\1/p' "$O/.config")
board=$(basename "$defconfig" _dvbt_asl_defconfig)
t2="$TOP/board/tezuka/$board/dvbt2/dvbt2_rx_top.bin.xz"
if [ ! -d "$TOP/board/tezuka/$board" ]; then
	fail "the image's defconfig names a board ($board)"
elif [ -f "$t2" ]; then
	ok "the $board DVB-T2 hardware decoder file is in the image" cmp "$t2" "$T/usr/share/dvbt/dvbt2_rx_top.bin.xz"
else
	info "$board has no DVB-T2 hardware decoder file"
fi
# Its own update channel: a *_dvbt update would remove the node.
ok "the updater's board id is ${board}_dvbt_asl" grep -qx "${board}_dvbt_asl" "$T/etc/dvbt_fwupdate/board"

autoconf=$(ls "$O"/build/asterisk-*/include/asterisk/autoconfig.h 2> /dev/null | head -1)
ok "Asterisk was configured with timerfd" grep -q '^#define HAVE_TIMERFD 1' "${autoconf:-/nonexistent}"

astsrc=$(dirname "$(dirname "$(dirname "${autoconf:-/x/x/x/x}")")")
n=0
for p in "$TOP"/package/asl3-app-rpt/asterisk-patches/*.patch; do
	grep -q "$(basename "$p")" "$astsrc/.applied_patches_list" 2> /dev/null || n=$((n + 1))
done
if [ "$n" -eq 0 ]; then pass "the ASL3 patches to Asterisk's configuration reader were applied"
else fail "the ASL3 patches to Asterisk's configuration reader were applied ($n missing)"; fi

# --------------------------------------------------------------------- files
ok "asterisk binary is in the image" test -x "$T/usr/sbin/asterisk"
for m in $ASL_MODULES; do
	f="$MODDIR/$m.so"
	if [ ! -f "$f" ]; then fail "$m.so is in the image"; continue; fi
	pass "$m.so is in the image"
	if file -b "$f" | grep -q 'ELF 32-bit LSB shared object, ARM, EABI5'; then
		pass "$m.so is a 32-bit ARM EABI5 module"
	else
		fail "$m.so is a 32-bit ARM EABI5 module ($(file -b "$f" | cut -c1-60))"
	fi
	if readelf -A "$f" | grep -q 'Tag_ABI_VFP_args: VFP registers'; then
		pass "$m.so is hard-float"
	else
		fail "$m.so is hard-float"
	fi
done

# the node package: runner, init script, templates, sounds, its own user
for f in usr/sbin/asl_node etc/init.d/S98allstar; do ok "$f is in the image" test -x "$T/$f"; done
for f in "$T/usr/sbin/asl_dvbt_bridge" "$T/usr/sbin/asl_dvbt_rx" "$T/usr/sbin/asl_voice" "$T/usr/sbin/asl_fm"; do
n=$(basename "$f")
if file -b "$f" | grep -q 'ELF 32-bit LSB.*ARM, EABI5'; then pass "$n is a 32-bit ARM program"
else fail "$n is a 32-bit ARM program"; fi
missing=""
for l in $(readelf -d "$f" 2> /dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); do
	[ -e "$T/usr/lib/$l" ] || [ -e "$T/lib/$l" ] || missing="$missing $l"
done
if [ -f "$f" ] && [ -z "$missing" ]; then pass "its libraries are in the image"; else fail "its libraries are in the image:$missing"; fi
done
ok "asl_fm uses the CPU's vector unit" sh -c 'n=$("$1"/host/bin/arm-linux-objdump -d "$2" | grep -c "vmla.f32.*q[0-9]"); [ "$n" -gt 4 ]' - "$O" "$T/usr/sbin/asl_fm"
ok "the DVB-T start script asks who has the radio" grep -q 'asl_node radio' "$T/etc/init.d/S99dvbt"
ok "the PTT follower knows the FM radio" grep -q /run/ptt_owner "$T/root/watchconsoletx.sh"
ok "the transmit daemon shares the radio" grep -q /run/radio.lock "$T/usr/bin/dvbt_tx_daemon"
ok "the receive daemon sends it the received sound" grep -q /usr/sbin/asl_dvbt_rx "$T/usr/bin/dvbt_rx_daemon"
ok "the dashboard shows the AllStar page" grep -Eq 'TEZUKA_FEATURES = \["dvbt", "asl"\]' "$T/root/index.html"
ok "the dashboard asks for the node's state" grep -q '/api/asl/' "$T/root/index.html"
ok "the transmit daemon answers /api/asl" grep -q '/api/asl/' "$T/usr/bin/dvbt_tx_daemon"
# Buildroot adds users while it packs the image, so target/etc/passwd lacks them.
if cpio -i --quiet --to-stdout etc/passwd < "$O/images/rootfs.cpio" 2> /dev/null |
	awk -F: '$1 == "asterisk" && $3 > 0 {f = 1} END {exit !f}'; then pass "the image has an unprivileged asterisk user"
else fail "the image has an unprivileged asterisk user"; fi
missing=""
for m in $(sed -n 's/^\(load\|require\) = //p' "$T/usr/share/asl3-node/modules.conf" 2> /dev/null); do
	[ -f "$MODDIR/$m" ] || missing="$missing $m"
done
if [ -z "$missing" ] && [ -s "$T/usr/share/asl3-node/modules.conf" ]; then pass "every module the node loads is in the image"
else fail "every module the node loads is in the image:$missing"; fi
missing=""
src=$(ls -d "$O"/build/asl3-app-rpt-*/apps 2> /dev/null | head -1)
for s in $(grep -rhoE --include='*.c' '"rpt/[a-z0-9_-]+"' "$src" | tr -d '"' | sort -u); do
	[ "$s" = rpt/nodenames ] && continue        # a directory for spoken node names, optional
	ls "$T/usr/lib/asterisk/sounds/en/$s".* > /dev/null 2>&1 || missing="$missing $s"
done
if [ -n "$src" ] && [ -z "$missing" ]; then pass "every announcement app_rpt plays is in the image"
else fail "every announcement app_rpt plays is in the image:$missing"; fi
if [ -e "$T/boot/asl" ] || grep -rqs '^PASSWORD=..*' "$T/usr/share/asl3-node"; then fail "the image carries no node settings"
else pass "the image carries no node settings"; fi

missing=""
while read -r m; do
	[ -f "$MODDIR/$m.so" ] || missing="$missing $m"
done < <(grep -v '^#' "$KEEP" | grep -v '^[[:space:]]*$')
if [ -z "$missing" ]; then pass "every module in modules.keep was built"
else fail "modules in modules.keep that were not built:$missing"; fi

n=$(ls "$MODDIR"/*.so 2> /dev/null | wc -l)
info "$n Asterisk modules in the image"
if [ "$n" -le 80 ]; then pass "the module list is trimmed (<= 80 modules)"
else fail "the module list is trimmed (<= 80 modules, found $n)"; fi
if [ -d "$T/usr/lib/asterisk/moh" ] && [ -n "$(ls -A "$T/usr/lib/asterisk/moh" 2> /dev/null)" ]; then
	fail "no music-on-hold files in the image"
else
	pass "no music-on-hold files in the image"
fi

# -------------------------------------------------------------------- linking
# Every symbol a node module imports must come from the asterisk binary or
# from a library the module names. An unresolved one only shows at load time.
dynsyms() { readelf --dyn-syms -W "$1" 2> /dev/null; }
findlib() { for d in "$T/lib" "$T/usr/lib"; do [ -e "$d/$1" ] && { echo "$d/$1"; return; }; done; }
for m in $ASL_MODULES; do
	f="$MODDIR/$m.so"; [ -f "$f" ] || continue
	providers="$T/usr/sbin/asterisk"
	[ "$m" != chan_simpleusb ] || providers="$providers $MODDIR/res_usbradio.so"     # loaded before it
	for l in $(readelf -d "$f" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); do
		p=$(findlib "$l")
		if [ -n "$p" ]; then providers="$providers $p"; else fail "$m.so needs $l, which is not in the image"; fi
	done
	defined=$(for p in $providers; do dynsyms "$p"; done | awk '$7 != "UND" && $8 != "" {sub(/@.*/, "", $8); print $8}' | sort -u)
	wanted=$(dynsyms "$f" | awk '$7 == "UND" && $5 == "GLOBAL" && $8 != "" {sub(/@.*/, "", $8); print $8}' | sort -u)
	unresolved=$(comm -23 <(echo "$wanted") <(echo "$defined") | tr '\n' ' ')
	if [ -z "${unresolved// /}" ]; then pass "$m.so: all imported symbols resolve"
	else fail "$m.so: unresolved symbols: $unresolved"; fi
done

# ------------------------------------------------------------------ hardening
# The node modules are built by our own makefile, so check that they follow
# the image's hardening options like every Buildroot-built package does.
f="$MODDIR/app_rpt.so"
if [ -f "$f" ]; then
	if cfg BR2_RELRO_FULL; then
		if readelf -d "$f" | grep -Eq 'BIND_NOW|FLAGS.*NOW'; then pass "app_rpt.so is linked with full RELRO"
		else fail "app_rpt.so is linked with full RELRO"; fi
	fi
	if cfg BR2_SSP_STRONG || cfg BR2_SSP_REGULAR || cfg BR2_SSP_ALL; then
		if dynsyms "$f" | grep -q '__stack_chk_fail'; then pass "app_rpt.so has stack protection"
		else fail "app_rpt.so has stack protection"; fi
	fi
	if cfg BR2_FORTIFY_SOURCE_1 || cfg BR2_FORTIFY_SOURCE_2 || cfg BR2_FORTIFY_SOURCE_3; then
		if dynsyms "$f" | grep -q '_chk'; then pass "app_rpt.so uses the fortified libc functions"
		else fail "app_rpt.so uses the fortified libc functions"; fi
	fi
fi

# ----------------------------------------------------------------- image size
S="$O/images/sdimg"
for i in BOOT.bin uImage uramdisk.image.xz devicetree.dtb uEnv.txt; do
	ok "boot file $i exists and is not empty" test -s "$S/$i"
done
if [ -s "$S/uramdisk.image.xz" ]; then
	rd=$(stat -c %s "$S/uramdisk.image.xz")
	sd=$(du -sb "$S" | cut -f1)
	info "ramdisk $((rd / 1024)) kB, boot files $((sd / 1024)) kB, root filesystem $(du -sm "$T" | cut -f1) MB unpacked"
	if [ "$rd" -le $((RAMDISK_MAX_MB * 1024 * 1024)) ]; then pass "ramdisk <= ${RAMDISK_MAX_MB} MB"
	else fail "ramdisk <= ${RAMDISK_MAX_MB} MB"; fi
	# A firmware update holds the running boot files and the staged new ones.
	if [ $((2 * sd)) -le $((BOOT_PART_MB * 1024 * 1024)) ]; then
		pass "two copies of the boot files fit a ${BOOT_PART_MB} MB /boot (update without backup)"
	else
		fail "two copies of the boot files fit a ${BOOT_PART_MB} MB /boot (update without backup)"
	fi
	if [ $((3 * sd)) -le $((BOOT_PART_MB * 1024 * 1024)) ]; then
		info "three copies fit too (update with a backup kept on the card)"
	else
		info "three copies do not fit: an update cannot also keep a backup on a ${BOOT_PART_MB} MB card"
	fi
fi
if [ -s "$O/images/rootfs.cpio" ]; then
	list=$(cpio -it < "$O/images/rootfs.cpio" 2> /dev/null)
	if echo "$list" | grep -q '^usr/sbin/asterisk$' && echo "$list" | grep -q 'usr/lib/asterisk/modules/app_rpt.so$'; then
		pass "the root filesystem archive carries asterisk and app_rpt.so"
	else
		fail "the root filesystem archive carries asterisk and app_rpt.so"
	fi
fi

echo
echo "$NPASS passed, $NFAIL failed."
[ "$NFAIL" -eq 0 ]
