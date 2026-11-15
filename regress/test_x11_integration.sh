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

# Integration tests for the scrotwmos X11 backend.
#
# Starts Xvfb on a free display, launches swm-x11 inside it, opens
# test windows, and verifies tiling, focus, workspace switching, and
# window lifecycle using xdotool/xprop/xwininfo.
#
# SAFETY: Uses its own DISPLAY, never touches :0. Kills by PID only.
#
# Usage: sh test_x11_integration.sh [path/to/swm-x11]

set -e

# --- Configuration ---

SWM="${1:-../build/bin/swm-x11/swm-x11}"
DISPLAY_NUM=
SCREEN_W=1280
SCREEN_H=1024
DEPTH=24
TIMEOUT=5		# seconds to wait for conditions

# --- State tracking (kill by PID only) ---

XVFB_PID=""
SWM_PID=""
CLIENT_PIDS=""
TMPCONF=""

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	# Kill clients first, then WM, then Xvfb. By PID only.
	for pid in $CLIENT_PIDS; do
		kill "$pid" 2>/dev/null || true
		wait "$pid" 2>/dev/null || true
	done
	if [ -n "$SWM_PID" ]; then
		kill "$SWM_PID" 2>/dev/null || true
		wait "$SWM_PID" 2>/dev/null || true
	fi
	if [ -n "$XVFB_PID" ]; then
		kill "$XVFB_PID" 2>/dev/null || true
		wait "$XVFB_PID" 2>/dev/null || true
	fi
	rm -f "$TMPCONF"
}

trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# --- Counters ---

PLAN=21
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

# --- Helpers ---

# Wait for a condition with timeout.
wait_for() {
	_i=0
	while [ "$_i" -lt "$((TIMEOUT * 10))" ]; do
		if "$@" >/dev/null 2>&1; then
			return 0
		fi
		sleep 0.1
		_i=$((_i + 1))
	done
	return 1
}

# Wait for a window with a given title to appear.
wait_for_win() {
	_title="$1"
	_i=0
	while [ "$_i" -lt "$((TIMEOUT * 10))" ]; do
		_wid=$(xdotool search --name "$_title" 2>/dev/null | head -1)
		if [ -n "$_wid" ]; then
			echo "$_wid"
			return 0
		fi
		sleep 0.1
		_i=$((_i + 1))
	done
	return 1
}

# Get window geometry as "X Y W H" from xdotool.
win_geometry() {
	eval "$(xdotool getwindowgeometry --shell "$1" 2>/dev/null)"
	echo "$X $Y $WIDTH $HEIGHT"
}

# Get the focused window ID.
get_focused() {
	xdotool getactivewindow 2>/dev/null
}

# --- Preflight ---

unset LD_PRELOAD

if [ ! -x "$SWM" ]; then
	echo "ERROR: $SWM not found or not executable"
	echo "Build first: make swm-x11"
	exit 1
fi

for cmd in Xvfb xdotool xterm xdpyinfo; do
	command -v "$cmd" >/dev/null 2>&1 || skip "$cmd not available"
done

# --- Start Xvfb ---

# -displayfd: Xvfb picks a free display; never assume :N is ours.
_dispfile=$(mktemp /tmp/swm-x11-int.XXXXXX)
Xvfb -displayfd 3 -screen 0 "${SCREEN_W}x${SCREEN_H}x${DEPTH}" \
    -ac -nolisten tcp 3>"$_dispfile" 2>/dev/null &
XVFB_PID=$!

_i=0
DISPLAY_NUM=
while [ $_i -lt 50 ]; do
	DISPLAY_NUM=$(head -1 "$_dispfile" 2>/dev/null || true)
	[ -n "$DISPLAY_NUM" ] && break
	sleep 0.1
	_i=$((_i + 1))
done
rm -f "$_dispfile"
if [ -z "$DISPLAY_NUM" ]; then
	echo "ERROR: Xvfb failed to start"
	exit 1
fi

echo "=== Xvfb on :${DISPLAY_NUM} ==="
export DISPLAY=":${DISPLAY_NUM}"

# Wait for X server to be ready.
if ! wait_for xdpyinfo -display ":${DISPLAY_NUM}"; then
	echo "ERROR: Xvfb failed to start"
	exit 1
fi

echo "Xvfb running (PID $XVFB_PID)"

# --- Start swm-x11 ---

echo "=== Starting swm-x11 ==="

# Write a minimal config.
TMPCONF=$(mktemp)
cat > "$TMPCONF" << 'EOF'
workspace_limit = 4
bar_enabled = 0
border_width = 1
bind[focus_next] = Mod4+j
bind[focus_prev] = Mod4+k
bind[swap_main] = Mod4+Return
bind[ws_1] = Mod4+1
bind[ws_2] = Mod4+2
bind[ws_3] = Mod4+3
bind[ws_4] = Mod4+4
bind[mvws_1] = Mod4+Shift+1
bind[mvws_2] = Mod4+Shift+2
bind[wind_del] = Mod4+Shift+c
bind[float_toggle] = Mod4+space
bind[cycle_layout] = Mod4+Tab
bind[quit] = Mod4+Shift+q
EOF

"$SWM" -c "$TMPCONF" 2>/dev/null &
SWM_PID=$!

sleep 1

if ! kill -0 "$SWM_PID" 2>/dev/null; then
	echo "ERROR: swm-x11 failed to start"
	exit 1
fi

echo "swm-x11 running (PID $SWM_PID)"

# =====================================================================
# TEST SUITE
# =====================================================================

echo ""
echo "Window management:"

# --- Test: WM started and claimed the root ---

if kill -0 "$SWM_PID" 2>/dev/null; then
	pass "wm_is_running"
else
	fail "wm_is_running" "swm-x11 is not running"
fi

# --- Test: First window gets mapped ---

xterm -title "test1" -e "sleep 300" &
CLIENT_PIDS="$CLIENT_PIDS $!"

WIN1=$(wait_for_win "test1" || true)
if [ -n "$WIN1" ]; then
	pass "first_window_mapped"
else
	fail "first_window_mapped" "xterm test1 not found"
fi

# --- Test: First window is tiled to fill the screen ---

if [ -n "$WIN1" ]; then
	GEO=$(win_geometry "$WIN1")
	W=$(echo "$GEO" | awk '{print $3}')
	H=$(echo "$GEO" | awk '{print $4}')
	# Single window should be close to full screen (minus borders).
	if [ "$W" -gt 1000 ] && [ "$H" -gt 800 ]; then
		pass "single_window_fullscreen"
	else
		fail "single_window_fullscreen" "got ${W}x${H}, expected >1000x800"
	fi
else
	fail "single_window_fullscreen" "no window to check"
fi

# --- Test: Second window causes vertical split ---

xterm -title "test2" -e "sleep 300" &
CLIENT_PIDS="$CLIENT_PIDS $!"

WIN2=$(wait_for_win "test2" || true)
if [ -n "$WIN2" ]; then
	pass "second_window_mapped"
else
	fail "second_window_mapped" "xterm test2 not found"
fi

# Two windows: vertical split means each should be roughly half width.
if [ -n "$WIN1" ] && [ -n "$WIN2" ]; then
	GEO1=$(win_geometry "$WIN1")
	GEO2=$(win_geometry "$WIN2")
	W1=$(echo "$GEO1" | awk '{print $3}')
	W2=$(echo "$GEO2" | awk '{print $3}')
	if [ "$W1" -lt 800 ] && [ "$W2" -lt 800 ] && \
	   [ "$W1" -gt 400 ] && [ "$W2" -gt 400 ]; then
		pass "vertical_split_two_windows"
	else
		fail "vertical_split_two_windows" \
		    "w1=${W1} w2=${W2}, expected ~640 each"
	fi
else
	fail "vertical_split_two_windows" "missing windows"
fi

# --- Test: Third window stacks in the right column ---

xterm -title "test3" -e "sleep 300" &
CLIENT_PIDS="$CLIENT_PIDS $!"

WIN3=$(wait_for_win "test3" || true)
if [ -n "$WIN3" ]; then
	pass "third_window_mapped"
else
	fail "third_window_mapped" "xterm test3 not found"
fi

# Three windows: stack windows should be roughly half height each.
if [ -n "$WIN2" ] && [ -n "$WIN3" ]; then
	GEO2=$(win_geometry "$WIN2")
	GEO3=$(win_geometry "$WIN3")
	H2=$(echo "$GEO2" | awk '{print $4}')
	H3=$(echo "$GEO3" | awk '{print $4}')
	if [ "$H2" -lt 700 ] && [ "$H3" -lt 700 ]; then
		pass "three_window_stack_layout"
	else
		fail "three_window_stack_layout" \
		    "h2=${H2} h3=${H3}, expected <700 each"
	fi
else
	fail "three_window_stack_layout" "missing windows"
fi

# --- Test: Focus cycling ---

echo ""
echo "Focus:"

BEFORE_J=$(get_focused)
xdotool key super+j
sleep 0.3
AFTER_J=$(get_focused)

# Three windows are stacked: Mod4+j must land on a different one.
if [ -n "$AFTER_J" ] && [ "$BEFORE_J" != "$AFTER_J" ]; then
	pass "focus_next_changes_focus"
else
	fail "focus_next_changes_focus" \
	    "focus before='$BEFORE_J' after='$AFTER_J'"
fi

xdotool key super+k
sleep 0.3
AFTER_K=$(get_focused)

if [ -n "$AFTER_K" ]; then
	pass "focus_prev_no_crash"
else
	fail "focus_prev_no_crash" "no focus after Mod4+k"
fi

# --- Test: Swap main ---

xdotool key super+Return
sleep 0.3

if kill -0 "$SWM_PID" 2>/dev/null; then
	pass "swap_main_no_crash"
else
	fail "swap_main_no_crash" "WM crashed during swap_main"
fi

# --- Test: Workspace switching ---

echo ""
echo "Workspaces:"

xdotool key super+2
sleep 0.5

# On workspace 2, test windows should be hidden.
VIS_COUNT=$(xdotool search --onlyvisible --name "test" 2>/dev/null | wc -l)
if [ "$VIS_COUNT" -eq 0 ]; then
	pass "ws_switch_hides_windows"
else
	fail "ws_switch_hides_windows" \
	    "expected 0 visible test windows, got ${VIS_COUNT}"
fi

# Switch back to workspace 1.
xdotool key super+1
sleep 0.5

VIS_COUNT=$(xdotool search --onlyvisible --name "test" 2>/dev/null | wc -l)
if [ "$VIS_COUNT" -ge 2 ]; then
	pass "ws_switch_back_shows_windows"
else
	fail "ws_switch_back_shows_windows" \
	    "expected >=2 visible test windows, got ${VIS_COUNT}"
fi

# --- Test: Move window to workspace ---

# Focus test3 first.
if [ -n "$WIN3" ]; then
	xdotool windowactivate "$WIN3" 2>/dev/null || true
	sleep 0.2
fi

xdotool key super+shift+2
sleep 0.5

# One window should have moved to ws2.
VIS_AFTER_MV=$(xdotool search --onlyvisible --name "test" 2>/dev/null | wc -l)
if [ "$VIS_AFTER_MV" -lt "$VIS_COUNT" ]; then
	pass "mvws_reduces_visible"
else
	fail "mvws_reduces_visible" \
	    "expected fewer visible, was ${VIS_COUNT}, now ${VIS_AFTER_MV}"
fi

# Switch to ws2 and verify the moved window is there.
xdotool key super+2
sleep 0.5

VIS_WS2=$(xdotool search --onlyvisible --name "test" 2>/dev/null | wc -l)
if [ "$VIS_WS2" -ge 1 ]; then
	pass "mvws_window_on_target"
else
	fail "mvws_window_on_target" \
	    "expected >=1 visible on ws2, got ${VIS_WS2}"
fi

# Switch back to ws1.
xdotool key super+1
sleep 0.3

# --- Test: Window close ---

echo ""
echo "Lifecycle:"

xterm -title "closeme" -e "sleep 300" &
CLOSE_PID=$!
CLIENT_PIDS="$CLIENT_PIDS $CLOSE_PID"

WIN_CLOSE=$(wait_for_win "closeme" || true)
if [ -n "$WIN_CLOSE" ]; then
	xdotool windowactivate "$WIN_CLOSE" 2>/dev/null || true
	sleep 0.3
	xdotool key super+shift+c
	sleep 0.5

	# Verify it's gone.
	WIN_AFTER=$(xdotool search --name "closeme" 2>/dev/null | head -1)
	if [ -z "$WIN_AFTER" ]; then
		pass "window_close_via_keybind"
	else
		fail "window_close_via_keybind" "window still exists"
	fi
else
	fail "window_close_via_keybind" "closeme window never appeared"
fi

# --- Test: Float toggle ---

echo ""
echo "Floating:"

xdotool key super+1
sleep 0.2

if [ -n "$WIN1" ]; then
	xdotool windowactivate "$WIN1" 2>/dev/null || true
	sleep 0.2

	GEO_BEFORE=$(win_geometry "$WIN1")

	xdotool key super+space
	sleep 0.3

	GEO_AFTER=$(win_geometry "$WIN1")

	# Floating restores the window's own geometry; the tiled one
	# is not it.
	if [ "$GEO_BEFORE" != "$GEO_AFTER" ]; then
		pass "float_toggle_changes_geometry"
	else
		fail "float_toggle_changes_geometry" \
		    "geometry unchanged: $GEO_AFTER"
	fi

	# Toggle back to tiled.
	xdotool key super+space
	sleep 0.3

	if kill -0 "$SWM_PID" 2>/dev/null; then
		pass "float_untoggle_no_crash"
	else
		fail "float_untoggle_no_crash" "WM crashed"
	fi
else
	fail "float_toggle_changes_geometry" "no WIN1"
	fail "float_untoggle_no_crash" "no WIN1"
fi

# --- Test: Layout cycling ---

echo ""
echo "Layouts:"

xdotool key super+Tab
sleep 0.3

if kill -0 "$SWM_PID" 2>/dev/null; then
	pass "cycle_layout_no_crash"
else
	fail "cycle_layout_no_crash" "WM crashed during layout cycle"
fi

xdotool key super+Tab
sleep 0.3

if kill -0 "$SWM_PID" 2>/dev/null; then
	pass "cycle_layout_twice_no_crash"
else
	fail "cycle_layout_twice_no_crash" "WM crashed on second cycle"
fi

# --- Test: Rapid window open/close stress ---

echo ""
echo "Stress:"

for i in 1 2 3 4 5; do
	xterm -title "stress${i}" -e "sleep 0.2" &
	CLIENT_PIDS="$CLIENT_PIDS $!"
done

sleep 2

if kill -0 "$SWM_PID" 2>/dev/null; then
	pass "rapid_open_close_stress"
else
	fail "rapid_open_close_stress" "WM crashed during stress test"
fi

# --- Test: WM still alive at the end ---

echo ""
echo "Final:"

if kill -0 "$SWM_PID" 2>/dev/null; then
	pass "wm_survived_all_tests"
else
	fail "wm_survived_all_tests" "WM crashed at some point"
fi

# --- Summary ---

tally_done
