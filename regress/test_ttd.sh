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
# test_ttd -- byol's time travel (doc/design-byol-timetravel.md): ttd,
# libtt's second host, on a store as the install makes it (swmtool store
# make), its root mapped as a byol's (swmstore-root) and the store at
# /swmdata, in a mount namespace of its own; swmtool tt asks it:
#   off       a fresh store: off, no point, a take refused
#   on        on, a take makes a point, the root's image cloned beside it
#   kept      the switch kept across ttd's restart (its record)
#   off       off deletes every point, a take refused again
#   end       SIGTERM: ttd ends, the root not left suspended
# usage: sh test_ttd.sh <builddir>  (root)

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=17

BD=${1:?usage: test_ttd.sh <builddir>}
SW=$BD/installer/swmtool
TTD=$BD/bin/ttd/ttd

[ "$(id -u)" = 0 ] || skip "not root"
own_mounts "$@"
[ -x "$SW" ] && [ -x "$TTD" ] || skip "not built"
for t in losetup dmsetup mkfs.xfs mountpoint; do
	command -v $t > /dev/null 2>&1 || skip "no $t"
done
! dmsetup info swmstore-root > /dev/null 2>&1 ||
    skip "a byol's root is mapped here (swmstore-root)"
[ -e /swmdata ] && ! [ -d /swmdata ] && skip "/swmdata is not a directory"
[ -e /run/ttd.sock ] && skip "a ttd runs here (/run/ttd.sock)"

W=$(mktemp -d "${TMPDIR:-/tmp}/ttd.XXXXXX") || exit 1
MADE=0
[ -d /swmdata ] || { mkdir /swmdata && MADE=1; }
L= TP= WP=
cleanup() {
	[ -n "$TP" ] && kill "$TP" 2>/dev/null && wait "$TP" 2>/dev/null
	[ -n "$WP" ] && { touch "$W/stop"; wait "$WP"; }
	umount "$W/root" 2>/dev/null
	"$SW" store close swmstore /swmdata 2>/dev/null
	[ -n "$L" ] && losetup -d "$L"
	# A ttd that died left its socket: none was there before this test.
	rm -f /run/ttd.sock
	[ $MADE = 1 ] && rmdir /swmdata
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
mkdir -p "$W/root"
truncate -s 3G "$W/disk.img"
L=$(losetup --show -f "$W/disk.img") || fail "no loop"
"$SW" store make "$L" swmstore /swmdata 01234567-89ab-cdef-0123-456789abcdef \
    > "$W/make.log" 2>&1 && "$SW" store mount "$L" swmstore "$W/root" &&
    dd if=/dev/urandom of="$W/root/a" bs=1M count=64 conv=fsync \
    status=none ||
    { sed 's/^/    /' "$W/make.log"; fail "no store"; tally_done; }

start() {
	"$TTD" > "$W/ttd.log" 2>&1 &
	TP=$!
	_i=0
	while [ ! -S /run/ttd.sock ] && [ $_i -lt 50 ]; do
		sleep 0.1; _i=$((_i + 1))
	done
	[ -S /run/ttd.sock ]
}
stop() {
	cat "$W/ttd.log" >> "$W/ttd.all" 2>/dev/null
	kill "$TP" 2>/dev/null; wait "$TP" 2>/dev/null; TP=
}
points() {	# the points on the store
	ls /swmdata/images/tt/*/ 2>/dev/null | grep -c '^[0-9]\{8\}T[0-9][0-9]Z$'
}
until_points() {	# n: wait up to 60 s for n points
	_i=0
	while [ "$(points)" != "$1" ] && [ $_i -lt 120 ]; do
		sleep 0.5; _i=$((_i + 1))
	done
	[ "$(points)" = "$1" ]
}

# --- off: a fresh store ---
start && pass "ttd up on the store's root" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "ttd did not start"; tally_done; }
"$SW" tt status > "$W/st" 2>&1
grep -qx "time travel: off" "$W/st" && grep -qx "points: 0" "$W/st" &&
    pass "a fresh store: off, no point" ||
    { sed 's/^/    /' "$W/st"; fail "a fresh store not off, or a point"; }
"$SW" tt take > "$W/out" 2>&1; rc=$?
[ $rc = 1 ] && grep -q "^refused: points are stopped" "$W/out" &&
    pass "off: a take refused, said, 1" ||
    { sed 's/^/    /' "$W/out"; fail "off: a take not refused (rc $rc)"; }

# --- on: a point ---
"$SW" tt on > "$W/out" 2>&1 && grep -q "^ok: time travel on" "$W/out" &&
    pass "tt on" || { sed 's/^/    /' "$W/out"; fail "tt on"; }
# On, the hour's point starts at once: a take beside it is refused, busy.
"$SW" tt take > "$W/out" 2>&1
until_points 1 && pass "on: the hour's point taken" ||
    { sed 's/^/    /' "$W/out"; find /swmdata/images -maxdepth 3 |
    sed 's/^/    /'; fail "on: no point"; }
_p=$(ls -d /swmdata/images/tt/*/[0-9]*Z 2>/dev/null | head -n 1)
[ -n "$_p" ] && [ "$(stat -c %s "$_p")" = \
    "$(stat -c %s /swmdata/images/root.img)" ] &&
    pass "the point is a clone of the root's image, beside it" ||
    fail "no point beside the root's image"
# libtt lists a point at the tick after its rename: a second at most.
_i=0
while "$SW" tt status > "$W/st" 2>&1 && ! grep -qx "points: 1" "$W/st" &&
    [ $_i -lt 10 ]; do sleep 0.5; _i=$((_i + 1)); done
grep -qx "time travel: on" "$W/st" && grep -qx "points: 1" "$W/st" &&
    grep -q "^  [0-9]\{8\}T[0-9][0-9]Z  " "$W/st" &&
    pass "status: on, one point, its hour listed" ||
    { sed 's/^/    /' "$W/st"; fail "status after the point"; }
dmsetup info swmstore-root | grep -q "^State: *ACTIVE" &&
    pass "the root active after the point (resumed)" ||
    fail "the root left suspended after the point"
touch "$W/root/b" && pass "the root writes after the point" ||
    fail "the root does not write after the point"

# --- kept: the switch across a restart ---
stop
start && "$SW" tt status > "$W/st" 2>&1 &&
    grep -qx "time travel: on" "$W/st" && grep -qx "points: 1" "$W/st" &&
    pass "on and the point kept across ttd's restart" ||
    { sed 's/^/    /' "$W/st"; fail "the switch or the point lost"; }

# --- take: delete, then a point taken by tt take, a writer on the root ---
"$SW" tt delete > "$W/out" 2>&1 && grep -q "^ok: 1 points deleted" "$W/out" &&
    until_points 0 && pass "tt delete: the point gone" ||
    { sed 's/^/    /' "$W/out"; fail "tt delete"; }
( k=0; while [ ! -e "$W/stop" ]; do
	dd if=/dev/urandom of="$W/root/w.$((k % 4))" bs=1M count=16 \
	    conv=fsync status=none || echo "write $k failed"
	k=$((k + 1)); done ) > "$W/writer.log" 2>&1 &
WP=$!
sleep 1
_a=$(date +%s)
"$SW" tt take > "$W/out" 2>&1 && grep -q "^ok: a point is being taken" \
    "$W/out" && until_points 1 &&
    pass "tt take: a point, $(( $(date +%s) - _a )) s, under a writer" ||
    { sed 's/^/    /' "$W/out"; fail "tt take: no point"; }
sleep 2
touch "$W/stop"; wait "$WP"; WP=
[ ! -s "$W/writer.log" ] && pass "the writer's every write went through" ||
    { sed 's/^/    /' "$W/writer.log"; fail "a write failed under the point"; }

# --- off: every point deleted ---
"$SW" tt off > "$W/out" 2>&1 && grep -q "^ok: time travel off, its 1 points" \
    "$W/out" && until_points 0 &&
    pass "tt off deletes every point" ||
    { sed 's/^/    /' "$W/out"; fail "tt off kept a point"; }
"$SW" tt take > "$W/out" 2>&1; rc=$?
[ $rc = 1 ] && pass "off again: a take refused" ||
    fail "off again: a take not refused (rc $rc)"
stop
start && "$SW" tt status > "$W/st" 2>&1 &&
    grep -qx "time travel: off" "$W/st" &&
    pass "off kept across ttd's restart" ||
    { sed 's/^/    /' "$W/st"; fail "off lost across the restart"; }

# --- end: SIGTERM, the root not left suspended ---
"$SW" tt on > /dev/null 2>&1
kill "$TP"; wait "$TP"; rc=$?; TP=
[ $rc = 0 ] && grep -q "ttd: down" "$W/ttd.log" &&
    dmsetup info swmstore-root | grep -q "^State: *ACTIVE" &&
    pass "SIGTERM: ttd ends, the root active" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "SIGTERM: ttd (rc $rc) or the root"; }
cat "$W/ttd.log" >> "$W/ttd.all" 2>/dev/null
echo "--- ttd's log, all its runs:"
sed 's/^/    /' "$W/ttd.all"
tally_done
