#!/usr/bin/env bash
# Each ASL development image must be its board's DVB-T image plus the node,
# nothing else. Buildroot defconfigs cannot include one another, so an asl
# defconfig is a copy, and a copy drifts: this check fails when it does.
#
# Usage: tools/asl3/test_defconfig.sh          check
#        tools/asl3/test_defconfig.sh --fix    rewrite the asl defconfigs from the dvbt ones
#
# Needs no Buildroot and no build: it only reads files of this repository.

set -u
TOP="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BOARDS="plutoskyr2 libre fishball7020"

expected() {
	tr -d '\r' < "$TOP/configs/$1_dvbt_defconfig"
	echo "# AllStarLink (ASL3) node next to DVB-T: development variant, see doc/allstar_port_plan.md"
	echo "BR2_PACKAGE_ASL3_APP_RPT=y"
	echo "BR2_PACKAGE_ASL3_NODE=y"
}

if [ "${1:-}" = "--fix" ]; then
	for b in $BOARDS; do
		expected "$b" > "$TOP/configs/${b}_dvbt_asl_defconfig"
		echo "rewrote configs/${b}_dvbt_asl_defconfig"
	done
fi

NFAIL=0
pass() { echo "PASS  $1"; }
fail() { echo "FAIL  $1"; NFAIL=$((NFAIL + 1)); }

for b in $BOARDS; do
	asl="${b}_dvbt_asl"
	f="$TOP/configs/${asl}_defconfig"
	if diff <(expected "$b") <(tr -d '\r' < "$f") > /dev/null 2>&1; then
		pass "${asl}_defconfig is ${b}_dvbt_defconfig plus the node"
	else
		fail "${asl}_defconfig is ${b}_dvbt_defconfig plus the node (run with --fix)"
		diff <(expected "$b") <(tr -d '\r' < "$f") | head -20 | sed 's/^/      | /'
	fi
	if grep -q "\"board\": \"$asl\", *\"defconfig\": \"${asl}_defconfig\"" "$TOP/boards.json"; then
		pass "boards.json lists $asl"
	else
		fail "boards.json lists $asl"
	fi
done

for p in asl3-app-rpt asl3-node; do
	if grep -q "package/$p/Config.in" "$TOP/Config.in"; then pass "Config.in sources the $p package"
	else fail "Config.in sources the $p package"; fi
done

# The node password belongs in /boot/asl/node.conf on the board only.
secrets=$(git -C "$TOP" ls-files | grep -E '(^|/)(node\.conf|[a-z]*\.local\.conf)$' | tr '\n' ' ')
if [ -z "$secrets" ]; then pass "no node settings file is tracked by git"
else fail "node settings files are tracked by git: $secrets"; fi

# The node must stay out of every image that did not ask for it.
skip=$(for b in $BOARDS; do printf '%s' "|${b}_dvbt_asl"; done)
others=$(grep -lE '^BR2_PACKAGE_ASL3_(APP_RPT|NODE)=y' "$TOP"/configs/*_defconfig | grep -Ev "/(${skip#|})_defconfig\$" | xargs -r -n1 basename | tr '\n' ' ')
if [ -z "$others" ]; then pass "no other defconfig turns the node on"
else fail "the node is also on in: $others"; fi

# A helper file named *.mk in a package directory is included by Buildroot.
extra=$(ls "$TOP"/package/asl3-app-rpt/*.mk | grep -v '/asl3-app-rpt.mk$' | xargs -r -n1 basename | tr '\n' ' ')
if [ -z "$extra" ]; then pass "asl3-app-rpt has no stray .mk file"
else fail "asl3-app-rpt has stray .mk files: $extra"; fi

[ "$NFAIL" -eq 0 ]
