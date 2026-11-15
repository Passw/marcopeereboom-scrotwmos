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

# Colors, one model, asked of both backends.
#
# libswm holds every screen's colors: what the config gave, spectrwm's
# defaults for the rest, and spectrwm's fallbacks between them.  A
# backend only paints them.  swm-wl used to keep its own: a table of
# named colors whose green was the web's 008000, not X's 00ff00; its
# own defaults (a freed window's border red, where spectrwm's is
# yellow); and a bar that read +@fg=n; and +@bg=n; as "the selected
# color" for any n.  swm-x11 had the colors right but never handed
# libswm its screens, so libswm's per-workspace keys (a workspace's
# name) went nowhere.
#
# One config, both backends, the same pixels expected:
#   - color_focus = green is X's green on a focused window's border;
#   - the bar draws the workspace's name (name = ws[1]:...) on entry 1
#     of bar_color, in entry 1 of bar_font_color;
#   - a freed window's border is spectrwm's color_focus_free, yellow,
#     which this config does not set.
#
# usage: test_colors.sh <swm-wl> <wl_testapp> <swm-x11>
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
BAR_Y0=4		# a band inside the bar, across the name's capitals
BAR_Y1=12
GREEN=00ff00		# color_focus = green, X's
YELLOW=ffff00		# spectrwm's color_focus_free
BAR_BG=000080		# bar_color, entry 0
BAR_BG1=00ffff		# bar_color, entry 1: behind the name
BAR_FG1=ff0000		# bar_font_color, entry 1: the name
APP_COLOR=3366cc

PLAN=6
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/colors.XXXXXX")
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

echo "=== colors ==="

CONF="modkey			= Mod4
session_default		= host
bar_font		= Terminus:pixelsize=20
border_width		= $BORDER
color_focus		= green
bar_color		= rgb:00/00/80, rgb:00/ff/ff
bar_font_color		= rgb:ff/ff/ff, rgb:ff/00/00
bar_format		= +@bg=1;+@fg=1;+D
name			= ws[1]:MMMMMMMMMMMM"

# The window's bottom edge and its left edge below the bar: the color
# of each must be $2.  The top edge sits under the bar.
_border_is() {
	"$PPM" -c "$2" "$1" 0 $((OUT_H - BORDER)) $OUT_W $OUT_H 95 \
	    > "$WORK/border.txt" 2>&1 &&
	"$PPM" -c "$2" "$1" 0 $((OUT_H / 2)) $BORDER $OUT_H 95 \
	    >> "$WORK/border.txt" 2>&1
}

# <shot>: a freed window floats wherever its backend puts it; its
# border is somewhere on the screen, all of it $YELLOW.
_free_is() {
	"$PPM" -c "$YELLOW" "$1" 0 0 $OUT_W $OUT_H 0.5 > "$WORK/border.txt" 2>&1
}

# <backend> <shot>: the bar's band holds the name on entry 1 of
# bar_color in entry 1 of bar_font_color, beside entry 0.
_bar_verdict() {
	if "$PPM" -c "$BAR_BG1" "$2" 0 $BAR_Y0 400 $BAR_Y1 3 \
	    > "$WORK/bar.txt" 2>&1 &&
	    "$PPM" -c "$BAR_FG1" "$2" 0 $BAR_Y0 400 $BAR_Y1 0.2 \
	    >> "$WORK/bar.txt" 2>&1 &&
	    "$PPM" -c "$BAR_BG" "$2" 0 $BAR_Y0 $OUT_W $BAR_Y1 30 \
	    >> "$WORK/bar.txt" 2>&1; then
		pass "$1 draws the workspace's name in the bar's entry 1 colors"
	else
		sed 's/^/    /' "$WORK/bar.txt" 2> /dev/null
		fail "$1 did not draw the name on bar_color[1] in bar_font_color[1]"
		return 1
	fi
}

# <backend> <shot>: the focused tiled window's border.
_named_verdict() {
	if _border_is "$2" "$GREEN"; then
		pass "$1 paints color_focus = green as X's green"
	else
		sed 's/^/    /' "$WORK/border.txt" 2> /dev/null
		fail "$1 did not paint green as 00ff00"
	fi
}

# ── swm-wl, headless ────────────────────────────────────────────────
GRIM="$(command -v grim 2> /dev/null || true)"
WTYPE="$(command -v wtype 2> /dev/null || true)"
if [ ! -x "$SWM_WL" ] || [ ! -x "$TESTAPP" ] || [ ! -x "$PPM" ] ||
    [ -z "$GRIM" ] || [ -z "$WTYPE" ]; then
	skip_note "swm-wl, wl_testapp, ppm_region, grim or wtype missing" 3
else
	cat > "$WORK/wl.conf" <<EOF
$CONF
wayland_output_width	= $OUT_W
wayland_output_height	= $OUT_H
autorun			= ws[1]:$TESTAPP -t col -c $APP_COLOR -p solid -d 60000
EOF
	WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	    WLR_HEADLESS_OUTPUTS=1 XDG_RUNTIME_DIR="$WORK" \
	    "$SWM_WL" -f "$WORK/wl.conf" > "$WORK/wl.log" 2>&1 &
	WM_PID=$!
	SOCK=$(wl_socket "$WORK/wl.log" "$WORK" 100)
	if [ -z "$SOCK" ]; then
		tail -3 "$WORK/wl.log" | sed 's/^/    /'
		skip_note "swm-wl did not start" 3
	else
		_wshot() {
			env -u DISPLAY WAYLAND_DISPLAY="$SOCK" \
			    XDG_RUNTIME_DIR="$WORK" "$GRIM" -t ppm \
			    "$WORK/wl.ppm" 2>> "$WORK/wl.log" || true
		}
		_i=0
		while [ $_i -lt 40 ]; do
			_wshot
			"$PPM" -c "$APP_COLOR" "$WORK/wl.ppm" \
			    $((BORDER + 2)) $((OUT_H / 2)) \
			    $((OUT_W - BORDER - 2)) $((OUT_H - BORDER - 2)) \
			    90 > /dev/null 2>&1 && break
			sleep 0.5
			_i=$((_i + 1))
		done
		env -u DISPLAY WAYLAND_DISPLAY="$SOCK" \
		    XDG_RUNTIME_DIR="$WORK" "$GRIM" -t png \
		    "$SHOTS/colors_wl.png" 2>> "$WORK/wl.log" || true
		_named_verdict swm-wl "$WORK/wl.ppm"
		_bar_verdict swm-wl "$WORK/wl.ppm" ||
		    grep -i 'font\|bar' "$WORK/wl.log" | head -5 |
		    sed 's/^/    /'

		# free_toggle: the window is free, and no free color is
		# set, so its border is spectrwm's default.
		env -u DISPLAY WAYLAND_DISPLAY="$SOCK" \
		    XDG_RUNTIME_DIR="$WORK" "$WTYPE" -M logo -M shift \
		    -k grave -m shift -m logo 2>> "$WORK/wl.log" || true
		_j=0
		_free=0
		while [ $_j -lt 30 ]; do
			_wshot
			_free_is "$WORK/wl.ppm" && _free=1 && break
			sleep 0.5
			_j=$((_j + 1))
		done
		if [ "$_free" -eq 1 ]; then
			pass "swm-wl paints a freed window spectrwm's yellow"
		else
			sed 's/^/    /' "$WORK/border.txt" 2> /dev/null
			fail "swm-wl did not paint the freed window yellow"
		fi
	fi
	kill "$WM_PID" 2> /dev/null
	wait "$WM_PID" 2> /dev/null
	WM_PID=""
fi

# ── swm-x11 under Xvfb ──────────────────────────────────────────────
if [ ! -x "$SWM_X11" ] || [ ! -x "$CLIENT" ] || [ ! -x "$PPM" ] ||
    ! command -v Xvfb > /dev/null 2>&1 ||
    ! command -v xdotool > /dev/null 2>&1 ||
    ! command -v import > /dev/null 2>&1; then
	skip_note "swm-x11, x11_test_client, Xvfb, xdotool or import missing" 3
	tally_done
fi

if ! xvfb_start ${OUT_W}x${OUT_H}x24 "$WORK"; then
	skip_note "Xvfb did not start" 3
	tally_done
fi

printf '%s\n' "$CONF" > "$WORK/x11.conf"
env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$SWM_X11" -c "$WORK/x11.conf" > "$WORK/x11.log" 2>&1 &
WM_PID=$!
sleep 2
env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$CLIENT" -c "$APP_COLOR" -t col -d 60000 > "$WORK/client.log" 2>&1 &
CLIENT_PID=$!

_xshot() {
	env -u WAYLAND_DISPLAY DISPLAY="$DPY" import -depth 8 -window root \
	    "$WORK/x11.ppm" 2>> "$WORK/import.err" || true
}
_i=0
while [ $_i -lt 40 ]; do
	_xshot
	"$PPM" -c "$APP_COLOR" "$WORK/x11.ppm" \
	    $((BORDER + 2)) $((OUT_H / 2)) \
	    $((OUT_W - BORDER - 2)) $((OUT_H - BORDER - 2)) \
	    90 > /dev/null 2>&1 && break
	sleep 0.5
	_i=$((_i + 1))
done
env -u WAYLAND_DISPLAY DISPLAY="$DPY" import -depth 8 -window root \
    "$SHOTS/colors_x11.png" 2>> "$WORK/import.err" || true
_named_verdict swm-x11 "$WORK/x11.ppm"
_bar_verdict swm-x11 "$WORK/x11.ppm"

env -u WAYLAND_DISPLAY DISPLAY="$DPY" xdotool key super+shift+grave \
    2>> "$WORK/x11.log" || true
_j=0
_free=0
while [ $_j -lt 30 ]; do
	_xshot
	_free_is "$WORK/x11.ppm" && _free=1 && break
	sleep 0.5
	_j=$((_j + 1))
done
if [ "$_free" -eq 1 ]; then
	pass "swm-x11 paints a freed window spectrwm's yellow"
else
	sed 's/^/    /' "$WORK/border.txt" 2> /dev/null
	fail "swm-x11 did not paint the freed window yellow"
fi

tally_done
