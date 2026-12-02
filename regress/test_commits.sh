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
# test_commits.sh -- check-commits (mk/commits.mk) on a small repo:
# each good subject passes, each bad one fails and is named.  No root.
#
# Usage: sh test_commits.sh

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"

PLAN=9
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
git init -q "$T"
git -C "$T" -c user.name=t -c user.email=t@t commit -q --allow-empty -m base

# check <subject> <pass|fail>: one commit on base, then the check.
check() {
	git -C "$T" reset -q --hard "$(git -C "$T" rev-list --max-parents=0 HEAD)"
	git -C "$T" -c user.name=t -c user.email=t@t commit -q \
	    --allow-empty -m "$1"
	out=$(cd "$T" && make -s -f "$ROOT/mk/commits.mk" check-commits \
	    BASE=HEAD^ 2>&1)
	rc=$?
	case $2 in
	pass)	[ $rc = 0 ] && pass "$1" || fail "$1: refused" "$out" ;;
	fail)	[ $rc != 0 ] && printf '%s\n' "$out" | grep -qF -- "$1" &&
		    pass "refused: $1" || fail "$1: taken" "$out" ;;
	esac
}

check "feat(ctl): run a job in a session" pass
check "docs(man): section 7 pages to share/man/man7" pass
check "docs: add the man pages" fail
check "feat(ctl): Run a job" fail
check "feat(ctl): run a job." fail
check "wip(ctl): run a job" fail
check "feat(Ctl): run a job" fail
check "feat(ctl): run a job in a session from the host bar" fail
check "feat(ctl) run a job" fail

tally_done
