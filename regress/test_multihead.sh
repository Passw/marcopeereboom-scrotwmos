#!/bin/sh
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
# Not covered yet: moving a window from one monitor to the other.
# That needs a client rendering on a named output, which this suite
# cannot yet drive.
#
# usage: sh test_multihead.sh <swm-wl>

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"

. "$ROOT/regress/tally.sh"
PLAN=4

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/multihead.XXXXXX")
WM_PID=""
cleanup() {
	if [ -n "$WM_PID" ]; then
		kill "$WM_PID" 2> /dev/null || true
		wait "$WM_PID" 2> /dev/null || true
	fi
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

cat > "$WORK/swm.conf" <<EOF
bar_enabled		= 0
modkey			= Mod4
wayland_output_width	= 800
wayland_output_height	= 600
EOF

# <outputs>: start with that many, wait for the display, end it, and
# answer with the exit status.  A compositor that crashed on the way
# out says 139 here, which is the whole point.
run_with() {
	WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	    WLR_HEADLESS_OUTPUTS="$1" XDG_RUNTIME_DIR="$WORK" \
	    "$SWM_WL" -f "$WORK/swm.conf" > "$WORK/wm$1.log" 2>&1 &
	WM_PID=$!
	_i=0
	while [ $_i -lt 100 ]; do
		grep -q 'Running on Wayland display' "$WORK/wm$1.log" \
		    2> /dev/null && break
		sleep 0.1
		_i=$((_i + 1))
	done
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
if [ "$(grep -c 'output HEADLESS-[0-9]*: mode' "$WORK/wm2.log")" -eq 2 ]; then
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

# Each output is given a region, and each region a workspace of its
# own: with two monitors the second must not be showing the first's.
if [ "$(grep -c 'output HEADLESS-[0-9]*: .* phys ' "$WORK/wm2.log")" -eq 2 ]; then
	pass "each monitor is configured as a region of its own"
else
	grep -i 'output HEADLESS' "$WORK/wm2.log" | sed 's/^/    /'
	fail "the second monitor was never configured"
fi

tally_done
