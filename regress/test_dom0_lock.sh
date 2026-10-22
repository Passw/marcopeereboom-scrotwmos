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

# test_dom0_lock.sh -- the dom0's own lock screen, headless: nothing the
# pointer or the keyboard does while it is up reaches a window behind it,
# or that window's menu.
#
# The dom0 build locks with no client: MOD+Shift+Delete raises the
# compositor's own prompt.  Its pointer focus stayed on the window the
# pointer was over, so a click or a wheel went to a window the lock
# covers.  The ext-session-lock half is test_compositor_e2e.sh's 9i.
#
# The window draws its own cursor, magenta, and asks for it again once
# the lock is up: a window that kept the pointer could draw over the
# lock until the pointer moved.  It has a menu open when the lock comes
# up, which the lock must end, as any grab on the seat.
#
# There is no lock client here to hear the click, so "the window heard
# nothing" is a bounded wait after the injector returned: the window is
# sent its events in the dispatch that handles the injector's request,
# before the injector's round trip returns.  The same click and wheel
# reaching the window before the lock prove they are sent at all; the
# injector's own success and a compositor still answering afterwards
# prove the one under the lock was, and killed nothing.
#
# Then two outputs with the regions on one alone: the lock covers the
# other too (a floating window can reach an output with no region).
# Headless, an output with nothing on it is black either way, so the
# witness is the lock's own line for each output it covers.
#
# Usage: sh test_dom0_lock.sh <path/to/wl_testapp>
# Unlocking needs the root monitor (privsep_screen_verify), so this
# leg stops locked; it runs unprivileged, as test_dom0_autorun.sh does.

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
. "$ROOT/regress/musl_dom0.sh"

PLAN=10
TESTAPP=${1:?usage: test_dom0_lock.sh <wl_testapp>}
WLRCTL="$(command -v wlrctl 2>/dev/null || true)"
WTYPE="$(command -v wtype 2>/dev/null || true)"
GRIM="$(command -v grim 2>/dev/null || true)"
PPM_REGION="$(dirname "$TESTAPP")/ppm_region"

_why=$(musl_dom0_why)
[ -z "$_why" ] || skip "$_why"
[ -n "$WLRCTL" ] && [ -n "$WTYPE" ] && [ -n "$GRIM" ] && [ -x "$TESTAPP" ] &&
    [ -x "$PPM_REGION" ] ||
    skip "wlrctl, wtype, grim, wl_testapp or ppm_region not available"

WORK=$(mktemp -d /tmp/d0lock.XXXXXX)
[ -n "$WORK" ] && [ -d "$WORK" ] || exit 1
chmod 700 "$WORK"
WM_PID=""
APP_PID=""
cleanup() {
	trap : INT TERM HUP
	for _p in $APP_PID $WM_PID; do
		kill "$_p" 2> /dev/null
		wait "$_p" 2> /dev/null
	done
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

cat > "$WORK/c.conf" <<EOF
modkey			= Mod1
bar_enabled		= 0
session_default		= host
wayland_output_width	= 1280
wayland_output_height	= 800
EOF
env -i PATH=/usr/bin:/bin HOME="$WORK" WLR_BACKENDS=headless \
    XDG_RUNTIME_DIR="$WORK" \
    "$MUSL_DOM0_WL" -f "$WORK/c.conf" > "$WORK/wm.log" 2>&1 &
WM_PID=$!

SOCK=""
_i=0
while [ $_i -lt 100 ]; do
	SOCK=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' \
	    "$WORK/wm.log" | head -1)
	[ -n "$SOCK" ] && [ -S "$WORK/$SOCK" ] && break
	SOCK=""
	kill -0 "$WM_PID" 2> /dev/null || break
	sleep 0.1
	_i=$((_i + 1))
done
if [ -z "$SOCK" ]; then
	tail -4 "$WORK/wm.log" | sed 's/^/    /'
	fail "a click reaches the window before the lock"
	fail "a scroll reaches the window before the lock"
	fail "MOD+Shift+Delete raises the dom0 lock"
	fail "a click under the dom0 lock stays off the window"
	fail "a scroll under the dom0 lock stays off the window"
	fail "the window's own cursor is drawn over it"
	fail "under the dom0 lock, no window's cursor is drawn"
	fail "the dom0 lock ends the window's menu"
	fail "a key under the dom0 lock reaches neither menu nor window"
	tally_done
fi

wenv() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$@" 2>> "$WORK/wm.log"
}

# leg_spawn <runtime dir> <display> <command...>, for "&" only: it
# execs, so $! is the command itself and cleanup stops what it means
# to, not a subshell that would leave the command running.
leg_spawn() {
	_ls_dir="$1"; _ls_sock="$2"; shift 2
	exec env -u DISPLAY WAYLAND_DISPLAY="$_ls_sock" \
	    XDG_RUNTIME_DIR="$_ls_dir" "$@" 2>> "$_ls_dir/wm.log"
}
# Does the compositor still answer, with no crash in its log?  A crash on
# the event would pass a "nothing reached the window" assert by itself.
answers() {
	wenv "$GRIM" -t ppm "$WORK/alive.ppm" &&
	    ! grep -qE 'Assertion|Segmentation|Aborted' "$WORK/wm.log"
}

# stays_off <what> <pattern> <injector...>: the injector succeeds, the
# window hears nothing matching pattern, and the compositor answers.
stays_off() {
	_so_what="$1"; _so_pat="$2"; shift 2
	_so_n=$(lines_matching "$WORK/app.log" "$_so_pat")
	_so_sent=0
	if wenv "$@"; then
		_so_sent=1
	fi
	if [ "$_so_sent" -eq 1 ] &&
	    ! wait_lines_above "$WORK/app.log" "$_so_pat" "$_so_n" 10 &&
	    answers; then
		pass "$_so_what"
	else
		echo "    sent=$_so_sent heard: $_so_n ->" \
		    "$(lines_matching "$WORK/app.log" "$_so_pat")"
		tail -3 "$WORK/wm.log" | sed 's/^/    /'
		fail "$_so_what"
	fi
}

mkfifo "$WORK/cmd"
exec 6<> "$WORK/cmd"
leg_spawn "$WORK" "$SOCK" "$TESTAPP" -t behind -c 336699 -C ff00ff -d 60000 \
    < "$WORK/cmd" > "$WORK/app.log" &
APP_PID=$!
wait_lines_above "$WORK/app.log" '^FOCUS_IN' 0 50 || true

# Into a corner, then onto the window's middle, once.
wenv "$WLRCTL" pointer move -9000 -9000 || true
wenv "$WLRCTL" pointer move 640 400 || true
wait_lines_above "$WORK/app.log" '^POINTER_ENTER' 0 50 || true

# The cursor's hotspot is its top left: the square is below and right
# of the pointer.  Poll until the shot shows it.
_seen=0
_i=0
while [ "$_i" -lt 30 ]; do
	wenv "$GRIM" -c -t ppm "$WORK/before.ppm" || true
	"$PPM_REGION" -c ff00ff "$WORK/before.ppm" 644 404 660 420 90 \
	    > /dev/null 2>&1 && _seen=1 && break
	_i=$((_i + 1))
	sleep 0.1
done
if [ "$_seen" -eq 1 ]; then
	pass "the window's own cursor is drawn over it"
else
	fail "the window's own cursor is drawn over it"
fi

_b=$(lines_matching "$WORK/app.log" '^BUTTON ')
wenv "$WLRCTL" pointer click left || true
if wait_lines_above "$WORK/app.log" '^BUTTON ' "$_b" 50; then
	pass "a click reaches the window before the lock"
else
	sed 's/^/    /' "$WORK/app.log" | tail -4
	fail "a click reaches the window before the lock"
fi
_a=$(lines_matching "$WORK/app.log" '^AXIS ')
wenv "$WLRCTL" pointer scroll 5 0 || true
if wait_lines_above "$WORK/app.log" '^AXIS ' "$_a" 50; then
	pass "a scroll reaches the window before the lock"
else
	fail "a scroll reaches the window before the lock"
fi

# A menu open when the lock comes up: its grab would keep the seat.
echo popup >&6
wait_lines_above "$WORK/app.log" '^POPUP_MAPPED' 0 50 || true

# The lock takes the keyboard from the window: its FOCUS_OUT is the
# lock coming up.  The pointer does not move from here.
_f=$(lines_matching "$WORK/app.log" '^FOCUS_OUT')
wenv "$WTYPE" -M alt -M shift -k Delete -m shift -m alt || true
if wait_lines_above "$WORK/app.log" '^FOCUS_OUT' "$_f" 50; then
	pass "MOD+Shift+Delete raises the dom0 lock"
else
	tail -4 "$WORK/wm.log" | sed 's/^/    /'
	fail "MOD+Shift+Delete raises the dom0 lock"
fi
if grep -q '^POPUP_MAPPED' "$WORK/app.log" &&
    wait_lines_above "$WORK/app.log" '^POPUP_DONE' 0 50 &&
    grep -qE 'lock coming up: ending a seat grab held by .* \(pid [1-9][0-9]*\)' \
    "$WORK/wm.log"; then
	pass "the dom0 lock ends the window's menu"
else
	grep -v COMMITTED "$WORK/app.log" | sed 's/^/    /' | tail -4
	fail "the dom0 lock ends the window's menu"
fi

echo cursor >&6
wait_lines_above "$WORK/app.log" '^OK cursor' 0 50 || true
# The lock's cover is black where the window was blue: once the shot
# shows no blue there, it shows what the lock shows.
_gone=0
_i=0
while [ "$_i" -lt 30 ]; do
	wenv "$GRIM" -c -t ppm "$WORK/after.ppm" || true
	# Exit 1 is "outside": under 1% of the color.  elif reads the
	# status of the test it follows.
	if "$PPM_REGION" -c 336699 "$WORK/after.ppm" 100 100 140 140 1 \
	    > /dev/null 2>&1; then
		:
	elif [ $? -eq 1 ]; then
		if "$PPM_REGION" -c ff00ff "$WORK/after.ppm" \
		    644 404 660 420 1 > /dev/null 2>&1; then
			:
		elif [ $? -eq 1 ]; then
			_gone=1
		fi
		break
	fi
	_i=$((_i + 1))
	sleep 0.1
done
if grep -q '^OK cursor' "$WORK/app.log" && [ "$_gone" -eq 1 ]; then
	pass "under the dom0 lock, no window's cursor is drawn"
else
	"$PPM_REGION" -c ff00ff "$WORK/after.ppm" 644 404 660 420 2>&1 |
	    sed 's/^/    /'
	fail "under the dom0 lock, no window's cursor is drawn"
fi

stays_off "a key under the dom0 lock reaches neither menu nor window" \
    '^KEY press' "$WTYPE" -k x
stays_off "a click under the dom0 lock stays off the window" \
    '^BUTTON ' "$WLRCTL" pointer click left
stays_off "a scroll under the dom0 lock stays off the window" \
    '^AXIS ' "$WLRCTL" pointer scroll 5 0


# Two outputs, one region: both lock, the prompt on each.
for _p in $APP_PID $WM_PID; do
	kill "$_p" 2> /dev/null
	wait "$_p" 2> /dev/null
done
APP_PID=""
WM_PID=""
cat > "$WORK/c2.conf" <<EOF
modkey			= Mod1
bar_enabled		= 0
session_default		= host
wayland_output_width	= 1280
wayland_output_height	= 800
region			= screen[1]:1280x800+0+0
EOF
env -i PATH=/usr/bin:/bin HOME="$WORK" WLR_BACKENDS=headless \
    WLR_HEADLESS_OUTPUTS=2 XDG_RUNTIME_DIR="$WORK" \
    "$MUSL_DOM0_WL" -f "$WORK/c2.conf" > "$WORK/wm.log" 2>&1 &
WM_PID=$!
SOCK=""
_i=0
while [ $_i -lt 100 ]; do
	SOCK=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' \
	    "$WORK/wm.log" | head -1)
	[ -n "$SOCK" ] && [ -S "$WORK/$SOCK" ] && break
	SOCK=""
	sleep 0.1
	_i=$((_i + 1))
done
_cov=0
if [ -n "$SOCK" ]; then
	wenv "$WTYPE" -M alt -M shift -k Delete -m shift -m alt || true
	_i=0
	while [ $_i -lt 30 ] && [ $_cov -lt 2 ]; do
		sleep 0.1
		_cov=$(grep -c 'lock: output HEADLESS-[12] covered' \
		    "$WORK/wm.log")
		_i=$((_i + 1))
	done
fi
if [ "$_cov" -eq 2 ]; then
	pass "two outputs, one region: the lock covers both"
else
	grep 'lock:' "$WORK/wm.log" | sed 's/^/    /'
	fail "two outputs, one region: the lock covers both"
fi
tally_done
