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
# test_xbps_order.sh -- update's xbps-install order in a root (add_xbps
# in installer/upgrade.c), with real xbps and a local repo of its own.
# The root has A 1.0 (an essential) on L >= 1.0 < 2.0, and B 1.0 (not
# one) on L 1.0 alone, as dbus-x11 on dbus-libs; the repo has A 2.0,
# B 2.0 and L 2.0, and E, an essential the root lacks.  The old order,
# -Syu <essentials> before -Syu: L 2.0 breaks B, xbps aborts
# (as dbus-libs-1.16.4_1 breaks dbus-x11-1.16.2_2).
# update's order, -Syu, then -Sy <essentials>: every package current,
# and E installed; with each present, -Sy <essentials> is no failure.
#
# usage: sh test_xbps_order.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=4
ESS="A E"

for _c in xbps-create xbps-rindex xbps-install xbps-query; do
	command -v "$_c" > /dev/null 2>&1 || skip "no $_c"
done

W=$(mktemp -d "${TMPDIR:-/tmp}/xorder.XXXXXX")
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP

# pkg <repo> <pkgver> [<dep>]: a noarch package of nothing into repo.
pkg() {
	mkdir -p "$W/d/$2" "$1" &&
	    (cd "$1" && xbps-create -q -A noarch -n "$2" -s "t $2" \
	    ${3:+-D "$3"} "$W/d/$2") > /dev/null
}
ver() { xbps-query -C "$W/c" -r "$1" "$2" 2>/dev/null |
    sed -n 's/^pkgver: //p'; }
# xi <root> <log> <args>: the root's xbps-install from r2 alone.
xi() {
	_r=$1 _l=$2
	shift 2
	xbps-install -C "$W/c" -r "$_r" -R "$W/r2" -y "$@" >> "$_l" 2>&1
}
# root <dir>: A 1.0 and B 1.0 (and L 1.0) from r1.
root() {
	mkdir "$1" && xbps-install -C "$W/c" -r "$1" -R "$W/r1" -y A B \
	    > "$1.log" 2>&1
}

mkdir "$W/c" &&
    pkg "$W/r1" L-1.0_1 && pkg "$W/r1" A-1.0_1 "L>=1.0_1<2.0_1" &&
    pkg "$W/r1" B-1.0_1 "L-1.0_1" &&
    pkg "$W/r2" L-2.0_1 && pkg "$W/r2" A-2.0_1 "L>=2.0_1" &&
    pkg "$W/r2" B-2.0_1 "L>=2.0_1" && pkg "$W/r2" E-1.0_1 &&
    xbps-rindex -a "$W"/r1/*.xbps > /dev/null 2>&1 &&
    xbps-rindex -a "$W"/r2/*.xbps > /dev/null 2>&1 ||
    fail "the repos are not made"

# The old order: the essentials by name, -u, then every package.
if root "$W/old"; then
	if ! xi "$W/old" "$W/old.log" -Su $ESS &&
	    grep -q "in transaction breaks installed pkg .B-1.0_1'" \
	    "$W/old.log"; then
		pass "old order: -Syu <essentials> breaks B, xbps aborts"
	else
		cat "$W/old.log"
		fail "old order: no abort on B"
	fi
else
	cat "$W/old.log"
	fail "old order: the root is not installed"
fi

# update's order: every package, then the essentials, no -u.
if root "$W/new" && xi "$W/new" "$W/new.log" -Su &&
    xi "$W/new" "$W/new.log" -S $ESS &&
    [ "$(ver "$W/new" A) $(ver "$W/new" B) $(ver "$W/new" L)" = \
    "A-2.0_1 B-2.0_1 L-2.0_1" ]; then
	pass "update's order: -Syu, then -Sy <essentials>: A, B, L at 2.0"
else
	cat "$W/new.log"
	fail "update's order: A, B, L not at 2.0"
fi

[ "$(ver "$W/new" E)" = E-1.0_1 ] &&
    pass "update's order: E, an essential the root lacked, installed" ||
    fail "update's order: E not installed"

# Each essential present: -Sy installs nothing, and is no failure.
xi "$W/new" "$W/again.log" -S $ESS &&
    pass "update's order: -Sy <essentials>, all present: 0" ||
    { cat "$W/again.log"; fail "update's order: -Sy, all present, fails"; }

tally_done
