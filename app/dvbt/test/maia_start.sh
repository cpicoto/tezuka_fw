#!/bin/sh
# Start of the Maia parts (S50maia-kmod, S60maia-httpd) with and without the
# Maia core in the FPGA, on the PC: the board's programs are stand-ins that
# write down how they were called.   Usage: maia_start.sh [shell, default sh]
SH=${1:-sh}
O=$(cd "$(dirname "$0")/../../../board/tezuka/common/overlay_maia" && pwd) || exit 1
T=$(mktemp -d) || exit 1
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/sbin" "$T/iio/d0" "$T/root" "$T/jffs2"
echo ad9361-phy > "$T/iio/d0/name"
for p in modprobe insmod start-stop-daemon httpd socat; do
	printf '#!/bin/sh\necho "%s $*" >> "%s/calls"\n' "$p" "$T" > "$T/bin/$p"
done
cat > "$T/bin/devmem" << EOF
#!/bin/sh
echo "devmem \$*" >> "$T/reads"
case \$(cat "$T/fpga") in
	maia) echo 0x6169616D ;;
	none) echo "Bus error" >&2; exit 135 ;;
	other) echo 0x00000000 ;;
esac
EOF
printf '#!/bin/sh\n[ -e "%s/net_sdr" ]\n' "$T" > "$T/sbin/net_sdr_enabled"
for f in usr/sbin/maia_core etc/init.d/S50maia-kmod etc/init.d/S60maia-httpd; do
	sed -e "s#/tmp/dvbt_t2fpga#$T/t2fpga#g" -e "s#/usr/sbin/#$T/sbin/#g" -e "s#/sys/bus/iio/devices#$T/iio#g" \
		-e "s#cd /root#cd $T/root#" -e "s#/mnt/jffs2#$T/jffs2#g" "$O/$f" > "$T/sbin/${f##*/}"
done
chmod +x "$T"/bin/* "$T"/sbin/*
sed -i "1s#.*#\#!$(command -v "${SH%% *}")${SH#"${SH%% *}"}#" "$T/sbin/maia_core"

fail=0
check() { # name fpga t2flag net_sdr driver(0|1) listener(none|local|all) dashboard(0|1) reads(0|1)
	echo "$2" > "$T/fpga"; rm -f "$T/t2fpga" "$T/net_sdr" "$T/calls" "$T/reads"; : > "$T/calls"; : > "$T/reads"
	[ "$3" = 1 ] && : > "$T/t2fpga"
	[ "$4" = 1 ] && : > "$T/net_sdr"
	PATH="$T/bin:$PATH" $SH "$T/sbin/S50maia-kmod" start > "$T/out" 2>&1 || { echo "  S50 failed"; fail=1; }
	PATH="$T/bin:$PATH" $SH "$T/sbin/S60maia-httpd" start >> "$T/out" 2>&1
	d=$(grep -c '^modprobe maia-sdr' "$T/calls")
	l=none
	grep -q '^start-stop-daemon.*--listen 127.0.0.1:8000' "$T/calls" && l=local
	grep -q '^start-stop-daemon.*--listen 0.0.0.0:80' "$T/calls" && l=all
	h=$(grep -c '^httpd -p 80' "$T/calls")
	r=0; [ -s "$T/reads" ] && r=1
	if [ "$d $l $h $r" = "$5 $6 $7 $8" ]; then echo "ok   $1"; else
		echo "FAIL $1: driver $d listener $l dashboard $h reads $r, expected $5 $6 $7 $8"; cat "$T/out" "$T/calls"; fail=1; fi
}
check "Maia, network SDR access off"          maia  0 0 1 local 1 1
check "Maia, network SDR access on"           maia  0 1 1 all   0 1
check "no Maia (bus error), access off"       none  0 0 0 none  1 1
check "no Maia (bus error), access on"        none  0 1 0 none  1 1
check "another core at the address"           other 0 0 0 none  1 1
check "DVB-T2 decoder file: nothing is read"  none  1 0 0 none  1 0
check "DVB-T2 decoder file, access on"        none  1 1 0 none  1 0
exit $fail
