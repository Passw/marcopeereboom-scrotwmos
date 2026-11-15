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

# The library's free-window predicate, asked of both backends.
#
# libswm paints a window's border from win_free(), which is
# win->ws == win->s->r->ws: is this window on the screen's root
# workspace?  color_focus and color_focus_free are separate config
# keys, so the answer is on the glass, in the border of a focused
# window.
#
# swm-x11 keeps a root region outside the region list holding
# workspace -1, so the question means what it says.  swm-wl pointed
# swm_screen.r at whichever region had the focus, so it asked "is
# this window on the focused monitor" and every focused window came
# back free.  Nothing caught it because the suites that check a
# focus border leave color_focus_free at its default, which is the
# same color.  This one sets the two apart.
#
# Two backends, one question, one file: the predicate is libswm's,
# and a backend that answers it differently is the bug.
#
# usage: test_win_free.sh <swm-wl> <wl_testapp> <swm-x11>
#            <x11_test_client> <ppm_region>

set -u

# The live spectrwm session preloads libswmhack into everything; it
# corrupts WM tests through _SWM_WS injection.
unset LD_PRELOAD

SWM_WL="$1"
TESTAPP="$2"
SWM_X11="$3"
CLIENT="$4"
PPM="$5"

OUT_W=800
OUT_H=600
BORDER=6
FOCUS_COLOR=00ff00		# color_focus: what a tiled window gets
FREE_COLOR=ff00ff		# color_focus_free: what it must not get
APP_COLOR=3366cc

PLAN=4
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/winfree.XXXXXX")
SHOTS="$(cd "$(dirname "$0")" && pwd)/screenshots"
mkdir -p "$SHOTS"
WM_PID=""
XVFB_PID=""
CLIENT_PID=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	[ -n "$CLIENT_PID" ] && kill "$CLIENT_PID" 2> /dev/null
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

echo "=== free-window predicate ==="

# The four edges of the one tiled window, each of which must be the
# focus color.  A single strip could be a stray; four cannot.
_border_is() {
	_shot="$1"
	_c="$2"
	"$PPM" -c "$_c" "$_shot" 0 0 $OUT_W $BORDER 95 \
	    > "$WORK/border.txt" 2>&1 &&
	"$PPM" -c "$_c" "$_shot" 0 $((OUT_H - BORDER)) \
	    $OUT_W $OUT_H 95 >> "$WORK/border.txt" 2>&1 &&
	"$PPM" -c "$_c" "$_shot" 0 0 $BORDER $OUT_H 95 \
	    >> "$WORK/border.txt" 2>&1 &&
	"$PPM" -c "$_c" "$_shot" $((OUT_W - BORDER)) 0 \
	    $OUT_W $OUT_H 95 >> "$WORK/border.txt" 2>&1
}
# <wtype args>: keys typed at the running swm-wl.
_wl_keys() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$WTYPE" "$@" 2>> "$WORK/wl.log" || true
}
# <color>: swm-wl's screen shot until the window's border is color,
# 15 seconds at most.
_wl_border() {
	_j=0
	while [ $_j -lt 30 ]; do
		env -u DISPLAY WAYLAND_DISPLAY="$SOCK" \
		    XDG_RUNTIME_DIR="$WORK" "$GRIM" -t ppm \
		    "$WORK/wl.ppm" 2>> "$WORK/wl.log" || true
		_border_is "$WORK/wl.ppm" "$1" && return 0
		sleep 0.5
		_j=$((_j + 1))
	done
	return 1
}
# <backend> <shot>: the border of the one tiled window.
_verdict() {
	if _border_is "$2" "$FOCUS_COLOR"; then
		pass "$1 paints a focused tiled window with color_focus"
	elif _border_is "$2" "$FREE_COLOR"; then
		fail "$1 paints it with color_focus_free: it thinks the window is free"
	else
		sed 's/^/    /' "$WORK/border.txt" 2> /dev/null
		fail "$1 painted the border neither color"
	fi
}

CONF="bar_enabled		= 0
modkey			= Mod4
border_width		= $BORDER
color_focus		= rgb:00/ff/00
color_focus_free	= rgb:ff/00/ff"

# ── swm-wl, headless ────────────────────────────────────────────────
GRIM="$(command -v grim 2> /dev/null || true)"
WTYPE="$(command -v wtype 2> /dev/null || true)"
if [ ! -x "$SWM_WL" ] || [ ! -x "$TESTAPP" ] || [ ! -x "$PPM" ] ||
    [ -z "$GRIM" ] || [ -z "$WTYPE" ]; then
	skip_note "swm-wl, wl_testapp, ppm_region, grim or wtype missing" 3
else
	cat > "$WORK/wl.conf" <<EOF
$CONF
session_default		= host
wayland_output_width	= $OUT_W
wayland_output_height	= $OUT_H
autorun			= ws[1]:$TESTAPP -t wf -c $APP_COLOR -p solid -d 60000
EOF
	# Started as from a terminal inside a desktop, which exports
	# SWM_STARTED to everything it spawns.  swm-wl never re-execs, so
	# its own cold start must run autorun anyway: this window is the
	# autorun, and the case fails if the marker is read.
	SWM_STARTED=YES SWM_RESTART=YES \
	    WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	    WLR_HEADLESS_OUTPUTS=1 XDG_RUNTIME_DIR="$WORK" \
	    "$SWM_WL" -f "$WORK/wl.conf" > "$WORK/wl.log" 2>&1 &
	WM_PID=$!
	SOCK=$(wl_socket "$WORK/wl.log" "$WORK" 100)
	if [ -z "$SOCK" ]; then
		tail -3 "$WORK/wl.log" | sed 's/^/    /'
		skip_note "swm-wl did not start" 3
	else
		# Wait for the client's own pixels, then read the frame
		# around them.
		_i=0
		while [ $_i -lt 40 ]; do
			env -u DISPLAY WAYLAND_DISPLAY="$SOCK" \
			    XDG_RUNTIME_DIR="$WORK" "$GRIM" -t ppm \
			    "$WORK/wl.ppm" 2>> "$WORK/wl.log" || true
			"$PPM" -c "$APP_COLOR" "$WORK/wl.ppm" \
			    $((BORDER + 2)) $((BORDER + 2)) \
			    $((OUT_W - BORDER - 2)) $((OUT_H - BORDER - 2)) \
			    90 > /dev/null 2>&1 && break
			sleep 0.5
			_i=$((_i + 1))
		done
		env -u DISPLAY WAYLAND_DISPLAY="$SOCK" \
		    XDG_RUNTIME_DIR="$WORK" "$GRIM" -t png \
		    "$SHOTS/winfree_wl.png" 2>> "$WORK/wl.log" || true
		_verdict swm-wl "$WORK/wl.ppm"

		# And the other answer: free_toggle puts the window on
		# the root workspace, where win_free() is true.  A
		# predicate that can only ever say "no" is as wrong as
		# one that can only say "yes".
		_wl_keys -M logo -M shift -k grave -m shift -m logo
		if _wl_border "$FREE_COLOR"; then
			pass "swm-wl paints a freed window with color_focus_free"
		else
			sed 's/^/    /' "$WORK/border.txt" 2> /dev/null
			fail "swm-wl did not paint the freed window as free"
		fi

		# Back on ws1, then floated and freed again.  free_toggle
		# asks win_free(), as spectrwm's does, so a floating
		# window goes free too and does not drop into the tiling.
		_wl_keys -M logo -M shift -k grave -m shift -m logo
		_wl_border "$FOCUS_COLOR" &&
		    _wl_keys -M logo -k t -m logo &&
		    _wl_keys -M logo -M shift -k grave -m shift -m logo
		if _wl_border "$FREE_COLOR"; then
			pass "swm-wl frees a floating window"
		else
			sed 's/^/    /' "$WORK/border.txt" 2> /dev/null
			fail "swm-wl did not free the floating window"
		fi
	fi
	kill "$WM_PID" 2> /dev/null
	wait "$WM_PID" 2> /dev/null
	WM_PID=""
fi

# ── swm-x11 under Xvfb ──────────────────────────────────────────────
if [ ! -x "$SWM_X11" ] || [ ! -x "$CLIENT" ] || [ ! -x "$PPM" ] ||
    ! command -v Xvfb > /dev/null 2>&1 ||
    ! command -v import > /dev/null 2>&1; then
	skip_note "swm-x11, x11_test_client, Xvfb or import missing" 1
	tally_done
fi

if ! xvfb_start ${OUT_W}x${OUT_H}x24 "$WORK"; then
	skip_note "Xvfb did not start" 1
	tally_done
fi

printf '%s\n' "$CONF" > "$WORK/x11.conf"
env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$SWM_X11" -c "$WORK/x11.conf" > "$WORK/x11.log" 2>&1 &
WM_PID=$!
sleep 2
env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$CLIENT" -c "$APP_COLOR" -t wf -d 60000 > "$WORK/client.log" 2>&1 &
CLIENT_PID=$!

_i=0
while [ $_i -lt 40 ]; do
	env -u WAYLAND_DISPLAY DISPLAY="$DPY" import -depth 8 -window root \
	    "$WORK/x11.ppm" 2>> "$WORK/import.err" || true
	"$PPM" -c "$APP_COLOR" "$WORK/x11.ppm" \
	    $((BORDER + 2)) $((BORDER + 2)) \
	    $((OUT_W - BORDER - 2)) $((OUT_H - BORDER - 2)) \
	    90 > /dev/null 2>&1 && break
	sleep 0.5
	_i=$((_i + 1))
done
env -u WAYLAND_DISPLAY DISPLAY="$DPY" import -depth 8 -window root \
    "$SHOTS/winfree_x11.png" 2>> "$WORK/import.err" || true
_verdict swm-x11 "$WORK/x11.ppm"

tally_done
