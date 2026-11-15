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

# swm-x11 with two regions: a window moves from one to the other.
#
# The Wayland suite (test_multihead.sh) asks the headless backend for
# a second output.  Xvfb has no such switch — it serves one CRTC — so
# the two regions here come from the config's region key, which is
# how a person splits one wide screen and how spectrwm has always
# done it.  Either way the regions land in the same list on the
# screen, and that list is what the rg_N and mvrg_N bindings walk, so
# this covers the same code with the same keys on the other backend.
#
# It matters because the two backends resolve a region number through
# one function in libswm now, and they used to have three copies of
# that walk between them, numbered from different bases.
#
# usage: test_x11_regions.sh <swm-x11> <x11_test_client> <ppm_region>

set -u

# The live spectrwm session preloads libswmhack into everything; it
# corrupts WM tests through _SWM_WS injection.
unset LD_PRELOAD

SWM_X11="$1"
CLIENT="$2"
PPM="$3"

# One screen, split down the middle.  The bands stay a few pixels
# clear of each region's border.
SCR_W=1280
SCR_H=800
HALF=640
L_X0=4;   L_Y0=4; L_X1=$((HALF - 4));  L_Y1=$((SCR_H - 4))
R_X0=$((HALF + 4)); R_Y0=4; R_X1=$((SCR_W - 4)); R_Y1=$((SCR_H - 4))

A_COLOR=cc4400
B_COLOR=00cc44
ALONE_PCT=90			# a window with its region to itself
SHARE_PCT=35			# one of two tiled side by side
SHARE_MAX=65
GONE_PCT=5			# not in this region at all

PLAN=9
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

for tool in Xvfb xdotool import; do
	command -v "$tool" > /dev/null 2>&1 || skip "$tool not available"
done
[ -x "$SWM_X11" ] || skip "no swm-x11 at $SWM_X11"
[ -x "$CLIENT" ] || skip "no x11_test_client at $CLIENT"
[ -x "$PPM" ] || skip "no ppm_region at $PPM"

WORK=$(mktemp -d /tmp/swmx11rg.XXXXXX)
SHOTS="$(cd "$(dirname "$0")" && pwd)/screenshots"
mkdir -p "$SHOTS"
XVFB_PID=""
WM_PID=""
CA=""
CB=""

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	[ -n "$CA" ] && kill "$CA" 2> /dev/null
	[ -n "$CB" ] && kill "$CB" 2> /dev/null
	[ -n "$WM_PID" ] && kill "$WM_PID" 2> /dev/null
	if [ -n "$XVFB_PID" ]; then
		kill "$XVFB_PID" 2> /dev/null
		sleep 0.3
		kill -9 "$XVFB_PID" 2> /dev/null
	fi
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

echo "=== swm-x11 two-region tests ==="

# Xvfb picks a display nobody is serving, so this can never land on
# the session the person running the tests is looking at.
if ! xvfb_start ${SCR_W}x${SCR_H}x24 "$WORK"; then
	fail "Xvfb did not start"
	skip_note "no X server to test against" 8
	tally_done
fi
pass "Xvfb up on $DPY"

cat > "$WORK/swm.conf" <<EOF
bar_enabled		= 0
modkey			= Mod4
border_width		= 1
region			= screen[1]:${HALF}x${SCR_H}+0+0
region			= screen[1]:${HALF}x${SCR_H}+${HALF}+0
program[a]		= $CLIENT -c $A_COLOR -t rg-a -d 60000
program[b]		= $CLIENT -c $B_COLOR -t rg-b -d 60000
program[idx]		= sh -c 'echo "\$0" >> $WORK/idx.txt' \$region_index
bind[a]			= MOD+Shift+Return
bind[b]			= MOD+Shift+b
bind[idx]		= MOD+i
bind[rg_1]		= MOD+q
bind[rg_2]		= MOD+w
bind[mvrg_1]		= MOD+Shift+q
bind[mvrg_2]		= MOD+Shift+w
EOF

env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$SWM_X11" -c "$WORK/swm.conf" > "$WORK/wm.log" 2>&1 &
WM_PID=$!
sleep 2
if kill -0 "$WM_PID" 2> /dev/null; then
	pass "swm-x11 running with two regions"
else
	sed 's/^/    /' "$WORK/wm.log" | head -10
	fail "swm-x11 died at startup"
	skip_note "no window manager to drive" 7
	tally_done
fi

_k() {
	env -u WAYLAND_DISPLAY DISPLAY="$DPY" xdotool key "$1" \
	    2>> "$WORK/xdotool.err"
	sleep 1
}
# <left|right> <color> <minpct> [maxpct]: how much of that region is
# that client?  0 inside the band, 1 outside, 2 if the shot never
# came — a capture that failed must not read as bare glass.
_share() {
	env -u WAYLAND_DISPLAY DISPLAY="$DPY" import -depth 8 -window root \
	    "$WORK/shot.ppm" 2>> "$WORK/import.err" || return 2
	if [ "$1" = left ]; then
		"$PPM" -c "$2" "$WORK/shot.ppm" $L_X0 $L_Y0 $L_X1 $L_Y1 \
		    "$3" "${4:-100}" > "$WORK/region.txt" 2>&1
	else
		"$PPM" -c "$2" "$WORK/shot.ppm" $R_X0 $R_Y0 $R_X1 $R_Y1 \
		    "$3" "${4:-100}" > "$WORK/region.txt" 2>&1
	fi
}
_await() {
	_j=0
	while [ $_j -lt 30 ]; do
		_share "$@" && return 0
		sleep 0.5
		_j=$((_j + 1))
	done
	return 1
}
_await_gone() {
	_j=0
	while [ $_j -lt 30 ]; do
		_share "$1" "$2" "$GONE_PCT"
		[ $? -eq 1 ] && return 0
		sleep 0.5
		_j=$((_j + 1))
	done
	return 1
}
_why() {
	sed 's/^/    /' "$WORK/region.txt" 2> /dev/null
}
_shot() {
	env -u WAYLAND_DISPLAY DISPLAY="$DPY" import -depth 8 -window root \
	    "$SHOTS/$1.png" 2>> "$WORK/import.err" || true
}

# Focus the first region and open a window on it.
_k super+q
_k super+shift+Return
if _await left "$A_COLOR" "$ALONE_PCT"; then
	pass "a window opens in the region that has the focus"
else
	_why
	fail "the window never appeared in the first region"
	fail "the other region is not a copy of it (no window)"
	fail "a second window shares that region (no window)"
	fail "the key sends the focused window across (no window)"
	fail "the window left behind keeps its region (no window)"
	fail "the opposite key brings it back (no window)"
	fail "each region answers with its own number (no window)"
	tally_done
fi

_share right "$A_COLOR" "$GONE_PCT"
if [ $? -eq 1 ]; then
	pass "the other region is not a copy of it"
else
	_why
	fail "the window is in both regions at once"
fi

# A second window on the same workspace: the layout gives each half
# of the region, and the newer one takes the focus.
_k super+shift+b
if _await left "$B_COLOR" "$SHARE_PCT" "$SHARE_MAX" &&
    _await left "$A_COLOR" "$SHARE_PCT" "$SHARE_MAX"; then
	pass "a second window shares that region with the first"
	_shot x11_rg_01_two_windows
else
	_why
	fail "the two windows never tiled together in the first region"
fi

_k super+shift+w
if _await right "$B_COLOR" "$ALONE_PCT"; then
	pass "the key for the other region sends the focused window there"
	_shot x11_rg_02_moved
else
	_why
	fail "the focused window did not cross to the second region"
fi

# The discriminator: a window moved leaves its neighbor behind, and
# the neighbor spreads to fill the region.  A workspace swapped
# takes both across and leaves nothing.
if _await left "$A_COLOR" "$ALONE_PCT" && _await_gone left "$B_COLOR"; then
	pass "the window left behind keeps its region"
else
	_why
	fail "the first region did not keep the window that stayed"
fi

# The focus stayed where the window left from, so look at the window
# before sending it home.
_k super+w
_k super+shift+q
if _await left "$B_COLOR" "$SHARE_PCT" "$SHARE_MAX" &&
    _await_gone right "$B_COLOR"; then
	pass "the opposite key brings it back"
	_shot x11_rg_03_returned
else
	_why
	fail "the window did not come back to the first region"
fi

# The number a region answers with, which is get_region_index in
# libswm and the inverse of the walk the bindings just made.
_k super+q
_k super+i
_k super+w
_k super+i
sleep 1
if [ "$(tr -d '\n' < "$WORK/idx.txt" 2> /dev/null)" = "12" ]; then
	pass "each region answers with its own number"
else
	echo "    region_index said: $(tr '\n' ' ' < "$WORK/idx.txt" \
	    2> /dev/null), want 1 then 2"
	fail "the regions did not number themselves"
fi

tally_done
