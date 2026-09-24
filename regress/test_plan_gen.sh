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
# test_plan_gen.sh -- the install wizard (swmtool plan), driven by scripted
# answers on a fixture disk.  A dom0 run answers the type, the details, a
# static network, and the worlds (A/B, rescue, decoy), giving bad answers
# on the way that must be asked again: a gateway off the subnet, a
# reserved username, a username already taken, an unknown package set, an
# empty decoy name (a decoy is offered no name that says what it is).  A
# byol run answers a login, its package sets and the advanced questions.
# Each plan must be written only once it parses; an abort leaves the file
# that was there; the stdout form prints the plan whole, after the
# questions; the worlds stop at INSTALL_WORLDS_MAX; and today's install
# refuses a plan with worlds rather than lay a system without them.
#
# usage: test_plan_gen.sh [swmtool]

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="${1:-$ROOT/build/installer/swmtool}"
. "$ROOT/regress/tally.sh"
PLAN=18

[ -x "$SWMTOOL" ] || skip "swmtool not built (make -C installer)"

W=$(mktemp -d "${TMPDIR:-/tmp}/plangen.XXXXXX")
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
# One blank 64 GiB disk, sdz.
mkdir -p "$W/sys/sdz"
echo 134217728 > "$W/sys/sdz/size"
echo 0 > "$W/sys/sdz/removable"
show() { sed 's/^/    /' "$1"; }
# <in> <out> [plan]: run the wizard; its rc in _rc.
wizard() {
	if [ -n "${3:-}" ]; then
		"$SWMTOOL" plan -S "$W/sys" -o "$3" < "$1" > "$2" 2>&1
	else
		"$SWMTOOL" plan -S "$W/sys" < "$1" > "$2" 2>&1
	fi
	_rc=$?
}

# --- dom0: static network, A/B, rescue, decoy -----------------------------
printf '%s\n' \
    "" "" "" "" "" \
    static 192.168.1.20/24 192.168.2.1 192.168.1.1 "" \
    "" \
    "" root marco marco marcob "" "shell,emacs" \
    "shell,firefox,c-development" \
    "" "" rescue "" "" \
    decoy "" orchid guest "" \
    "" > "$W/dom0.in"
wizard "$W/dom0.in" "$W/dom0.out" "$W/dom0.plan"
[ "$_rc" = 0 ] && grep -q "Wrote and validated" "$W/dom0.out" &&
    pass "dom0: the wizard writes a plan that validates" ||
    { show "$W/dom0.out"; fail "dom0: the wizard failed (rc $_rc)"; }
grep -q "is not another host on 192.168.1.20/24" "$W/dom0.out" &&
    grep -qx "gateway        = 192.168.1.1" "$W/dom0.plan" &&
    grep -qx "dns            = 192.168.1.1" "$W/dom0.plan" &&
    pass "dom0: a gateway off the subnet is asked again; dns defaults to it" ||
    fail "dom0: the static network is wrong"
grep -q "'root' will not do" "$W/dom0.out" &&
    grep -q "'marco' will not do: it is taken" "$W/dom0.out" &&
    grep -qx "world_users\[ab\]	= marco,marcob" "$W/dom0.plan" &&
    pass "dom0: a reserved username and a taken one are asked again" ||
    fail "dom0: the A/B users are wrong"
grep -q "'shell,emacs' will not do" "$W/dom0.out" &&
    grep -qx "world_packages\[ab\]	= shell,firefox,c-development" \
    "$W/dom0.plan" &&
    pass "dom0: an unknown package set is asked again" ||
    fail "dom0: the A/B package sets are wrong"
grep -q "does not say what it is" "$W/dom0.out" &&
    grep -q "'' will not do: a new short name" "$W/dom0.out" &&
    grep -qx "world\[orchid\]	= decoy" "$W/dom0.plan" &&
    grep -qx "world_isolation\[orchid\]	= vm" "$W/dom0.plan" &&
    grep -q "names a decoy world" "$W/dom0.out" &&
    pass "dom0: a decoy has no default name, is a VM, and the plan is marked private" ||
    fail "dom0: the decoy is wrong"
grep -qx "world\[ab\]	= ab" "$W/dom0.plan" &&
    grep -qx "world\[rescue\]	= rescue" "$W/dom0.plan" &&
    grep -qx "world_packages\[rescue\]	= shell" "$W/dom0.plan" &&
    pass "dom0: A/B and rescue, with their defaults" ||
    { show "$W/dom0.plan"; fail "dom0: the worlds are wrong"; }
! grep -q "^encrypt\|^packages\|^user\|^password" "$W/dom0.plan" &&
    pass "dom0: no encrypt, byol packages or login in the plan" ||
    fail "dom0: the plan carries byol keys"
[ "$(stat -c %a "$W/dom0.plan")" = 600 ] &&
    pass "dom0: the plan is 0600" || fail "dom0: the plan is not 0600"
if "$SWMTOOL" install --dry-run "$W/dom0.plan" > "$W/inst.out" 2>&1; then
	fail "install took a plan with worlds it cannot lay down"
else
	grep -q "worlds (the appliance): this install does not lay that down" \
	    "$W/inst.out" &&
	    pass "install refuses a plan with worlds (not yet laid down)" ||
	    { show "$W/inst.out"; fail "install refused it for another reason"; }
fi
ls -a "$W" | grep -q '^\.swmplan' &&
    fail "a temp plan was left beside the plan" ||
    pass "no temp plan is left beside the plan"

# --- byol ----------------------------------------------------------------
printf '%s\n' \
    byol "" "" u pw pw "" "" \
    "" \
    "" "shell,go-development" \
    yes ttyS0,115200 yes "" > "$W/byol.in"
wizard "$W/byol.in" "$W/byol.out" "$W/byol.plan"
[ "$_rc" = 0 ] && grep -q "Wrote and validated" "$W/byol.out" &&
    pass "byol: the wizard writes a plan that validates" ||
    { show "$W/byol.out"; fail "byol: the wizard failed (rc $_rc)"; }
grep -qx "packages       = shell,go-development" "$W/byol.plan" &&
    grep -qx "user           = u" "$W/byol.plan" &&
    grep -q "^password_hash  = \\\$6\\\$" "$W/byol.plan" &&
    pass "byol: a login with a hash, and its package sets" ||
    { show "$W/byol.plan"; fail "byol: the login or packages are wrong"; }
! grep -q "^world" "$W/byol.plan" && ! grep -q pw "$W/byol.plan" &&
    pass "byol: no world, and no cleartext password" ||
    fail "byol: worlds or the cleartext password in the plan"
grep -qx "serial_console = ttyS0,115200" "$W/byol.plan" &&
    grep -qx "allow_hotplug  = yes" "$W/byol.plan" &&
    grep -qx "repo           = https://repo-default.voidlinux.org/current" \
    "$W/byol.plan" &&
    pass "byol: the advanced answers are written" ||
    fail "byol: the advanced answers are wrong"

# --- an abort: out of answers mid-world; the old plan stays --------------
echo "the old plan" > "$W/old.plan"
printf '%s\n' "" "" "" "" "" "" "" "" a > "$W/short.in"
wizard "$W/short.in" "$W/short.out" "$W/old.plan"
[ "$_rc" != 0 ] && grep -q "aborted" "$W/short.out" &&
    pass "a wizard out of answers stops with 'aborted'" ||
    fail "a wizard out of answers did not stop"
[ "$(cat "$W/old.plan")" = "the old plan" ] &&
    ! ls -a "$W" | grep -q '^\.swmplan' &&
    pass "an abort leaves the plan that was there, and no temp file" ||
    fail "an abort touched the plan or left a temp file"

# --- stdout: the plan printed whole, after the questions -----------------
printf '%s\n' "" "" "" "" "" "" "" "" a b "" "" done > "$W/std.in"
wizard "$W/std.in" "$W/std.out"
sed -n '/^# ---- the plan ----$/,$p' "$W/std.out" > "$W/std.plan"
[ "$_rc" = 0 ] && grep -qx "world_users\[ab\]	= a,b" "$W/std.plan" &&
    ! sed -n '/^# ---- the plan ----$/,$p' "$W/std.out" | grep -q '\]: ' &&
    ! sed -n '1,/^# ---- the plan ----$/p' "$W/std.out" |
    grep -q '^world' &&
    pass "stdout: the plan comes whole, after every question" ||
    { show "$W/std.out"; fail "stdout: the plan is mixed with the questions"; }

# --- the world cap: an A/B world and seven more, then no more asked ------
{
	printf '%s\n' "" "" "" "" "" "" "" "" a0 b0 "" ""
	# The first extra world is first given the name already taken, "ab".
	printf '%s\n' ab ab w1 a1 b1 "" ""
	for _i in 2 3 4 5 6 7; do
		printf '%s\n' ab "w$_i" "a$_i" "b$_i" "" ""
	done
} > "$W/cap.in"
wizard "$W/cap.in" "$W/cap.out" "$W/cap.plan"
[ "$_rc" = 0 ] && [ "$(grep -c '^world\[' "$W/cap.plan")" = 8 ] &&
    [ "$(grep -o 'Add a world' "$W/cap.out" | wc -l)" = 7 ] &&
    grep -q "'ab' will not do: a new short name" "$W/cap.out" &&
    pass "the worlds stop at eight; a name given twice is asked again" ||
    { tail -5 "$W/cap.out"; fail "the world cap does not hold"; }

tally_done
