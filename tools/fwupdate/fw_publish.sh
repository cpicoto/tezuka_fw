#!/bin/sh
# Build a DVB-T firmware update release tree, and sign it (doc/dvbt_fwupdate.md).
#
# Usage: tools/fwupdate/fw_publish.sh (-k KEY_DIR | -n) -o OUT_DIR [-b BUILD] [-c COMMIT] [-f]
#            BOARD=BUILDROOT_OUTPUT_DIR | STAGED_BOARD_DIR ...
#
#   tools/fwupdate/fw_publish.sh -k /mnt/c/Users/me/.tezuka_fwupdate \
#       -o /tmp/fwpub plutoskyr2_dvbt=output/plutoskyr2_dvbt libre_dvbt=output/libre_dvbt
#
# Each board is a Buildroot output directory (BOARD=DIR) or a directory made by
# fw_stage.sh (STAGE_DIR/BOARD). -n leaves the manifest unsigned, as CI does;
# the release PC then signs it with fw_sign.sh. With -k (the directory of the
# ed25519 and ML-DSA-87 keys), fw_sign.sh runs at the end without asking.
# -c records the git commit in the manifest.
#
# OUT_DIR gets manifest.json, its two signatures and BUILD/BOARD/<files>, laid
# out to be copied as-is under the update URL's directory (for example
# https://ad7np.us/tezuka/dvbt/). Upload the BUILD directory first and the
# manifest and its signature last. Every board that should be offered the
# release must be listed: the manifest replaces the previous one.
#
# BUILD (default: UTC date and hour, YYYYMMDDHH) must be larger than the last
# published build; boards only install a build newer than theirs. -f allows
# images whose VERSION ends in -dirty.
set -e

KEY=""; NOSIGN=0; OUT=""; BUILD=$(date -u +%Y%m%d%H); COMMIT=""; FORCE=""
while getopts k:no:b:c:f opt; do
	case $opt in
		k) KEY=$OPTARG ;;
		n) NOSIGN=1 ;;
		o) OUT=$OPTARG ;;
		b) BUILD=$OPTARG ;;
		c) COMMIT=$OPTARG ;;
		f) FORCE=-f ;;
		*) sed -n '2,25p' "$0"; exit 1 ;;
	esac
done
shift $((OPTIND - 1))
[ -n "$OUT" ] && [ $# -gt 0 ] || { sed -n '2,25p' "$0"; exit 1; }
[ -n "$KEY" ] || [ $NOSIGN = 1 ] || { echo "give -k PRIVATE_KEY.pem, or -n for an unsigned tree" >&2; exit 1; }
case "$BUILD" in ''|*[!0-9]*) echo "BUILD must be a number" >&2; exit 1 ;; esac
command -v jq > /dev/null || { echo "jq is needed" >&2; exit 1; }
TOP=$(cd "$(dirname "$0")/../.." && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
PUBDIR=$TOP/app/dvbt/fwupdate
for k in pubkey.pem pubkey_mldsa87.pem; do
	[ -s "$PUBDIR/$k" ] || { echo "no $PUBDIR/$k (tools/fwupdate/fw_keygen.sh)" >&2; exit 1; }
done

trap 'rm -rf "$OUT/.stage"' EXIT INT TERM
rm -f "$OUT/manifest.json" "$OUT/manifest.json.sig"
mkdir -p "$OUT/$BUILD"
BOARDS='{}'
VERSION=""
for arg in "$@"; do
	case "$arg" in
		*=*)
			board=${arg%%=*}
			"$HERE/fw_stage.sh" $FORCE "$board" "${arg#*=}" "$OUT/.stage"
			src=$OUT/.stage/$board ;;
		*)
			src=${arg%/}; board=$(basename "$src") ;;
	esac
	[ -s "$src/os_version" ] || { echo "$src: not a staged board (no os_version)" >&2; exit 1; }
	os=$(cat "$src/os_version")
	case "$os" in *-dirty) [ -n "$FORCE" ] || { echo "$board: $os is a dirty build (-f to allow)" >&2; exit 1; } ;; esac
	# The new image must trust the same keys, or it could never update again.
	for k in pubkey.pem pubkey_mldsa87.pem; do
		cmp -s "$src/$k" "$PUBDIR/$k" ||
			{ echo "$board: image's $k differs from app/dvbt/fwupdate/$k" >&2; exit 1; }
	done
	[ -n "$VERSION" ] || VERSION=$os
	rm -rf "${OUT:?}/$BUILD/$board"
	mkdir -p "$OUT/$BUILD/$board"
	FILES='[]'
	for p in "$src"/*; do
		f=$(basename "$p")
		case "$f" in os_version|pubkey.pem|pubkey_mldsa87.pem) continue ;; esac
		cp "$p" "$OUT/$BUILD/$board/$f"
		size=$(wc -c < "$p")
		sha=$(sha256sum "$p" | cut -d' ' -f1)
		FILES=$(echo "$FILES" | jq -c --arg n "$f" --argjson s "$size" --arg h "$sha" \
			--arg u "$BUILD/$board/$f" '. + [{name:$n, size:$s, sha256:$h, url:$u}]')
	done
	BOARDS=$(echo "$BOARDS" | jq -c --arg b "$board" --arg os "$os" --argjson files "$FILES" \
		'. + {($b): {os_version:$os, files:$files}}')
	echo "$board: $os, $(echo "$FILES" | jq length) files"
done

jq -n --argjson build "$BUILD" --arg version "$VERSION" --arg commit "$COMMIT" \
	--arg released "$(date -u +%Y-%m-%dT%H:%M:%SZ)" --argjson boards "$BOARDS" \
	'{format:1, build:$build, version:$version, released:$released}
	 + (if $commit == "" then {} else {commit:$commit} end) + {boards:$boards}' > "$OUT/manifest.json"

if [ $NOSIGN = 1 ]; then
	echo "build $BUILD unsigned: $OUT/manifest.json, files in $OUT/$BUILD; sign it with fw_sign.sh"
else
	"$HERE/fw_sign.sh" -y -k "$KEY" "$OUT"
fi
