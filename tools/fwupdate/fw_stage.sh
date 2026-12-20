#!/bin/sh
# Collect one board's update files from a Buildroot output directory
# (doc/dvbt_fwupdate.md). Needs no key: CI runs it in the build job.
#
# Usage: tools/fwupdate/fw_stage.sh [-f] BOARD BUILDROOT_OUTPUT_DIR STAGE_DIR
#
# Writes STAGE_DIR/BOARD/: the image files the updater may replace, plus
# os_version, pubkey.pem and pubkey_mldsa87.pem (the keys the image trusts). fw_publish.sh signs
# a manifest over one or more such directories. -f allows images whose
# VERSION ends in -dirty.
set -e

ALLOWED="uImage uramdisk.image.xz devicetree.dtb uEnv.txt system_top.bin dvbt_top.bin tezuka_top.bin"
FORCE=0
[ "$1" = -f ] && { FORCE=1; shift; }
[ $# -eq 3 ] || { sed -n '2,11p' "$0"; exit 1; }
board=$1; dir=$2; stage=$3
TOP=$(cd "$(dirname "$0")/../.." && pwd)
sd=$dir/images/sdimg

[ -d "$sd" ] || { echo "$board: no $sd" >&2; exit 1; }
os=$(sed -n 's/^VERSION=//p' "$dir/target/etc/os-release" | tr -d '"')
[ -n "$os" ] || { echo "$board: no VERSION in $dir/target/etc/os-release" >&2; exit 1; }
case "$os" in *-dirty) [ $FORCE = 1 ] || { echo "$board: $os is a dirty build (-f to allow)" >&2; exit 1; } ;; esac
[ "$(cat "$dir/target/etc/dvbt_fwupdate/board" 2> /dev/null)" = "$board" ] ||
	{ echo "$board: $dir/target/etc/dvbt_fwupdate/board does not say $board" >&2; exit 1; }
[ -x "$dir/target/usr/sbin/dvbt_fwupdate" ] || { echo "$board: image has no dvbt_fwupdate" >&2; exit 1; }
for k in pubkey.pem pubkey_mldsa87.pem; do
	cmp -s "$dir/target/etc/dvbt_fwupdate/$k" "$TOP/app/dvbt/fwupdate/$k" ||
		{ echo "$board: image has no $k, or it differs from app/dvbt/fwupdate/$k" >&2; exit 1; }
done
grep -q '^uenvcmd=run fwupdate_boot' "$sd/uEnv.txt" && grep -q '^fwupdate_boot=.*dvbt_update' "$sd/uEnv.txt" ||
	{ echo "$board: uEnv.txt has no fwupdate uenvcmd (rollback hook)" >&2; exit 1; }

# The VERSION inside the built ramdisk must be the one in target/. After a
# failed or partial rebuild, images/ can still hold an older build than target/
# (and the version string is how boards tell builds apart).
rd=$sd/uramdisk.image.xz
[ -s "$rd" ] || { echo "$board: no $rd" >&2; exit 1; }
rd_os=$(tail -c +65 "$rd" | xz -dc 2> /dev/null | cpio -i --quiet --to-stdout usr/lib/os-release 2> /dev/null | sed -n 's/^VERSION=//p' | tr -d '"')
[ -n "$rd_os" ] || { echo "$board: cannot read VERSION from $rd (xz and cpio are needed)" >&2; exit 1; }
[ "$rd_os" = "$os" ] ||
	{ echo "$board: $rd is $rd_os but target/ is $os; the image build is stale or failed" >&2; exit 1; }

rm -rf "${stage:?}/$board"
mkdir -p "$stage/$board"
n=0
for f in $ALLOWED; do
	[ -f "$sd/$f" ] || continue
	cp "$sd/$f" "$stage/$board/$f"
	n=$((n + 1))
done
echo "$os" > "$stage/$board/os_version"
cp "$dir/target/etc/dvbt_fwupdate/pubkey.pem" "$dir/target/etc/dvbt_fwupdate/pubkey_mldsa87.pem" "$stage/$board/"
echo "$board: $os, $n files staged in $stage/$board"
