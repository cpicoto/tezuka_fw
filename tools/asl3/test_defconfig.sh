#!/usr/bin/env bash
# The ASL development image must be the DVB-T image plus the node, nothing
# else. Buildroot defconfigs cannot include one another, so the asl defconfig
# is a copy, and a copy drifts: this check fails when it does.
#
# Usage: tools/asl3/test_defconfig.sh          check
#        tools/asl3/test_defconfig.sh --fix    rewrite the asl defconfig from the dvbt one
#
# Needs no Buildroot and no build: it only reads files of this repository.

set -u
TOP="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BASE="$TOP/configs/plutoskyr2_dvbt_defconfig"
ASL="$TOP/configs/plutoskyr2_dvbt_asl_defconfig"

expected() {
	tr -d '\r' < "$BASE"
	echo "# AllStarLink (ASL3) node next to DVB-T: development variant, see doc/allstar_port_plan.md"
	echo "BR2_PACKAGE_ASL3_APP_RPT=y"
}

if [ "${1:-}" = "--fix" ]; then
	expected > "$ASL"
	echo "rewrote $ASL"
fi

NFAIL=0
pass() { echo "PASS  $1"; }
fail() { echo "FAIL  $1"; NFAIL=$((NFAIL + 1)); }

if diff <(expected) <(tr -d '\r' < "$ASL") > /dev/null; then
	pass "plutoskyr2_dvbt_asl_defconfig is plutoskyr2_dvbt_defconfig plus the node"
else
	fail "plutoskyr2_dvbt_asl_defconfig is plutoskyr2_dvbt_defconfig plus the node (run with --fix)"
	diff <(expected) <(tr -d '\r' < "$ASL") | head -20 | sed 's/^/      | /'
fi

if grep -q '"plutoskyr2_dvbt_asl_defconfig"' "$TOP/boards.json"; then pass "boards.json lists the asl board"
else fail "boards.json lists the asl board"; fi

if grep -q 'package/asl3-app-rpt/Config.in' "$TOP/Config.in"; then pass "Config.in sources the asl3-app-rpt package"
else fail "Config.in sources the asl3-app-rpt package"; fi

# The node must stay out of every image that did not ask for it.
others=$(grep -l '^BR2_PACKAGE_ASL3_APP_RPT=y' "$TOP"/configs/*_defconfig | grep -v '_asl_defconfig$' | xargs -r -n1 basename | tr '\n' ' ')
if [ -z "$others" ]; then pass "no other defconfig turns the node on"
else fail "the node is also on in: $others"; fi

# A helper file named *.mk in a package directory is included by Buildroot.
extra=$(ls "$TOP"/package/asl3-app-rpt/*.mk | grep -v '/asl3-app-rpt.mk$' | xargs -r -n1 basename | tr '\n' ' ')
if [ -z "$extra" ]; then pass "asl3-app-rpt has no stray .mk file"
else fail "asl3-app-rpt has stray .mk files: $extra"; fi

[ "$NFAIL" -eq 0 ]
