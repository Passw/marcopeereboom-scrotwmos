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

# The tally every shell suite shares.  Source it after the usage
# check, set PLAN, assert with pass/fail, announce lost coverage with
# skip_note, and end with tally_done.
#
# PLAN is the number of asserts a full run makes, and it is the
# denominator.  It never moves.  A run that reaches fewer asserts has
# skipped work it never announced — an early return after a failure,
# an else branch with no assert in it — and that is a failure, not a
# smaller suite.  A skip states how many asserts it stands for, so
# announced skips reconcile against the plan too.  A run that reaches
# more asserts than planned is a stale plan, and fails the same way.

# A suite run from inside a desktop must not inherit it.  spectrwm
# exports SWM_STARTED (swm-x11 then reads its start as a re-exec and
# skips every autorun) and LD_PRELOAD (its libswmhack); either silently
# changes what the WM under test does.  Drop them for every suite.
unset SWM_STARTED SWM_RESTART LD_PRELOAD

PASS=0
FAIL=0
SKIPPED=0

pass() {
	PASS=$((PASS + 1))
	printf "  PASS: %s\n" "$1"
}

# tally_fail <what> [<detail>].  A suite that wants context on every
# failure redefines fail() around this; it does not redefine the
# count.
tally_fail() {
	FAIL=$((FAIL + 1))
	printf "  FAIL: %s\n" "$1"
	[ $# -gt 1 ] && printf "    %s\n" "$2"
	return 0
}

fail() {
	tally_fail "$@"
}

# skip_note <why> <asserts it stands for>.  The count is not optional:
# a skip that cannot say what it skipped is not announced coverage.
skip_note() {
	SKIPPED=$((SKIPPED + ${2:?skip_note: how many asserts does this skip stand for}))
	printf "  SKIP: %s (%d asserts)\n" "$1" "$2"
}

# Nothing ran, so there is nothing to reconcile: say so and leave.
# With FAIL_ON_SKIP=1 a suite that did not run is the failure.
skip() {
	echo "SKIP: $1"
	if [ "${FAIL_ON_SKIP:-0}" = 1 ]; then
		echo "FAIL_ON_SKIP: this suite did not run at all"
		exit 1
	fi
	exit 0
}

# A live session owns /sys/fs/cgroup/scrotwm and its named session
# cgroups (work, vm, ...).  A test that boots its own compositor places
# sessions in the SAME tree and its cleanup removes cgroups there -- so
# run one on a box where a live compositor is up and the test's cleanup
# tears down the live session's cgroups with it.  Refuse: if any session
# cgroup under the root holds a process, a live session is up and this
# test must not touch the tree.  Every suite that boots a compositor or
# writes the cgroup hierarchy calls this right after its root check,
# before it starts anything.  It skips (does not fail): a dev box with a
# live desktop is simply not where these run -- the test box is.
cgroup_guard() {
	_root=/sys/fs/cgroup/scrotwm
	[ -d "$_root" ] || return 0
	for _cg in "$_root"/*/; do
		[ -d "$_cg" ] || continue
		# cgroup.procs is root-owned 0700; a session cgroup that still
		# holds a process is a live session.  These suites hold
		# passwordless sudo (checked just above this call), so read it
		# as root -- an unprivileged cat returns empty and would miss a
		# live session, which is the failure this guard exists to stop.
		if [ -n "$(sudo -n cat "$_cg/cgroup.procs" 2>/dev/null)" ]; then
			skip "a live session owns $_root ($_cg); refusing to run a cgroup/VM test beside it"
		fi
	done
	return 0
}

# The lines of file that match the extended regex pattern; 0 for none,
# or for no file yet.
lines_matching() {
	_lm=$(grep -cE "$2" "$1" 2> /dev/null || true)
	[ -n "$_lm" ] || _lm=0
	echo "$_lm"
}

# Poll until file has more lines matching pattern than before, for at
# most max tenths of a second: 0 when it has, 1 when time ran out.  A
# wait on the thing itself, never a sleep standing in for it.
wait_lines_above() {
	_wf="$1"; _wp="$2"; _wb="$3"; _wm="$4"; _wt=0
	while [ "$_wt" -lt "$_wm" ]; do
		[ "$(lines_matching "$_wf" "$_wp")" -gt "$_wb" ] && return 0
		_wt=$((_wt + 1))
		sleep 0.1
	done
	return 1
}

tally_done() {
	_ran=$((PASS + FAIL + SKIPPED))
	echo ""
	echo "--- $PASS/$PLAN passed, $FAIL failed, $SKIPPED skipped ---"
	if [ "$_ran" -ne "$PLAN" ]; then
		echo "FAIL: the plan is $PLAN asserts and $_ran were reached"
		exit 1
	fi
	[ "$FAIL" -gt 0 ] && exit 1
	if [ "${FAIL_ON_SKIP:-0}" = 1 ] && [ "$SKIPPED" -gt 0 ]; then
		echo "FAIL_ON_SKIP: $SKIPPED asserts did not run; that is the failure"
		exit 1
	fi
	exit 0
}
