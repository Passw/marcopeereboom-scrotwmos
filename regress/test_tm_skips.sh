#!/bin/sh
#
# Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
#
# Permission to use, copy, modify, and distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
#
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
#

# Time travel suites' skips are the tally's (regress/tally.h), from
# outside: each root suite, run as this user, skips whole -- it passes,
# FAIL_ON_SKIP=1 fails it, FAIL_ON_SKIP= (empty) does not; a suite whose
# clones need reflink, run where there is none (a tmpfs copy), counts
# what it skipped and fails on it only under FAIL_ON_SKIP=1.
#
# usage: test_tm_skips.sh <build/regress>

T="$(cd "$(dirname "$0")" && pwd)/tally.sh"
B=${1:?usage: test_tm_skips.sh <build/regress>}
ROOTS="test_mon_place test_backup_vm test_place_tool test_points_root
    test_libtt_root test_months"
PLAN=16
. "$T"

echo "=== time travel suites' skips ==="
[ "$(id -u)" = 0 ] && skip "as root the root suites run, not skip"

# run <suite path> <FAIL_ON_SKIP: unset, or its value> [args]: OUT, RC.
run() {
	_s="$1"
	_f="$2"
	shift 2
	if [ "$_f" = unset ]; then
		OUT=$(env -u FAIL_ON_SKIP "$_s" "$@" 2>&1)
	else
		OUT=$(env FAIL_ON_SKIP="$_f" "$_s" "$@" 2>&1)
	fi
	RC=$?
}

for t in $ROOTS; do
	run "$B/$t" unset /nonexistent
	r0=$RC
	o0=$OUT
	run "$B/$t" "" /nonexistent
	r1=$RC
	run "$B/$t" 1 /nonexistent
	if [ "$r0" = 0 ] && [ "$r1" = 0 ] && [ "$RC" = 1 ] &&
	    printf '%s\n' "$o0" | grep -q '^SKIP: needs root' &&
	    printf '%s\n' "$OUT" | grep -q 'FAIL_ON_SKIP: this suite did not run at all'; then
		pass "$t: not root, the suite skipped whole; FAIL_ON_SKIP=1 the failure"
	else
		fail "$t: exit $r0, $r1 (FAIL_ON_SKIP=), $RC (=1)" \
		    "$(printf '%s\n' "$o0" "$OUT" | head -6)"
	fi
done

# test_backup_place and test_mon_points work beside their binary: on a
# tmpfs, no reflink.
D=$(mktemp -d /tmp/tm-skips.XXXXXX) || { fail "a scratch on /tmp"; tally_done; }
trap 'rm -rf "$D"' EXIT
cp "$B/test_backup_place" "$D/" || fail "the copy on the tmpfs"
run "$D/test_backup_place" unset
if [ "$RC" = 0 ] && printf '%s\n' "$OUT" | grep -q '^  SKIP: copies: no reflink here' &&
    printf '%s\n' "$OUT" | grep -q '(25 asserts)' &&
    printf '%s\n' "$OUT" | grep -q ' 0 failed, 25 skipped'; then
	pass "test_backup_place: no reflink, the copies a skip of their 25 asserts"
else
	fail "test_backup_place: no reflink: exit $RC" "$(printf '%s\n' "$OUT" | tail -4)"
fi
run "$D/test_backup_place" ""
if [ "$RC" = 0 ]; then
	pass "test_backup_place: FAIL_ON_SKIP= (empty) is not strict"
else
	fail "test_backup_place: FAIL_ON_SKIP= (empty) failed it: exit $RC"
fi
run "$D/test_backup_place" 1
if [ "$RC" = 1 ] && printf '%s\n' "$OUT" | grep -q 'FAIL_ON_SKIP: 25 asserts did not run'; then
	pass "test_backup_place: FAIL_ON_SKIP=1, the skip the failure"
else
	fail "test_backup_place: FAIL_ON_SKIP=1: exit $RC" "$(printf '%s\n' "$OUT" | tail -3)"
fi

# Where the suites run with FAIL_ON_SKIP=1: the Makefile says.
M="$(dirname "$0")/Makefile"
for t in test_mon_points test_backup_place test_points_root test_libtt_root; do
	# check-root's suites: ROOT_SUITES, each its stamp's recipe.
	if grep -qE "^ROOT_SUITES = (.* )?$t( |\$)" "$M" &&
	    sed -n "/^\$(ROOT_OK)\/$t:/,/^\$/p" "$M" |
	    grep -q "FAIL_ON_SKIP=1 \$(B)/$t\$"; then
		pass "check-root runs $t under FAIL_ON_SKIP=1"
	else
		fail "check-root does not run $t under FAIL_ON_SKIP=1"
	fi
done
for t in test_backup_vm test_place_tool test_mon_place; do
	if sed -n '/^check-backup-vm:/,/^$/p' "$M" | grep -q "FAIL_ON_SKIP=1 \$(B)/$t"; then
		pass "check-backup-vm runs $t under FAIL_ON_SKIP=1"
	else
		fail "check-backup-vm does not run $t under FAIL_ON_SKIP=1"
	fi
done

tally_done
