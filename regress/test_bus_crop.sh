#!/bin/sh
#
# Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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
# A session's buffer larger than its window (big_session): dom0 shows it
# inside the window's box alone.  Headless, 1280x720, one window tiled
# to all of it inside a red focus border 8 wide; the buffer is 2000x1500
# magenta.  Inside the box, magenta; on the border, red and no magenta.
#
# usage: test_bus_crop.sh <swm-wl> <big_session> <ppm_region>

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=4
U="usage: test_bus_crop.sh <swm-wl> <big_session> <ppm_region>"
SWM_WL="${1:?$U}"
BIG="${2:?$U}"
PPM="${3:?$U}"
for b in "$SWM_WL" "$BIG" "$PPM"; do
	[ -x "$b" ] || skip "no $b (make, make -C regress)"
done
command -v grim > /dev/null 2>&1 || skip "no grim"

abs() { echo "$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"; }
SWM_WL=$(abs "$SWM_WL"); BIG=$(abs "$BIG"); PPM=$(abs "$PPM")

WORK=$(mktemp -d /tmp/buscrop.XXXXXX)
[ -n "$WORK" ] && [ -d "$WORK" ] || exit 1
chmod 700 "$WORK"
WM_PID=""
cleanup() {
	trap : INT TERM HUP
	if [ -n "$WM_PID" ]; then
		kill "$WM_PID" 2> /dev/null
		sleep 0.5
		kill -9 "$WM_PID" 2> /dev/null
		wait "$WM_PID" 2> /dev/null
	fi
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

W=1280
H=720
BW=8
cat > "$WORK/swm.conf" <<EOF2
bar_enabled = 0
border_width = $BW
color_focus = rgb:ff/00/00
session_isolation[big] = none
session_daemon[big] = $BIG
session_default = big
wayland_output_width = $W
wayland_output_height = $H
EOF2
unset LD_PRELOAD
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" HOME="$WORK" WLR_BACKENDS=headless \
    WLR_RENDERER=pixman \
    "$SWM_WL" -f "$WORK/swm.conf" > "$WORK/wm.out" 2> "$WORK/wm.log" &
WM_PID=$!
SOCK=""
_i=0
while [ $_i -lt 100 ] && [ -z "$SOCK" ]; do
	kill -0 "$WM_PID" 2> /dev/null || break
	[ -S "$WORK/wayland-0" ] && SOCK=wayland-0
	[ -n "$SOCK" ] || sleep 0.1
	_i=$((_i + 1))
done
[ -n "$SOCK" ] || { tail -5 "$WORK/wm.log" | sed 's/^/    /';
    fail "dom0 served no socket"; tally_done; }

if wait_log 'big_session: 2000x1500 sent' "$WORK/wm.log" 100 &&
    wait_log 'session big: surface 1 created' "$WORK/wm.log" 100; then
	pass "a window of a buffer larger than its box"
else
	grep 'big' "$WORK/wm.log" | tail -4 | sed 's/^/    /'
	fail "no window of the big buffer"
fi

# Retried: a capture can come a frame early.
_in=0
_edge=0
_i=0
while [ $_i -lt 20 ]; do
	sleep 0.5
	env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
	    grim -t ppm "$WORK/shot.ppm" 2> "$WORK/grim.err" || continue
	"$PPM" -c ff00ff "$WORK/shot.ppm" $((BW + 2)) $((BW + 2)) \
	    $((W - BW - 2)) $((H - BW - 2)) 95 > "$WORK/in.txt" 2>&1 &&
	    _in=1
	# The right and the bottom border: past the box, where the
	# buffer's overhang would land.  Red, and no magenta at all.
	if [ "$_in" -eq 1 ] &&
	    "$PPM" -c ff0000 "$WORK/shot.ppm" $((W - BW)) 0 $W $H 95 \
	    > "$WORK/edge.txt" 2>&1 &&
	    "$PPM" -c ff0000 "$WORK/shot.ppm" 0 $((H - BW)) $W $H 95 \
	    >> "$WORK/edge.txt" 2>&1; then
		_edge=1
		break
	fi
	_i=$((_i + 1))
done
if [ "$_in" -eq 1 ]; then
	pass "the buffer shows inside the window's box"
else
	sed 's/^/    /' "$WORK/in.txt" 2>/dev/null
	fail "the buffer does not show inside the box"
fi
if [ "$_edge" -eq 1 ]; then
	pass "the border past the box is the border's color"
else
	sed 's/^/    /' "$WORK/edge.txt" 2>/dev/null
	fail "the border past the box is not the border's color"
fi
# ppm_region answers 1 when the share is under its band: under one
# pixel in a million, none.
"$PPM" -c ff00ff "$WORK/shot.ppm" $((W - BW)) 0 $W $H 0.0001 100 \
    > "$WORK/none.txt" 2>&1
_r=$?
"$PPM" -c ff00ff "$WORK/shot.ppm" 0 $((H - BW)) $W $H 0.0001 100 \
    >> "$WORK/none.txt" 2>&1
_s=$?
if [ "$_r" -eq 1 ] && [ "$_s" -eq 1 ]; then
	pass "none of the buffer past the window's box"
else
	sed 's/^/    /' "$WORK/none.txt"
	fail "the buffer shows past the window's box"
fi
tally_done
