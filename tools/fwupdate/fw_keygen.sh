#!/bin/sh
# Create the key pairs that sign DVB-T firmware update manifests
# (doc/dvbt_fwupdate.md): ed25519 and ML-DSA-87; boards require both
# signatures. The private keys stay outside the repository (on the release PC
# and an offline backup; never on GitHub). The public keys go into the image
# as app/dvbt/fwupdate/pubkey.pem and pubkey_mldsa87.pem.
#
# Usage: [OPENSSL=/path/to/openssl] tools/fwupdate/fw_keygen.sh KEY_DIR
#
# KEY_DIR gets fwupdate_ed25519.pem and fwupdate_mldsa87.pem; a key that is
# already there is kept, and its public key rewritten. ML-DSA needs OpenSSL
# 3.5 or newer (OPENSSL picks the binary).
set -e
DIR=${1%/}
[ -n "$DIR" ] || { sed -n '2,12p' "$0" >&2; exit 1; }
OPENSSL=${OPENSSL:-openssl}
"$OPENSSL" list -signature-algorithms 2> /dev/null | grep -q 'ML-DSA-87' ||
	{ echo "$OPENSSL has no ML-DSA-87 (OpenSSL 3.5 or newer needed; set OPENSSL=)" >&2; exit 1; }
TOP=$(cd "$(dirname "$0")/../.." && pwd)
PUBDIR=$TOP/app/dvbt/fwupdate

mkdir -p "$DIR"
case "$(cd "$DIR" && pwd -P)/" in "$(cd "$TOP" && pwd -P)"/*)
	echo "$DIR is inside the repository; keep the private keys outside it" >&2; exit 1 ;;
esac

for alg in ed25519 mldsa87; do
	key=$DIR/fwupdate_$alg.pem
	case $alg in ed25519) name=ed25519; pub=pubkey.pem ;; mldsa87) name=ML-DSA-87; pub=pubkey_mldsa87.pem ;; esac
	if [ -e "$key" ]; then
		echo "$key exists; keeping it"
	else
		(umask 077; "$OPENSSL" genpkey -algorithm "$name" -out "$key")
		echo "created $key"
	fi
	"$OPENSSL" pkey -in "$key" -pubout -out "$PUBDIR/$pub"
	echo "public key: $PUBDIR/$pub"
done
echo "Keep $DIR secret and backed up offline. Commit the public keys; images built"
echo "from now on trust them."
