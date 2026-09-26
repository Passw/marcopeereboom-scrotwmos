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

# The tally's own contract, proven from outside by running small
# suites against it: a run that reaches fewer asserts than its plan
# fails, a stale plan fails, a skip without a weight is refused, an
# announced skip reconciles, and FAIL_ON_SKIP turns skips into the
# failure.  This suite keeps its own plan the same way.

T="$(cd "$(dirname "$0")" && pwd)/tally.sh"
PLAN=14
. "$T"

echo "=== tally tests ==="

# probe <want: exit code, or nz> <what> <suite body>
# The body starts with FAIL_ON_SKIP unset whatever the caller's
# environment says (check-all exports it); a probe that wants it sets
# it itself.
probe() {
	_want="$1"
	_what="$2"
	OUT=$(sh -c "unset FAIL_ON_SKIP; . '$T'; $3" 2>&1)
	_rc=$?
	if [ "$_want" = nz ] && [ "$_rc" -ne 0 ]; then
		pass "$_what (exit $_rc)"
	elif [ "$_want" != nz ] && [ "$_rc" -eq "$_want" ]; then
		pass "$_what (exit $_rc)"
	else
		printf '%s\n' "$OUT" | sed 's/^/    /'
		fail "$_what: exit $_rc, want $_want"
	fi
}

probe 0 "a full run passes" \
    'PLAN=2; pass a; pass b; tally_done'
probe 1 "a failed assert fails the run" \
    'PLAN=2; pass a; fail b; tally_done'
probe 1 "reaching fewer asserts than planned fails" \
    'PLAN=3; pass a; pass b; tally_done'
if printf '%s' "$OUT" | grep -q 'the plan is 3 asserts and 2 were reached'; then
	pass "the shortfall is named"
else
	printf '%s\n' "$OUT" | sed 's/^/    /'
	fail "the shortfall is not named"
fi
probe 1 "reaching more asserts than planned fails" \
    'PLAN=1; pass a; pass b; tally_done'
probe 0 "an announced skip reconciles against the plan" \
    'PLAN=3; pass a; skip_note why 2; tally_done'
probe nz "a skip that cannot say what it skipped is refused" \
    'PLAN=3; pass a; skip_note why; tally_done'
probe 1 "FAIL_ON_SKIP makes an announced skip the failure" \
    'export FAIL_ON_SKIP=1; PLAN=3; pass a; skip_note why 2; tally_done'
probe 0 "lines_matching counts the lines that match" \
    'f=$(mktemp); printf "a\nb\na\n" > "$f"; n=$(lines_matching "$f" "^a$");
    rm -f "$f"; [ "$n" = 2 ]'
probe 0 "lines_matching of a file not there yet is 0" \
    '[ "$(lines_matching /nonexistent/tally.log a)" = 0 ]'
probe 0 "wait_lines_above sees a line written while it waits" \
    'f=$(mktemp); (sleep 0.3; echo a >> "$f") & wait_lines_above "$f" a 0 50;
    r=$?; wait; rm -f "$f"; exit $r'
probe 1 "wait_lines_above gives up at its bound" \
    'f=$(mktemp); echo a > "$f"; wait_lines_above "$f" a 1 3; r=$?;
    rm -f "$f"; exit $r'
probe 0 "a suite that did not run says so and leaves" \
    'skip "no thing"; exit 7'
probe 1 "under FAIL_ON_SKIP a suite that did not run is the failure" \
    'export FAIL_ON_SKIP=1; skip "no thing"; exit 7'

tally_done
