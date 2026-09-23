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
# A menu opens on the monitor that has the focus.
#
# MOD+p spawns a launcher (wmenu), a layer surface with no output of
# its own -- the compositor picks one.  On one monitor there is only
# one; on two, the launcher must open on the monitor the user is
# looking at, and the pixels have to land on that monitor and not at
# the layout origin.  Two bugs lived here at once and one hid the
# other: first_output() always returned the first monitor in the list,
# so a launcher opened from the second monitor jumped to the first;
# and layer_arrange() configured the surface in output-local (0,0)
# coordinates, so even once the right monitor was chosen the surface
# rendered at the global origin and appeared back on the first.  The
# launcher only looks right when both are fixed, which is why the test
# reads the pixels on each monitor by name and not just which output
# the compositor says it chose.
#
# A host layer-shell client stands in for wmenu: wl_test_client -l
# opens a top strip with no output assigned, exactly wmenu's shape,
# and paints a flat color so grim can find it.  No session, no
# scrotwmd -- the launcher on MOD+p forks on the host, and this is
# that path.
#
# usage: sh test_multihead_menu.sh <swm-wl> <wl_test_client> [ppm_region]

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
TESTCLIENT="${2:-$ROOT/build/regress/wl_test_client}"
case "$TESTCLIENT" in /*) ;; *) TESTCLIENT="$PWD/$TESTCLIENT" ;; esac
PPM_REGION="${3:-$ROOT/build/regress/ppm_region}"

OUT_W=800
OUT_H=600
A_COLOR=3366cc		# the launcher opened on monitor 1
B_COLOR=cc6633		# the launcher opened on monitor 2
STRIP_PCT=50		# a top strip fills most of a thin top band
GONE_PCT=5		# not on this monitor at all
BAND_H=24		# the strip is 28px; read a band just inside it

. "$ROOT/regress/tally.sh"
PLAN=5

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"
[ -x "$TESTCLIENT" ] || skip "no wl_test_client at $TESTCLIENT"
[ -x "$PPM_REGION" ] || skip "no ppm_region at $PPM_REGION"
GRIM="$(command -v grim 2> /dev/null || true)"
WTYPE="$(command -v wtype 2> /dev/null || true)"
[ -n "$GRIM" ] && [ -n "$WTYPE" ] || skip "grim or wtype not installed"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/mhmenu.XXXXXX")
WM_PID=""
# The launchers are what our compositor spawned: its descendants, found
# by the PID we started -- never by name, which would also kill every
# other wl_test_client on the box (another suite's, or the shell that
# ran this one).
_kill_spawned() {
	[ -n "$WM_PID" ] || return 0
	for _c in $(pgrep -P "$WM_PID" 2> /dev/null); do
		for _g in $(pgrep -P "$_c" 2> /dev/null); do
			kill "$_g" 2> /dev/null || true
		done
		kill "$_c" 2> /dev/null || true
	done
}
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	_kill_spawned
	if [ -n "$WM_PID" ]; then
		kill "$WM_PID" 2> /dev/null || true
		wait "$WM_PID" 2> /dev/null || true
	fi
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

cat > "$WORK/swm.conf" <<EOF
bar_enabled		= 0
modkey			= Mod4
border_width		= 1
wayland_output_width	= $OUT_W
wayland_output_height	= $OUT_H
session_default		= host
program[la]		= $TESTCLIENT -l 3 -c $A_COLOR -d 120000
program[lb]		= $TESTCLIENT -l 3 -c $B_COLOR -d 120000
bind[la]		= MOD+p
bind[lb]		= MOD+o
bind[rg_1]		= MOD+q
bind[rg_2]		= MOD+w
EOF

unset LD_PRELOAD

( cd "$WORK" && WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
    WLR_HEADLESS_OUTPUTS=2 XDG_RUNTIME_DIR="$WORK" \
    exec "$SWM_WL" -f "$WORK/swm.conf" ) > "$WORK/wm.log" 2>&1 &
WM_PID=$!
SOCK=""
_i=0
while [ $_i -lt 100 ]; do
	SOCK=$(sed -n 's/.*Running on Wayland display //p' "$WORK/wm.log" \
	    2> /dev/null | tr -d '\n')
	[ -n "$SOCK" ] && break
	sleep 0.1
	_i=$((_i + 1))
done
if [ -z "$SOCK" ]; then
	tail -5 "$WORK/wm.log" | sed 's/^/    /'
	skip_note "the compositor did not start" 5
	tally_done
fi

# DISPLAY unset: the host may run its own X server and a tool that finds
# one talks to it instead of the compositor under test.
_k() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$WTYPE" "$@" 2>> "$WORK/wm.log" || true
}
# <output> <color> <minpct> [maxpct]: how much of that monitor's top
# band is that color?  0 inside the band, 1 outside, 2 if no shot came.
_band() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$GRIM" -o "$1" -t ppm "$WORK/$1.ppm" 2>> "$WORK/wm.log" ||
	    return 2
	"$PPM_REGION" -c "$2" "$WORK/$1.ppm" 4 2 $((OUT_W - 8)) "$BAND_H" \
	    "$3" "${4:-100}" > "$WORK/region.txt" 2>&1
}
# The same, waited for: pixels arrive a frame or two after the key.
_await() {
	_j=0
	while [ $_j -lt 40 ]; do
		_band "$@" && return 0
		sleep 0.5
		_j=$((_j + 1))
	done
	return 1
}
# Why a band read failed: the pixels, and the compositor's log, which
# also holds the launcher's stderr.  The work dir goes at exit, so a
# failure that does not print the log leaves nothing to debug.  The
# xkbcomp warnings that every virtual keyboard prints are left out.
_why() {
	sed 's/^/    /' "$WORK/region.txt" 2> /dev/null
	echo "    --- compositor log (last 20 lines) ---"
	grep -avE '^>|XKEYBOARD keymap|^Errors from xkbcomp' "$WORK/wm.log" \
	    2> /dev/null | tail -20 | sed 's/^/    /'
}
# Close the launcher stand-in so the next scenario starts clean.
_close_clients() {
	_kill_spawned
	sleep 1
}

# ── Which output backs which region ─────────────────────────────────
# Region order is the headless backend's business, so discover it:
# focus region 1, open the launcher there, and see which monitor lit
# up.  That is HOME1; the other is HOME2.
_k -M logo -k q -m logo
sleep 1
_k -M logo -k p -m logo

HOME1=""
HOME2=""
_i=0
while [ $_i -lt 40 ]; do
	if _band HEADLESS-1 "$A_COLOR" "$STRIP_PCT"; then
		HOME1=HEADLESS-1
		HOME2=HEADLESS-2
		break
	fi
	if _band HEADLESS-2 "$A_COLOR" "$STRIP_PCT"; then
		HOME1=HEADLESS-2
		HOME2=HEADLESS-1
		break
	fi
	sleep 0.5
	_i=$((_i + 1))
done

if [ -z "$HOME1" ]; then
	_why
	fail "the launcher opened on the focused monitor (region 1)"
	fail "the launcher is not also on the other monitor (region 1)"
	fail "the launcher opened on the focused monitor (region 2)"
	fail "the launcher is not also on the other monitor (region 2)"
	fail "a swapped workspace keeps the launcher on the focused monitor"
	tally_done
fi
pass "the launcher opened on the focused monitor (region 1: $HOME1)"

# It must not straddle onto the other monitor.
_band "$HOME2" "$A_COLOR" "$GONE_PCT"
if [ $? -eq 1 ]; then
	pass "the launcher is not also on the other monitor"
else
	_why
	fail "the launcher rendered on both monitors at once"
fi
_close_clients

# ── The launcher follows the focus to the second monitor ────────────
# This is the pair of bugs: the second monitor is not first in the
# list and sits at a non-zero layout origin, so both the choice and
# the coordinates have to be right for the strip to land here.
_k -M logo -k w -m logo
sleep 1
_k -M logo -k o -m logo
if _await "$HOME2" "$B_COLOR" "$STRIP_PCT"; then
	pass "the launcher opened on the focused monitor (region 2: $HOME2)"
else
	_why
	fail "the launcher did not open on $HOME2 with region 2 focused"
fi
_band "$HOME1" "$B_COLOR" "$GONE_PCT"
if [ $? -eq 1 ]; then
	pass "the launcher is not also on the other monitor"
else
	_why
	fail "the launcher jumped back to $HOME1 (chose or placed wrong)"
fi
_close_clients

# ── A swapped workspace keeps the launcher on the focused monitor ────
# Focus region 1, swap workspace 2 onto it (MOD+2), and open the
# launcher: it tracks the focused region, not whichever workspace or
# region is first in a list.
_k -M logo -k q -m logo
sleep 1
_k -M logo -k 2 -m logo
sleep 1
_k -M logo -k p -m logo
if _await "$HOME1" "$A_COLOR" "$STRIP_PCT" &&
    { _band "$HOME2" "$A_COLOR" "$GONE_PCT"; [ $? -eq 1 ]; }; then
	pass "a swapped workspace keeps the launcher on the focused monitor"
else
	_why
	fail "the launcher left the focused monitor after a workspace swap"
fi

tally_done
