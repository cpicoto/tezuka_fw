#!/bin/sh
# Check and sign a DVB-T firmware update release tree on the release PC
# (doc/dvbt_fwupdate.md). The private keys never leave this PC; CI only
# builds the unsigned tree (artifact fwupdate-release).
#
# Usage: [OPENSSL=/path/to/openssl] tools/fwupdate/fw_sign.sh -k KEY_DIR [-u MANIFEST_URL] [-y] DIR
#
#   gh run download RUN_ID -n fwupdate-release -D /tmp/fwpub
#   tools/fwupdate/fw_sign.sh -k /mnt/c/Users/me/.tezuka_fwupdate /tmp/fwpub
#
# KEY_DIR holds fwupdate_ed25519.pem and fwupdate_mldsa87.pem (fw_keygen.sh).
# The manifest gets two signatures, manifest.json.sig (ed25519) and
# manifest.json.mldsa87.sig (ML-DSA-87); boards require both. ML-DSA needs
# OpenSSL 3.5 or newer (OPENSSL picks the binary).
#
# Before signing it checks that every file the manifest lists is in DIR with
# the listed size and SHA-256, that DIR holds no other files under the build,
# that the keys match app/dvbt/fwupdate/pubkey*.pem, and that the build number
# is larger than the one published at MANIFEST_URL (default
# https://ad7np.us/tezuka/dvbt/manifest.json; -u '' skips that). It shows the
# release and asks before signing, unless -y. Keys inside the repository are
# refused.
set -e

KEYDIR=""; URL=https://ad7np.us/tezuka/dvbt/manifest.json; YES=0
while getopts k:u:y opt; do
	case $opt in
		k) KEYDIR=$OPTARG ;;
		u) URL=$OPTARG ;;
		y) YES=1 ;;
		*) sed -n '2,22p' "$0"; exit 1 ;;
	esac
done
shift $((OPTIND - 1))
[ -n "$KEYDIR" ] && [ $# -eq 1 ] || { sed -n '2,22p' "$0"; exit 1; }
[ -f "$KEYDIR" ] && KEYDIR=$(dirname "$KEYDIR")
DIR=${1%/}
OPENSSL=${OPENSSL:-openssl}
command -v jq > /dev/null || { echo "jq is needed" >&2; exit 1; }
TOP=$(cd "$(dirname "$0")/../.." && pwd)
PUBDIR=$TOP/app/dvbt/fwupdate
M=$DIR/manifest.json
fail() { echo "fw_sign: $*" >&2; exit 1; }

"$OPENSSL" list -signature-algorithms 2> /dev/null | grep -q 'ML-DSA-87' ||
	fail "$OPENSSL has no ML-DSA-87 (OpenSSL 3.5 or newer needed; set OPENSSL=)"
[ -d "$KEYDIR" ] || fail "no key directory $KEYDIR"
case "$(cd "$KEYDIR" && pwd -P)/" in "$(cd "$TOP" && pwd -P)"/*)
	fail "$KEYDIR is inside the repository; keep the private keys outside it" ;;
esac
ED_KEY=$KEYDIR/fwupdate_ed25519.pem
PQ_KEY=$KEYDIR/fwupdate_mldsa87.pem
for pair in "$ED_KEY:pubkey.pem" "$PQ_KEY:pubkey_mldsa87.pem"; do
	k=${pair%:*}; p=$PUBDIR/${pair##*:}
	[ -s "$k" ] || fail "no private key $k"
	[ -s "$p" ] || fail "no $p"
	[ "$("$OPENSSL" pkey -in "$k" -pubout)" = "$(cat "$p")" ] || fail "$k is not the key of $p"
done

[ -s "$M" ] || fail "no $M"
jq -e '.format == 1 and (.build | type == "number") and (.boards | type == "object" and length > 0)' "$M" > /dev/null ||
	fail "$M is not a format 1 manifest"
BUILD=$(jq -r '.build' "$M")

# Every listed file, with its size and hash, and nothing else.
jq -r '.boards | to_entries[] | .key as $b | .value.files[] | [$b, .name, .url, .size, .sha256] | @tsv' "$M" > "$DIR/.listed"
trap 'rm -f "$DIR/.listed" "$DIR/.want" "$DIR/.have"' EXIT INT TERM
: > "$DIR/.want"
while IFS="$(printf '\t')" read -r b name url size sha; do
	[ "$url" = "$BUILD/$b/$name" ] || fail "$b/$name: url $url is not $BUILD/$b/$name"
	f=$DIR/$url
	[ -f "$f" ] || fail "missing $url"
	[ "$(wc -c < "$f" | tr -d ' ')" = "$size" ] || fail "$url: size differs from the manifest"
	[ "$(sha256sum "$f" | cut -d' ' -f1)" = "$sha" ] || fail "$url: SHA-256 differs from the manifest"
	echo "$url" >> "$DIR/.want"
done < "$DIR/.listed"
(cd "$DIR" && find "$BUILD" -type f | sort) > "$DIR/.have"
sort -o "$DIR/.want" "$DIR/.want"
cmp -s "$DIR/.want" "$DIR/.have" || fail "$DIR/$BUILD holds files the manifest does not list: $(comm -13 "$DIR/.want" "$DIR/.have" | tr '\n' ' ')"

if [ -n "$URL" ]; then
	prev=$(curl -fsSL --max-time 20 "$URL" 2> /dev/null | jq -r '.build // empty' 2> /dev/null || true)
	case "$prev" in
		''|*[!0-9]*) echo "warning: could not read the published build from $URL" >&2 ;;
		*) [ "$BUILD" -gt "$prev" ] || fail "build $BUILD is not newer than the published build $prev" ;;
	esac
fi

echo "Build $BUILD, $(jq -r '.version' "$M"), commit $(jq -r '.commit // "unknown"' "$M"), released $(jq -r '.released' "$M")"
jq -r '.boards | to_entries[] | "  \(.key): \(.value.os_version), \(.value.files | map(.name) | join(" "))"' "$M"
if [ $YES != 1 ]; then
	printf 'Sign build %s? [y/N] ' "$BUILD"
	read -r ans < /dev/tty
	case "$ans" in y|Y|yes) ;; *) fail "not signed" ;; esac
fi

rm -f "$M.sig" "$M.mldsa87.sig"
"$OPENSSL" pkeyutl -sign -inkey "$ED_KEY" -rawin -in "$M" -out "$M.sig"
"$OPENSSL" pkeyutl -sign -inkey "$PQ_KEY" -rawin -in "$M" -out "$M.mldsa87.sig"
"$OPENSSL" pkeyutl -verify -pubin -inkey "$PUBDIR/pubkey.pem" -rawin -in "$M" -sigfile "$M.sig" > /dev/null &&
"$OPENSSL" pkeyutl -verify -pubin -inkey "$PUBDIR/pubkey_mldsa87.pem" -rawin -in "$M" -sigfile "$M.mldsa87.sig" > /dev/null ||
	{ rm -f "$M.sig" "$M.mldsa87.sig"; fail "a signature does not verify against app/dvbt/fwupdate/pubkey*.pem"; }
echo "build $BUILD signed: $M.sig (ed25519), $M.mldsa87.sig (ML-DSA-87)"
echo "upload $DIR/$BUILD first, then manifest.json and both .sig files"
