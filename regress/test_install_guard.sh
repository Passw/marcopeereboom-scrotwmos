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
# The safety guard, through the swmtool binary itself -- the seam a unit
# test of the predicate cannot reach.  A destructive installer must
# refuse a real disk before it does anything, so this drives the actual
# command with a real-disk answer and proves it refuses.  No root, no
# disk: the guard fires long before any privileged step.
#
# usage: sh test_install_guard.sh [swmtool]

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="${1:-$ROOT/build/installer/swmtool}"

. "$ROOT/regress/tally.sh"
PLAN=5

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/insguard.XXXXXX")
trap 'rm -rf "$WORK"' EXIT INT TERM HUP

# A well-formed answer naming a real (non-loop) device that does not
# exist on this box, so nothing can be harmed even if the guard failed.
cat > "$WORK/answer" <<'EOF'
keyboard = us
disk = /dev/swmtool-guard-not-a-real-disk
hostname = guardbox
user = guard
password_hash = $6$abc$0123456789
timezone = UTC
EOF

# 1: a real-disk target is refused before anything happens.
out=$("$SWMTOOL" install "$WORK/answer" 2>&1)
rc=$?
[ $rc -ne 0 ] && pass "install to a non-loop disk exits non-zero" \
	|| fail "install to a non-loop disk did not fail" "$out"
echo "$out" | grep -q "not a loop device" \
	&& pass "the refusal names the loop-device guard" \
	|| fail "the refusal did not mention the loop guard" "$out"

# 2: --dry-run resolves and prints the plan without the guard firing
#    (it touches nothing, so a real-disk plan is fine to show).
out=$("$SWMTOOL" install --dry-run "$WORK/answer" 2>&1)
rc=$?
{ [ $rc -eq 0 ] && echo "$out" | grep -q "partition the disk"; } \
	&& pass "--dry-run prints the plan for a real disk without executing" \
	|| fail "--dry-run did not print the plan" "$out"

# 3: --allow-real-disk clears the loop guard, then still requires root.
if [ "$(id -u)" -ne 0 ]; then
	out=$("$SWMTOOL" install --allow-real-disk "$WORK/answer" 2>&1)
	rc=$?
	{ [ $rc -ne 0 ] && echo "$out" | grep -q "must run as root"; } \
		&& pass "--allow-real-disk clears the loop guard, root still required" \
		|| fail "--allow-real-disk path did not reach the root check" "$out"
else
	skip_note "running as root; cannot test the non-root root-gate" 1
fi

# 4: a malformed invocation is a usage error, not a partial run.
"$SWMTOOL" install > /dev/null 2>&1
[ $? -eq 2 ] && pass "no answer file is a usage error (exit 2)" \
	|| fail "missing answer file was not a usage error"

tally_done
