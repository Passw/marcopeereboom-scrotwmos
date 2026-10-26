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
# test_dom0_dmabuf.sh -- a container session with no screen VM, end to end
# (doc/design-gfx-all-vm.md, decisions 12 and 19): dom0 draws with pixman
# alone and imports no GPU buffer, so while no screen VM draws the
# desktop it offers a session no modifier, even with a GPU at hand.  The
# dev swm-wl, headless, its own renderer GLES2 on the first render node,
# an i915, for its native clients alone; a scrotwmd session (no
# isolation) that draws with GLES2 on the same node.  dom0 offers no
# modifier and says why, scrotwmd copies, and a window's pixels reach
# dom0's output from its copies: no buffer refused.  The window covers
# the output with no border.  Then dom0 on pixman: the same.  Then two
# outputs: the window full screen on the second, and never on the plane,
# as no buffer of dom0's is given (doc/design-dom0-scanout.md).  The
# screen VM's own legs, its frames shown and the sessions' modifiers
# from its first frame, are test_wl_screen's and the booted box's.
#
# usage: test_dom0_dmabuf.sh <swm-wl> <scrotwmd> <wl_test_client> <ppm_region>

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=10
U="usage: test_dom0_dmabuf.sh <swm-wl> <scrotwmd> <wl_test_client> <ppm_region>"
SWM_WL="${1:?$U}"
SCROTWMD="${2:?$U}"
CLIENT="${3:?$U}"
PPM="${4:?$U}"
for b in "$SWM_WL" "$SCROTWMD" "$CLIENT" "$PPM"; do
	[ -x "$b" ] || skip "no $b (make, make -C regress)"
done
command -v grim > /dev/null 2>&1 || skip "no grim"
command -v wtype > /dev/null 2>&1 || skip "no wtype"
NODE=""
for n in /dev/dri/renderD*; do
	[ -c "$n" ] && { NODE=$n; break; }
done
[ -n "$NODE" ] || skip "no render node"
[ "$(basename "$(readlink -f "/sys/class/drm/${NODE##*/}/device/driver")")" = \
    i915 ] || skip "the first render node is not i915"

abs() { echo "$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"; }
SWM_WL=$(abs "$SWM_WL"); SCROTWMD=$(abs "$SCROTWMD")
CLIENT=$(abs "$CLIENT"); PPM=$(abs "$PPM")

WORK=$(mktemp -d /tmp/d0dmabuf.XXXXXX)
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

cat > "$WORK/swm.conf" <<EOF2
bar_enabled = 0
border_width = 0
session_isolation[test] = none
session_daemon[test] = $SCROTWMD
session_default = test
wayland_output_width = 1920
wayland_output_height = 1080
program[term] = $CLIENT -t dmabuf -d 60000
EOF2
unset LD_PRELOAD
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" HOME="$WORK" WLR_BACKENDS=headless \
    WLR_RENDERER=gles2 WLR_RENDER_DRM_DEVICE="$NODE" \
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

wait_log() {
	_i=0
	while [ $_i -lt "$2" ]; do
		grep -q "$1" "$WORK/wm.log" && return 0
		sleep 0.1
		_i=$((_i + 1))
	done
	return 1
}

if wait_log 'dom0: sessions copy their frames (no screen VM draws the desktop)' 50 &&
    ! grep -q 'frames as dma-bufs\|frames may come as dma-bufs' \
    "$WORK/wm.log"; then
	pass "no screen VM: dom0 offers no modifier, and says why"
else
	grep 'dma-buf\|copied\|copy\|renderer' "$WORK/wm.log" |
	    sed 's/^/    /'
	fail "no screen VM, yet a modifier offered, or no reason said"
fi
if grep -q "renders into dom0's buffers" "$WORK/wm.log"; then
	fail "dom0 gave buffers with no screen VM to draw them"
else
	pass "no screen VM: dom0 gives the session no buffers"
fi

env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
    wtype -M alt -M shift -P Return -p Return -m shift -m alt \
    2> "$WORK/wtype.err"
wait_log 'session test: surface 1 created' 50 &&
    pass "a window in the session" ||
    fail "no window in the session"

sleep 2
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
    grim -t ppm "$WORK/shot.ppm" 2> "$WORK/grim.err"
# wl_test_client fills its window with 0x003366.
if "$PPM" -c 003366 "$WORK/shot.ppm" 100 100 1800 1000 90 > \
    "$WORK/ppm.out" 2>&1; then
	pass "dom0 shows the window's pixels from the session's copies"
else
	sed 's/^/    /' "$WORK/ppm.out" | tail -3
	fail "dom0 does not show the window's pixels"
fi
if grep -q 'session test: first frame' "$WORK/wm.log"; then
	pass "the session's frames copied"
else
	fail "no frame copied"
fi
if grep -q 'buffer refused\|buffer closed\|frame not ready' "$WORK/wm.log"; then
	grep 'buffer refused\|buffer closed\|frame not ready' "$WORK/wm.log" |
	    sed 's/^/    /'
	fail "a buffer was refused or a frame stalled"
else
	pass "no buffer refused, no frame stalled"
fi

# Again on pixman: copy mode, never on the plane.
kill "$WM_PID" 2> /dev/null
wait "$WM_PID" 2> /dev/null
WM_PID=""
rm -f "$WORK/wayland-0" "$WORK/wayland-0.lock"
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" HOME="$WORK" WLR_BACKENDS=headless \
    WLR_RENDERER=pixman \
    "$SWM_WL" -f "$WORK/swm.conf" > "$WORK/wm.out" 2> "$WORK/wm.log" &
WM_PID=$!
_i=0
while [ $_i -lt 100 ] && [ ! -S "$WORK/wayland-0" ]; do sleep 0.1; _i=$((_i + 1)); done
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY=wayland-0 \
    wtype -M alt -M shift -P Return -p Return -m shift -m alt \
    2>> "$WORK/wtype.err"
if wait_log 'session test: surface 1 created' 50 &&
    wait_log 'session test: first frame' 50; then
	pass "on pixman: a window in the session, its frames copied"
else
	fail "on pixman: no copied window"
fi
sleep 2
if grep -q "frames on the plane" "$WORK/wm.log"; then
	grep "frames on the plane" "$WORK/wm.log" | sed 's/^/    /'
	fail "on pixman: the copied window went on the plane"
else
	pass "on pixman: the copied window is drawn, never on the plane"
fi

# Two outputs: the window full screen on the right one, never on the
# plane: no buffer of dom0's is given with no screen VM.  Workspace 1's
# region on the right output: the pointer starts at the left one's
# 100,100, and stays there.
printf 'region = screen[1]:1920x1080+1920+0\nregion = screen[1]:1920x1080+0+0\n' \
    >> "$WORK/swm.conf"
kill "$WM_PID" 2> /dev/null
wait "$WM_PID" 2> /dev/null
WM_PID=""
rm -f "$WORK/wayland-0" "$WORK/wayland-0.lock"
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" HOME="$WORK" WLR_BACKENDS=headless \
    WLR_HEADLESS_OUTPUTS=2 WLR_RENDERER=gles2 WLR_RENDER_DRM_DEVICE="$NODE" \
    "$SWM_WL" -f "$WORK/swm.conf" > "$WORK/wm.out" 2> "$WORK/wm.log" &
WM_PID=$!
_i=0
while [ $_i -lt 100 ] && [ ! -S "$WORK/wayland-0" ]; do sleep 0.1; _i=$((_i + 1)); done
sleep 1
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY=wayland-0 \
    wtype -M alt -M shift -P Return -p Return -m shift -m alt \
    2>> "$WORK/wtype.err"
wait_log "session test: surface 1 created" 50 &&
    pass "two outputs: a window on the right one" ||
    fail "two outputs: no window"
sleep 2
if grep -q "frames on the plane" "$WORK/wm.log"; then
	grep 'output \|renders into' "$WORK/wm.log" | sed 's/^/    /'
	fail "two outputs: the full-screen window went on the plane"
else
	pass "two outputs: the full-screen window is drawn, never on the plane"
fi
tally_done
