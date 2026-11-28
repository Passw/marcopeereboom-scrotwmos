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
# test_world_repo.sh -- the worlds' own repo (mk/world-repo.mk), with
# real xbps into a root of its own: scrotwmd and swmtool install from it
# at revision 1, the agent at /opt/scrotwmd/scrotwmd and the tool at
# /usr/local/bin/swmtool, byte for byte; a build at revision 2 is an
# update, and xbps-install -Syu takes it; a second build of revision 1
# makes the same packages and index, byte for byte; a dynamic agent and
# a revision that is not a number are refused, and no repo is made.
#
# usage: sh test_world_repo.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=6
AGENT="$ROOT/build/agent/scrotwmd"
TOOL="$ROOT/build/installer/swmtool"

[ -x "$AGENT" ] || skip "no agent (make agent)"
[ -x "$TOOL" ] || skip "no swmtool (make)"
for _c in xbps-create xbps-rindex xbps-install xbps-query; do
	command -v "$_c" > /dev/null 2>&1 || skip "no $_c"
done

W=$(mktemp -d "${TMPDIR:-/tmp}/wrepo.XXXXXX")
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
ver() { xbps-query -r "$W/root" "$1" 2>/dev/null | sed -n 's/^pkgver: //p'; }
# repo <dir> <agent> <revision>: the repo made as make release makes it,
# its version file "<commits> <revision> <time>".
repo() {
	printf '7 %s 1700000000\n' "$3" > "$1.ver"
	make -s --no-print-directory -f "$ROOT/mk/world-repo.mk" world-repo \
	    OUT="$1" AGENT="$2" TOOL="$TOOL" VER="$1.ver"
}

repo "$W/r1" "$AGENT" 1 > "$W/r1.log" 2>&1 &&
    mkdir "$W/root" && xbps-install -y -r "$W/root" -R "$W/r1" scrotwmd \
    swmtool > "$W/i1.log" 2>&1 &&
    case $(ver scrotwmd) in scrotwmd-0.*_1) true ;; *) false ;; esac &&
    cmp -s "$AGENT" "$W/root/opt/scrotwmd/scrotwmd" &&
    cmp -s "$TOOL" "$W/root/usr/local/bin/swmtool" &&
    pass "revision 1: the agent and the tool install, byte for byte" ||
    { cat "$W/r1.log" "$W/i1.log"; fail "revision 1 does not install"; }

# A second later: each file's time the version file's, not the build's.
sleep 1
repo "$W/r1b" "$AGENT" 1 > "$W/r1b.log" 2>&1 &&
    (for _p in "$W"/r1/*.xbps "$W"/r1/x86_64-repodata; do
	cmp -s "$_p" "$W/r1b/${_p##*/}" || exit 1
    done) &&
    pass "revision 1 built again: the same packages and index" ||
    { cat "$W/r1b.log"; fail "revision 1 built again differs"; }

repo "$W/r2" "$AGENT" 2 > "$W/r2.log" 2>&1 &&
    xbps-install -Syu -y -r "$W/root" -R "$W/r2" > "$W/u2.log" 2>&1 &&
    case $(ver scrotwmd) in scrotwmd-0.*_2) true ;; *) false ;; esac &&
    case $(ver swmtool) in swmtool-0.*_2) true ;; *) false ;; esac &&
    pass "revision 2 is an update: -Syu takes the agent and the tool" ||
    { cat "$W/r2.log" "$W/u2.log"; fail "revision 2 is not taken"; }

xbps-install -Syu -y -r "$W/root" -R "$W/r1" > "$W/d1.log" 2>&1
case $(ver scrotwmd) in
scrotwmd-0.*_2)	pass "revision 1 again is no update: 2 stays" ;;
*)		fail "an older revision replaced the newer" ;;
esac

cp /bin/sh "$W/dyn"
! repo "$W/rd" "$W/dyn" 1 > "$W/rd.log" 2>&1 &&
    grep -q "is not static" "$W/rd.log" && [ ! -e "$W/rd" ] &&
    pass "a dynamic agent is refused" || fail "a dynamic agent was taken"

! repo "$W/rx" "$AGENT" x > "$W/rx.log" 2>&1 &&
    grep -q "is not a number" "$W/rx.log" && [ ! -e "$W/rx" ] &&
    pass "a revision that is not a number is refused" ||
    fail "a bad revision was taken"

tally_done
