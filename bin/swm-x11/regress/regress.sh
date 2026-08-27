#!/bin/sh
#
# Regression test: compare swm-x11 window geometry to stock spectrwm.
#
# Usage: ./regress.sh [spectrwm-binary] [swm-x11-binary]
#
# Starts each WM on Xvfb, opens N xterms, records geometry, diffs.
# Exit 0 = layouts match.  Exit 1 = mismatch.  Exit 2 = setup error.

set -e

SPECTRWM="${1:-spectrwm}"
SWM_X11="${2:-../../../build/bin/swm-x11/swm-x11}"
NWINS=4
DISPLAY_NUM=99
SCREEN="1280x1024x24"
WORKDIR="${TMPDIR:-/tmp}/swm-regress.$$"
CONFFILE="$(cd "$(dirname "$0")" && pwd)/regression.conf"

# spectrwm sets LD_PRELOAD=libswmhack.so globally; that intercepts
# XOpenDisplay/xcb_connect and breaks Xvfb client connections.
unset LD_PRELOAD

xvfb_pid=
wm_pid=
xterm_pids=

die() { echo "FAIL: $*" >&2; cleanup; exit 2; }
cleanup() {
	# Kill only the xterm PIDs we spawned.
	for _p in $xterm_pids; do
		kill "$_p" 2>/dev/null
		wait "$_p" 2>/dev/null || true
	done
	xterm_pids=
	[ -n "$wm_pid" ] && kill "$wm_pid" 2>/dev/null
	wait "$wm_pid" 2>/dev/null || true
	wm_pid=
	[ -n "$xvfb_pid" ] && kill "$xvfb_pid" 2>/dev/null
	wait "$xvfb_pid" 2>/dev/null || true
	xvfb_pid=
	rm -f "/tmp/.X${DISPLAY_NUM}-lock" \
		"/tmp/.X11-unix/X${DISPLAY_NUM}" 2>/dev/null
	rm -rf "$WORKDIR"
}
trap cleanup EXIT INT TERM

mkdir -p "$WORKDIR"

# ---- helpers ----

start_xvfb() {
	rm -f "/tmp/.X${DISPLAY_NUM}-lock" \
		"/tmp/.X11-unix/X${DISPLAY_NUM}" 2>/dev/null

	Xvfb ":${DISPLAY_NUM}" -screen 0 "${SCREEN}" -ac +extension RANDR \
		>/dev/null 2>&1 &
	xvfb_pid=$!

	n=0
	while ! DISPLAY=":${DISPLAY_NUM}" xdpyinfo >/dev/null 2>&1; do
		n=$((n + 1))
		[ "$n" -gt 50 ] && die "Xvfb did not start"
		sleep 0.1
	done
}

stop_xvfb() {
	[ -n "$xvfb_pid" ] && kill "$xvfb_pid" 2>/dev/null
	wait "$xvfb_pid" 2>/dev/null || true
	xvfb_pid=
	rm -f "/tmp/.X${DISPLAY_NUM}-lock" \
		"/tmp/.X11-unix/X${DISPLAY_NUM}" 2>/dev/null
}

start_wm() {
	_wm="$1"
	DISPLAY=":${DISPLAY_NUM}" "$_wm" -c "$CONFFILE" >/dev/null 2>&1 &
	wm_pid=$!
	sleep 2
	kill -0 "$wm_pid" 2>/dev/null || die "$_wm exited early"
}

stop_wm() {
	# Kill only the xterm PIDs we spawned.
	for _p in $xterm_pids; do
		kill "$_p" 2>/dev/null
		wait "$_p" 2>/dev/null || true
	done
	xterm_pids=
	sleep 0.5
	[ -n "$wm_pid" ] && kill "$wm_pid" 2>/dev/null
	wait "$wm_pid" 2>/dev/null || true
	wm_pid=
}

open_windows() {
	xterm_pids=
	i=0
	while [ "$i" -lt "$NWINS" ]; do
		DISPLAY=":${DISPLAY_NUM}" xterm -hold -e "sleep 600" \
			>/dev/null 2>&1 &
		xterm_pids="$xterm_pids $!"
		i=$((i + 1))
	done
	sleep 3
}

record_geometry() {
	_out="$1"
	# Parse window tree: find xterm client windows inside frames.
	# Format: WxH+X+Y from xwininfo -root -tree for XTerm class windows.
	DISPLAY=":${DISPLAY_NUM}" xwininfo -root -tree 2>/dev/null \
		| grep '"xterm" "XTerm"' \
		| sed 's/.*) *//' \
		| sed 's/ .*//' \
		| sort > "$_out"
}

# ---- main ----

echo "=== spectrwm/swm-x11 geometry regression test ==="
echo "Screen:    $SCREEN"
echo "Windows:   $NWINS"
echo ""

# --- Test with stock spectrwm ---
echo "--- Phase 1: stock spectrwm ---"
start_xvfb
start_wm "$SPECTRWM"
open_windows
record_geometry "$WORKDIR/spectrwm.geom"
n_spec=$(wc -l < "$WORKDIR/spectrwm.geom")
echo "  Recorded $n_spec window geometries:"
cat "$WORKDIR/spectrwm.geom" | while read -r line; do echo "    $line"; done
stop_wm
stop_xvfb

[ "$n_spec" -eq 0 ] && die "spectrwm: no windows recorded"

# --- Test with swm-x11 ---
echo "--- Phase 2: swm-x11 ---"
start_xvfb
start_wm "$SWM_X11"
open_windows
record_geometry "$WORKDIR/swm-x11.geom"
n_swm=$(wc -l < "$WORKDIR/swm-x11.geom")
echo "  Recorded $n_swm window geometries:"
cat "$WORKDIR/swm-x11.geom" | while read -r line; do echo "    $line"; done
stop_wm
stop_xvfb

[ "$n_swm" -eq 0 ] && die "swm-x11: no windows recorded"

# --- Compare ---
echo ""
echo "--- Comparing geometry ---"
if diff -u "$WORKDIR/spectrwm.geom" "$WORKDIR/swm-x11.geom" \
	> "$WORKDIR/diff.out" 2>&1; then
	echo "PASS: $n_spec window geometries match exactly"
	exit 0
else
	echo "FAIL: geometry mismatch"
	echo ""
	echo "diff:"
	cat "$WORKDIR/diff.out"
	exit 1
fi
