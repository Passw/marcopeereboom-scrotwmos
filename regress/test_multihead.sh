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

# Two monitors.
#
# A second screen is a second region, with its own workspace shown on
# it.  swm-wl has carried the code for that since it grew
# new_output_handler — a region is allocated per output — and until
# this suite nothing had ever started it with more than one output.
# The first thing that did found a crash: on the way out, main()
# destroys the scene graph and then the backend, and destroying the
# backend hands every output a destroy event.  That handler restacks
# what is left, which asks the scene what is under the pointer.  With
# one monitor there was no region left and the restack was skipped by
# accident; with two, the survivor kept it going and the restack
# walked freed memory.
#
# The headless backend makes a second output on request, so none of
# this needs hardware.
#
# The second half moves a window from one monitor to the other and
# reads the answer off each monitor separately, which grim will do by
# name.  It found a second fault: the key that says move this window
# to that monitor swapped the two monitors' workspaces instead, which
# is a different thing that happens to look the same when one window
# is alone on its workspace.  So the test uses two, each painting a
# flat color of its own, and asks what stayed as well as what left.
# Two wl_testapps and not two terminals: a terminal brings fonts, a
# shell and a startup time to a test whose whole question is which
# screen a surface is on.
#
# usage: sh test_multihead.sh <swm-wl> [wl_testapp]

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
TESTAPP="${2:-$ROOT/build/regress/wl_testapp}"
case "$TESTAPP" in /*) ;; *) TESTAPP="$PWD/$TESTAPP" ;; esac
PPM_REGION="$ROOT/build/regress/ppm_region"
SHOTS="$ROOT/regress/screenshots"

OUT_W=800
OUT_H=600
# Two clients, told apart by the color they paint, because that is
# the only way to see which of them moved.
A_COLOR=3366cc
B_COLOR=cc6633
ALONE_PCT=90			# a window with the monitor to itself
SHARE_PCT=35			# one of two tiled side by side
SHARE_MAX=65
GONE_PCT=5			# not on this monitor at all

. "$ROOT/regress/tally.sh"
PLAN=12

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/multihead.XXXXXX")
WM_PID=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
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
# No sessions here: a host-only test.  The default must still be said
# -- an unnamed workspace with none spawns nothing.
session_default		= host
program[a]		= $TESTAPP -t mh-a -c $A_COLOR -p solid -d 120000
program[b]		= $TESTAPP -t mh-b -c $B_COLOR -p solid -d 120000
bind[a]			= MOD+Shift+Return
bind[b]			= MOD+Shift+b
program[idx]		= sh -c 'echo "\$0" >> $WORK/idx.txt' \$region_index
bind[idx]		= MOD+i
bind[rg_1]		= MOD+q
bind[rg_2]		= MOD+w
bind[mvrg_1]		= MOD+Shift+q
bind[mvrg_2]		= MOD+Shift+w
EOF

# <outputs>: start with that many, wait for the display, end it, and
# answer with the exit status.  A compositor that crashed on the way
# out says 139 here, which is the whole point.
run_with() {
	( cd "$WORK" && WLR_BACKENDS=headless \
	    WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	    WLR_HEADLESS_OUTPUTS="$1" XDG_RUNTIME_DIR="$WORK" \
	    exec "$SWM_WL" -f "$WORK/swm.conf" ) > "$WORK/wm$1.log" 2>&1 &
	WM_PID=$!
	wait_log 'Running on Wayland display' "$WORK/wm$1.log" 100
	kill -TERM "$WM_PID" 2> /dev/null
	wait "$WM_PID" 2> /dev/null
	_rc=$?
	WM_PID=""
	return "$_rc"
}

# One monitor, which is what every other suite runs: the control, so a
# failure below is about the second monitor and not about shutting
# down at all.
run_with 1
_rc=$?
if [ "$_rc" -eq 0 ]; then
	pass "the compositor ends cleanly with one monitor"
else
	tail -3 "$WORK/wm1.log" | sed 's/^/    /'
	fail "the compositor did not end cleanly with one monitor (exit $_rc)"
fi

run_with 2
_rc=$?
if [ "$(grep -cE 'output HEADLESS-[0-9]+:.*mode' "$WORK/wm2.log")" -eq 2 ]; then
	pass "both monitors come up"
else
	grep -i output "$WORK/wm2.log" | sed 's/^/    /'
	fail "the second monitor never appeared"
fi
if [ "$_rc" -eq 0 ]; then
	pass "the compositor ends cleanly with two monitors"
else
	tail -3 "$WORK/wm2.log" | sed 's/^/    /'
	fail "the compositor did not end cleanly with two monitors (exit $_rc)"
fi

# ── A window moves from one monitor to the other ────────────────────
#
# Everything above ends the compositor to read its exit status.  This
# half needs one running, so it starts a last one and keeps it.
#
# Which output wlroots hands over first is the headless backend's
# business, and regions are numbered in arrival order, so the suite
# does not assert that region 1 is HEADLESS-1.  It asserts the part
# that is swm-wl's: a window lands on exactly one monitor, the key
# named for the other one moves it and nothing else there, and the
# opposite key brings it back.
#
# Two clients, not one, and each painting its own color.  With a
# single window on a workspace, moving the window and moving the
# whole workspace put the same pixels on the same glass, so one
# window cannot tell the two apart — and swm-wl did the second while
# the key said the first.  With two, it is plain: send one across and
# the other must stay, keeping the monitor it is on.

if [ ! -x "$TESTAPP" ] || [ ! -x "$PPM_REGION" ]; then
	skip_note "wl_testapp or ppm_region not built" 9
	tally_done
fi
GRIM="$(command -v grim 2> /dev/null || true)"
WTYPE="$(command -v wtype 2> /dev/null || true)"
WLRCTL="$(command -v wlrctl 2> /dev/null || true)"
if [ -z "$GRIM" ] || [ -z "$WTYPE" ] || [ -z "$WLRCTL" ]; then
	skip_note "grim, wtype or wlrctl not installed" 9
	tally_done
fi

( cd "$WORK" && WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
    WLR_HEADLESS_OUTPUTS=2 XDG_RUNTIME_DIR="$WORK" \
    exec "$SWM_WL" -f "$WORK/swm.conf" ) > "$WORK/move.log" 2>&1 &
WM_PID=$!
SOCK=""
_i=0
while [ $_i -lt 100 ]; do
	SOCK=$(sed -n 's/.*Running on Wayland display //p' "$WORK/move.log" \
	    2> /dev/null | tr -d '\n')
	[ -n "$SOCK" ] && break
	sleep 0.1
	_i=$((_i + 1))
done
if [ -z "$SOCK" ]; then
	tail -3 "$WORK/move.log" | sed 's/^/    /'
	skip_note "the compositor did not start" 9
	tally_done
fi

# DISPLAY is unset for every client: the host may run an X server of its
# own, and a tool that finds one talks to it instead of to the
# compositor under test.
_k() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$WTYPE" "$@" 2>> "$WORK/move.log" || true
}
# <output> <color> <minpct> [maxpct]: how much of that monitor is
# that client?  Answers 0 inside the band, 1 outside it, 2 if the
# shot never came — a grim that failed must not read as bare glass.
_share() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$GRIM" -o "$1" -t ppm "$WORK/$1.ppm" 2>> "$WORK/move.log" ||
	    return 2
	"$PPM_REGION" -c "$2" "$WORK/$1.ppm" 4 4 \
	    $((OUT_W - 4)) $((OUT_H - 4)) "$3" "${4:-100}" \
	    > "$WORK/region.txt" 2>&1
}
_shot() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$GRIM" -o "$1" -t png "$SHOTS/$2.png" 2>> "$WORK/move.log" ||
	    true
}
# The same arguments, waited for.  Pixels arrive a frame or two after
# the key, and a client has to be told its size before it can paint.
_await() {
	_j=0
	while [ $_j -lt 40 ]; do
		_share "$@" && return 0
		sleep 0.5
		_j=$((_j + 1))
	done
	return 1
}
# <output> <color>: wait until that client is gone from that monitor.
_await_gone() {
	_j=0
	while [ $_j -lt 40 ]; do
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

mkdir -p "$SHOTS"

# Focus the first region and open the first window on it.
_k -M logo -k q -m logo
sleep 1
_k -M logo -M shift -k Return -m shift -m logo

HOME_OUT=""
AWAY_OUT=""
_i=0
while [ $_i -lt 40 ]; do
	if _share HEADLESS-1 "$A_COLOR" "$ALONE_PCT"; then
		HOME_OUT=HEADLESS-1
		AWAY_OUT=HEADLESS-2
		break
	fi
	if _share HEADLESS-2 "$A_COLOR" "$ALONE_PCT"; then
		HOME_OUT=HEADLESS-2
		AWAY_OUT=HEADLESS-1
		break
	fi
	sleep 0.5
	_i=$((_i + 1))
done

if [ -z "$HOME_OUT" ]; then
	_why
	fail "no monitor ever showed the first window"
	fail "the other monitor is not a copy of it (no window)"
	fail "a second window shares that monitor (no window)"
	fail "the key sends the focused window across (no window)"
	fail "the window left behind keeps its monitor (no window)"
	fail "the opposite key brings it back (no window)"
	fail "each monitor answers with its own number (no window)"
	fail "the pointer back on the focused window focuses its monitor (no window)"
	fail "a window opens on the empty monitor under the pointer (no window)"
	tally_done
fi
pass "a window opens on the monitor that has the focus ($HOME_OUT)"

# Two monitors are two regions, not one screen shown twice.
_share "$AWAY_OUT" "$A_COLOR" "$GONE_PCT"
if [ $? -eq 1 ]; then
	pass "the other monitor is not a copy of it"
else
	_why
	fail "the window is on both monitors at once"
fi

# A second window on the same workspace: the layout gives each of
# them half the monitor, and the newer one takes the focus.
_k -M logo -M shift -k b -m shift -m logo
if _await "$HOME_OUT" "$B_COLOR" "$SHARE_PCT" "$SHARE_MAX" &&
    _await "$HOME_OUT" "$A_COLOR" "$SHARE_PCT" "$SHARE_MAX"; then
	pass "a second window shares that monitor with the first"
	_shot "$HOME_OUT" mh_01_two_windows
else
	_why
	fail "the two windows never tiled together on $HOME_OUT"
fi

# Send the focused one across.  The binding is named for the region,
# and a region is a monitor.
_k -M logo -M shift -k w -m shift -m logo
if _await "$AWAY_OUT" "$B_COLOR" "$ALONE_PCT"; then
	pass "the key for the other monitor sends the focused window there"
	_shot "$AWAY_OUT" mh_02_moved
else
	_why
	fail "the focused window did not cross to $AWAY_OUT"
fi

# The discriminator.  A window moved leaves its neighbor where it
# was, and the neighbor spreads to fill the monitor.  A workspace
# swapped takes both windows with it and leaves bare glass.
if _await "$HOME_OUT" "$A_COLOR" "$ALONE_PCT" &&
    _await_gone "$HOME_OUT" "$B_COLOR"; then
	pass "the window left behind keeps its monitor"
	_shot "$HOME_OUT" mh_03_left_behind
else
	_why
	fail "$HOME_OUT did not keep the window that stayed"
fi

# And back.  The focus stayed on the monitor the window left, so the
# way home is to look at the window first, which is what a person
# does and what makes the pair of keys reversible.
_k -M logo -k w -m logo
sleep 1
_k -M logo -M shift -k q -m shift -m logo
if _await "$HOME_OUT" "$B_COLOR" "$SHARE_PCT" "$SHARE_MAX" &&
    _await_gone "$AWAY_OUT" "$B_COLOR"; then
	pass "the opposite key brings it back"
	_shot "$HOME_OUT" mh_04_returned
else
	_why
	fail "the window did not come back to $HOME_OUT"
fi

# The number a monitor answers with.  $region_index is get_region_index
# in libswm, and it used to ask whether the region was the screen's
# root.  swm-wl points that at whichever region has the focus, so
# every monitor called itself 0 and the bar's +R could not tell them
# apart.  Membership in the region list is the question, and the
# answer is the same arithmetic the rg_N bindings use.
_k -M logo -k q -m logo
sleep 1
_k -M logo -k i -m logo
sleep 1
_k -M logo -k w -m logo
sleep 1
_k -M logo -k i -m logo
sleep 2
if [ "$(tr -d '\n' < "$WORK/idx.txt" 2> /dev/null)" = "12" ]; then
	pass "each monitor answers with its own number"
else
	echo "    region_index said: $(tr '\n' ' ' < "$WORK/idx.txt" \
	    2> /dev/null), want 1 then 2"
	fail "the monitors did not number themselves"
fi

# Focus follows the pointer onto a monitor with no window on it.  Both
# windows are home now and the other monitor is bare.  Home is
# focused, the pointer goes over a window there, then onto the bare
# monitor, and the spawn key opens a window.  It opens where the
# pointer is, as swm-x11's and spectrwm's do.  swm-wl's pointer moved
# the focus only to a window under it: over bare glass nothing
# changed, and the window opened back home, on the monitor the pointer
# had come from.
#
# On the way the pointer goes back over the window it left: the bare
# monitor took the focus but not the keyboard, so that window is still
# the focused one, and its monitor has to be the focused one again.
#
# Monitors are told apart here by where they sit, not by name: grim
# reads a box of the layout, and the headless monitors sit side by side
# from 0.  Which one is home is read off the glass first.
_p() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$WLRCTL" pointer move "$@" 2>> "$WORK/move.log" || true
}
# <x> <color> <minpct>: how much of the monitor at layout x is that client?
_at() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$GRIM" -g "$1,0 ${OUT_W}x$OUT_H" -t ppm "$WORK/at.ppm" \
	    2>> "$WORK/move.log" || return 2
	"$PPM_REGION" -c "$2" "$WORK/at.ppm" 4 4 \
	    $((OUT_W - 4)) $((OUT_H - 4)) "$3" > "$WORK/region.txt" 2>&1
}
if _at 0 "$A_COLOR" "$SHARE_PCT"; then
	HOME_X=0
	AWAY_X=$OUT_W
else
	HOME_X=$OUT_W
	AWAY_X=0
fi
_k -M logo -k q -m logo
sleep 1
_p -9000 -9000
sleep 0.3
_p $((HOME_X + OUT_W / 4)) $((OUT_H / 2))
sleep 1
_p $((AWAY_X - HOME_X)) 0
sleep 1
_p $((HOME_X - AWAY_X)) 0
sleep 1
_k -M logo -k i -m logo
sleep 1
if [ "$(sed -n 3p "$WORK/idx.txt" 2> /dev/null)" = 1 ]; then
	pass "the pointer back on the focused window focuses its monitor"
else
	echo "    region_index said: $(sed -n 3p "$WORK/idx.txt" \
	    2> /dev/null), want 1"
	fail "the pointer back on the focused window left the focus away"
fi
_p $((AWAY_X - HOME_X)) 0
sleep 1
_k -M logo -M shift -k Return -m shift -m logo
_j=0
_ok=1
while [ $_j -lt 20 ]; do
	_at "$AWAY_X" "$A_COLOR" "$ALONE_PCT" && { _ok=0; break; }
	sleep 0.5
	_j=$((_j + 1))
done
if [ $_ok -eq 0 ]; then
	pass "a window opens on the empty monitor under the pointer"
	_shot "$AWAY_OUT" mh_05_pointer_spawn
else
	_why
	fail "the window opened away from the pointer's empty monitor"
fi

tally_done
