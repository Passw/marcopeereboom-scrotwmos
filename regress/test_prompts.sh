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
#
# test_prompts -- swmtool's prompts (plan_gen.c) on a pty, typed as a
# person types (prompt_drive asks each as swmtool does):
#
#   phrase   the recovery phrase shown as typed.
#   secret   a password not shown.
#   ctrl-c   at a line, a password and a phrase, with SIGINT as each run
#	     has it: its default, ignored (the stick's update) and held
#	     (provision_hold: a world's keys open): the prompt gives
#	     nothing, "interrupted: nothing taken", the run goes on to its
#	     own way out (exit 3 here), the terminal sane after (echo,
#	     icanon, isig).
#   plan     swmtool plan, SIGINT ignored as the stick has it: Ctrl-C at
#	     its first question ends it, no plan written.
#   say      a phrase shown with stdout a pipe to a log, stdin the
#	     terminal (the stick's update and its tee): on the terminal,
#	     never in the log.
#
# usage: sh test_prompts.sh <regress builddir> <swmtool>

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=13

B=${1:?usage: test_prompts.sh <regress builddir> <swmtool>}
SW=${2:?usage: test_prompts.sh <regress builddir> <swmtool>}
DRV=$B/prompt_drive

[ -x "$DRV" ] && [ -x "$SW" ] || skip "not built"
command -v script > /dev/null 2>&1 || skip "no script"

W=$(mktemp -d "${TMPDIR:-/tmp}/prompts.XXXXXX") || exit 1
trap 'rm -rf "$W"' EXIT
# The box's sysfs for the wizard (-G): an IOMMU on, so dom0 is offered
# on any host.
mkdir -p "$W/sys/kernel/iommu_groups/0"
trap 'exit 1' INT TERM HUP

# pty <log> <prompt> <typed> <command>: the command on a pty, then the
# terminal's state (stty -a); typed (printf's format) once the prompt is
# up, the input kept open until the run said its exit.  The shell catches
# SIGINT so it outlives a Ctrl-C (a caught trap is the default again in
# the command).
pty() {
	_log=$1 _pr=$2 _ty=$3
	shift 3
	rm -f "$W/in"
	mkfifo "$W/in"
	timeout 20 script -qec "trap : INT; $*; echo rc=\$?; stty -a" \
	    /dev/null < "$W/in" > "$_log" 2>&1 &
	_pid=$!
	exec 3> "$W/in"
	wait_log "$_pr" "$_log" 100
	# shellcheck disable=SC2059
	printf "$_ty" >&3
	wait_log "rc=" "$_log" 100
	exec 3>&-
	wait $_pid
}

# sane <log>: stty -a after the run says echo, icanon and isig on.
sane() {
	tr -d '\r' < "$1" | grep -Eq '(^| )echo( |$)' &&
	    tr -d '\r' < "$1" | grep -Eq '(^| )icanon( |$)' &&
	    tr -d '\r' < "$1" | grep -Eq '(^| )isig( |$)'
}

pty "$W/phrase.log" "Recovery phrase:" 'alpha bravo charlie\r' \
    "$DRV phrase dfl"
grep -q "alpha bravo charlie" "$W/phrase.log" &&
    grep -q "rc=0" "$W/phrase.log" &&
    grep -q "got: 19 bytes" "$W/phrase.log" &&
    pass "phrase: shown as typed, taken" ||
    { sed 's/^/    /' "$W/phrase.log"; fail "phrase: not shown"; }

pty "$W/secret.log" "Password:" 'hunter2zz\r' "$DRV secret dfl"
! grep -q "hunter2zz" "$W/secret.log" &&
    grep -q "rc=0" "$W/secret.log" &&
    grep -q "got: 9 bytes" "$W/secret.log" && sane "$W/secret.log" &&
    pass "secret: not shown, taken, echo back on" ||
    { sed 's/^/    /' "$W/secret.log"; fail "secret: shown"; }

for k in line secret phrase; do
	case $k in
	line)	pr="Line:" ;;
	secret)	pr="Password:" ;;
	phrase)	pr="Recovery phrase:" ;;
	esac
	for m in dfl ign held; do
		L=$W/$k.$m.log
		pty "$L" "$pr" 'abc\003' "$DRV $k $m"
		grep -q "rc=3" "$L" &&
		    grep -q "interrupted: nothing taken" "$L" && sane "$L" &&
		    pass "ctrl-c: $k, SIGINT $m: nothing taken, tty sane" ||
		    { sed 's/^/    /' "$L"; fail "ctrl-c: $k, SIGINT $m"; }
	done
done

pty "$W/plan.log" "Install (dom0/byol)" '\003' \
    "sh -c \"trap '' INT; exec $SW plan -G $W/sys -o $W/plan.out\""
! grep -q "rc=0" "$W/plan.log" && grep -q "rc=" "$W/plan.log" &&
    grep -q "interrupted: nothing taken" "$W/plan.log" &&
    [ ! -e "$W/plan.out" ] && sane "$W/plan.log" &&
    pass "plan: SIGINT ignored, Ctrl-C ends it, no plan written" ||
    { sed 's/^/    /' "$W/plan.log"; fail "plan: not ended"; }

pty "$W/say.log" "echo kilo lima mike" '' "$DRV say dfl | cat > $W/say.out"
tr -d '\r' < "$W/say.log" | grep -q "^echo kilo lima mike$" &&
    grep -q "rc=0" "$W/say.log" && [ -f "$W/say.out" ] &&
    ! grep -q "kilo" "$W/say.out" &&
    pass "say: a phrase on the terminal, not in stdout's log" ||
    { sed 's/^/    /' "$W/say.log"; fail "say: in the log, or not shown"; }

tally_done
