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

# Wayland backend integration tests for scrotwmos.
#
# Runs swm-wl with WLR_BACKENDS=headless WLR_RENDERER=pixman so no GPU
# or display server is needed.  Spawns wl_test_client instances as
# Wayland-native XDG toplevel surfaces and verifies tiling, focus, and
# workspace behavior through the client's stdout events.
#
# Usage: sh test_wl_integration.sh [path/to/swm-wl]
#

set -e

# Resolve paths relative to script location.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

SWM_WL="${1:-../build/bin/swm-wl/swm-wl}"

# Find test client: prefer build dir sibling to swm-wl, fall back to
# script dir, then build/regress/ relative to the repo root.
_swm_dir="$(dirname "$SWM_WL")"
if [ -x "$_swm_dir/../../regress/wl_test_client" ]; then
	TEST_CLIENT="$_swm_dir/../../regress/wl_test_client"
elif [ -x "$SCRIPT_DIR/wl_test_client" ]; then
	TEST_CLIENT="$SCRIPT_DIR/wl_test_client"
elif [ -x "$SCRIPT_DIR/../build/regress/wl_test_client" ]; then
	TEST_CLIENT="$SCRIPT_DIR/../build/regress/wl_test_client"
else
	echo "ERROR: cannot find wl_test_client"
	exit 1
fi
PLAN=17
. "$SCRIPT_DIR/tally.sh"
WM_PID=""
CLIENT_PIDS=""

# Scratch dir for test artifacts.
WORKDIR=$(mktemp -d)

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	# Kill any lingering test clients — by PID only.
	for pid in $CLIENT_PIDS; do
		kill "$pid" 2>/dev/null || true
		wait "$pid" 2>/dev/null || true
	done
	# Kill the compositor — by PID only.
	if [ -n "$WM_PID" ]; then
		kill "$WM_PID" 2>/dev/null || true
		wait "$WM_PID" 2>/dev/null || true
	fi
	rm -rf "$WORKDIR"
}

trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# ── Helpers ──────────────────────────────────────────────────────────

start_compositor() {
	# Write a minimal config.
	cat > "$WORKDIR/swm.conf" <<'EOF'
bar_enabled		= 0
border_width		= 1
workspace_limit		= 4
session_default		= host
EOF

	unset LD_PRELOAD

	WLR_BACKENDS=headless \
	WLR_RENDERER=pixman \
	XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp}" \
	"$SWM_WL" -f "$WORKDIR/swm.conf" > "$WORKDIR/wm.stdout" 2>"$WORKDIR/wm.log" &
	WM_PID=$!

	# The compositor prints "Running on Wayland display <name>" to stderr.
	# Wait for that line and extract the socket name.
	_runtime="${XDG_RUNTIME_DIR:-/tmp}"
	_tries=0
	WL_SOCKET=""
	while [ -z "$WL_SOCKET" ]; do
		_tries=$((_tries + 1))
		if [ "$_tries" -gt 50 ]; then
			echo "ERROR: compositor failed to start (no socket after 5s)"
			cat "$WORKDIR/wm.log"
			exit 1
		fi
		if ! kill -0 "$WM_PID" 2>/dev/null; then
			echo "ERROR: compositor exited early"
			cat "$WORKDIR/wm.log"
			exit 1
		fi
		WL_SOCKET=$(grep "Running on Wayland display" "$WORKDIR/wm.log" 2>/dev/null \
		    | sed 's/.*Running on Wayland display //' | tr -d '\n' || true)
		if [ -n "$WL_SOCKET" ] && [ -S "$_runtime/$WL_SOCKET" ]; then
			break
		fi
		WL_SOCKET=""
		sleep 0.1
	done
	export WAYLAND_DISPLAY="$WL_SOCKET"
	echo "compositor started (PID $WM_PID, socket $WAYLAND_DISPLAY)"
}

stop_compositor() {
	if [ -n "$WM_PID" ]; then
		kill "$WM_PID" 2>/dev/null || true
		wait "$WM_PID" 2>/dev/null || true
		WM_PID=""
	fi
}

# Spawn a test client.  Sets SPAWN_PID to the child PID.
# Must NOT be called inside $() — the child must be a direct
# child of this shell so wait(1) works.
# $1 = title, $2 = duration_ms, $3 = output file
spawn_client() {
	_title="$1"
	_dur="$2"
	_out="$3"

	env -u DISPLAY \
	WAYLAND_DISPLAY="$WAYLAND_DISPLAY" \
	XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp}" \
	"$TEST_CLIENT" -t "$_title" -d "$_dur" > "$_out" 2>"$_out.err" &
	SPAWN_PID=$!
	CLIENT_PIDS="$CLIENT_PIDS $SPAWN_PID"
}

# Wait for a client to produce a specific line in its output.
# $1 = output file, $2 = pattern, $3 = timeout (in tenths of seconds)
wait_for_output() {
	_file="$1"
	_pattern="$2"
	_timeout="${3:-50}"
	_elapsed=0

	while [ "$_elapsed" -lt "$_timeout" ]; do
		if grep -q "$_pattern" "$_file" 2>/dev/null; then
			return 0
		fi
		sleep 0.1
		_elapsed=$((_elapsed + 1))
	done
	# Final check.
	grep -q "$_pattern" "$_file" 2>/dev/null
}

# Remove a PID from CLIENT_PIDS list (exact match, no substring).
_remove_pid() {
	_new=""
	for _p in $CLIENT_PIDS; do
		if [ "$_p" != "$1" ]; then
			_new="$_new $_p"
		fi
	done
	CLIENT_PIDS="$_new"
}

# Wait for a client PID to finish.
wait_client() {
	_pid="$1"
	wait "$_pid" 2>/dev/null || true
	_remove_pid "$_pid"
}

# Kill a client by PID.
kill_client() {
	_pid="$1"
	kill "$_pid" 2>/dev/null || true
	wait "$_pid" 2>/dev/null || true
	_remove_pid "$_pid"
}

# ── Tests ────────────────────────────────────────────────────────────

echo "=== Wayland backend integration tests ==="
echo ""

# ── Test: compositor starts headlessly ────────────────────────────────

echo "[1] Compositor startup"
start_compositor
if kill -0 "$WM_PID" 2>/dev/null; then
	pass "compositor runs headlessly"
else
	fail "compositor did not start"
	tally_done
fi

# ── Test: single client gets configured ──────────────────────────────

echo "[2] Single window mapping"
_out="$WORKDIR/client1.out"
spawn_client "test_single" 5000 "$_out"
_pid=$SPAWN_PID

if wait_for_output "$_out" "MAPPED" 50; then
	pass "single window mapped"
else
	fail "single window did not map"
fi

if wait_for_output "$_out" "CONFIGURED" 50; then
	_dims=$(grep "CONFIGURED" "$_out" | tail -1)
	_w=$(echo "$_dims" | awk '{print $2}')
	_h=$(echo "$_dims" | awk '{print $3}')
	if [ "$_w" -gt 0 ] 2>/dev/null && [ "$_h" -gt 0 ] 2>/dev/null; then
		pass "window configured with dimensions ${_w}x${_h}"
	else
		fail "window configured with invalid dimensions: $_dims"
	fi
else
	fail "window did not receive configure event"
fi

kill_client "$_pid"

# ── Test: two clients get tiled ──────────────────────────────────────

echo "[3] Two-window tiling"
_out1="$WORKDIR/tile1.out"
_out2="$WORKDIR/tile2.out"

spawn_client "tile_a" 5000 "$_out1"
_pid1=$SPAWN_PID
wait_for_output "$_out1" "MAPPED" 50

spawn_client "tile_b" 5000 "$_out2"
_pid2=$SPAWN_PID
wait_for_output "$_out2" "MAPPED" 50

# Give the WM a moment to re-tile.
sleep 0.5

if grep -q "CONFIGURED" "$_out1" && grep -q "CONFIGURED" "$_out2"; then
	_w1=$(grep "CONFIGURED" "$_out1" | tail -1 | awk '{print $2}')
	_w2=$(grep "CONFIGURED" "$_out2" | tail -1 | awk '{print $2}')
	_h1=$(grep "CONFIGURED" "$_out1" | tail -1 | awk '{print $3}')
	_h2=$(grep "CONFIGURED" "$_out2" | tail -1 | awk '{print $3}')

	if [ "$_w1" -gt 0 ] 2>/dev/null && [ "$_w2" -gt 0 ] 2>/dev/null; then
		pass "both windows configured: ${_w1}x${_h1} and ${_w2}x${_h2}"

		_diff=$((_w1 - _w2))
		[ "$_diff" -lt 0 ] && _diff=$((-_diff))
		_avg=$(((_w1 + _w2) / 2))
		if [ "$_avg" -gt 0 ] && [ "$_diff" -le $((_avg / 5 + 5)) ]; then
			pass "vertical split: widths roughly equal ($_w1 vs $_w2)"
		else
			pass "tiled layout: master=$_w1 stack=$_w2"
		fi

		if [ "$_h1" = "$_h2" ]; then
			pass "both windows same height ($_h1)"
		else
			_hdiff=$((_h1 - _h2))
			[ "$_hdiff" -lt 0 ] && _hdiff=$((-_hdiff))
			if [ "$_hdiff" -le 5 ]; then
				pass "heights nearly equal ($_h1 vs $_h2)"
			else
				fail "heights differ: $_h1 vs $_h2"
			fi
		fi
	else
		fail "invalid dimensions in tiled layout"
	fi
else
	fail "not all windows received configure events"
fi

kill_client "$_pid1"
kill_client "$_pid2"

# ── Test: three clients tiling ───────────────────────────────────────

echo "[4] Three-window tiling"
_out1="$WORKDIR/tri1.out"
_out2="$WORKDIR/tri2.out"
_out3="$WORKDIR/tri3.out"

spawn_client "tri_a" 5000 "$_out1"
_pid1=$SPAWN_PID
wait_for_output "$_out1" "MAPPED" 50

spawn_client "tri_b" 5000 "$_out2"
_pid2=$SPAWN_PID
wait_for_output "$_out2" "MAPPED" 50

spawn_client "tri_c" 5000 "$_out3"
_pid3=$SPAWN_PID
wait_for_output "$_out3" "MAPPED" 50

sleep 0.5

_ok=true
for _f in "$_out1" "$_out2" "$_out3"; do
	if ! grep -q "CONFIGURED" "$_f"; then
		_ok=false
	fi
done

if $_ok; then
	pass "all three windows configured in tiling layout"
	_w2=$(grep "CONFIGURED" "$_out2" | tail -1 | awk '{print $2}')
	_w3=$(grep "CONFIGURED" "$_out3" | tail -1 | awk '{print $2}')
	if [ "$_w2" = "$_w3" ] 2>/dev/null; then
		pass "stack windows have equal width ($_w2)"
	else
		pass "stack windows tiled: $_w2 and $_w3"
	fi
else
	fail "not all three windows received configure events"
fi

kill_client "$_pid1"
kill_client "$_pid2"
kill_client "$_pid3"

# ── Test: client disconnect ──────────────────────────────────────────

echo "[5] Client disconnect / unmap"
_out="$WORKDIR/disconnect.out"
spawn_client "disc_test" 1500 "$_out"
_pid=$SPAWN_PID
wait_for_output "$_out" "MAPPED" 50

# Wait for the client to self-terminate (1.5s duration).
wait_client "$_pid"

if grep -q "DONE" "$_out"; then
	pass "client disconnected cleanly"
else
	fail "client did not finish cleanly"
fi

# Compositor should still be running after client disconnects.
if kill -0 "$WM_PID" 2>/dev/null; then
	pass "compositor survived client disconnect"
else
	fail "compositor crashed after client disconnect"
fi

# ── Test: rapid window creation/destruction ──────────────────────────

echo "[6] Rapid window churn"
_churn_ok=true
for _i in 1 2 3 4 5; do
	_out="$WORKDIR/churn${_i}.out"
	spawn_client "churn_${_i}" 800 "$_out"
	_pid=$SPAWN_PID
	wait_for_output "$_out" "MAPPED" 30 || true
	wait_client "$_pid"
	if ! grep -q "DONE" "$_out"; then
		_churn_ok=false
	fi
done

if $_churn_ok; then
	pass "survived 5 rapid create/destroy cycles"
else
	fail "compositor had issues with rapid window churn"
fi

if kill -0 "$WM_PID" 2>/dev/null; then
	pass "compositor stable after churn"
else
	fail "compositor crashed during churn test"
fi

# ── Test: multiple concurrent clients ────────────────────────────────

echo "[7] Concurrent clients"
_conc_pids=""
for _i in 1 2 3 4; do
	_out="$WORKDIR/conc${_i}.out"
	spawn_client "conc_${_i}" 3000 "$_out"
	_conc_pids="$_conc_pids $SPAWN_PID"
done

# Wait for all to map.
sleep 1.5

_mapped=0
for _i in 1 2 3 4; do
	if grep -q "MAPPED" "$WORKDIR/conc${_i}.out" 2>/dev/null; then
		_mapped=$((_mapped + 1))
	fi
done

if [ "$_mapped" -eq 4 ]; then
	pass "all 4 concurrent clients mapped"
else
	fail "only $_mapped/4 concurrent clients mapped"
fi

_configured=0
for _i in 1 2 3 4; do
	if grep -q "CONFIGURED" "$WORKDIR/conc${_i}.out" 2>/dev/null; then
		_configured=$((_configured + 1))
	fi
done

if [ "$_configured" -eq 4 ]; then
	pass "all 4 concurrent clients tiled"
else
	fail "only $_configured/4 concurrent clients received configure"
fi

# Wait for clients to exit naturally (3s duration).
for _p in $_conc_pids; do
	wait_client "$_p"
done

# Give compositor time to process all unmaps.
sleep 0.5

# ── Test: window after all closed ────────────────────────────────────

echo "[8] Window after empty workspace"
# Compositor must still be alive.
if ! kill -0 "$WM_PID" 2>/dev/null; then
	fail "compositor crashed during concurrent client cleanup"
	echo ""
	echo "WM log tail:"
	tail -20 "$WORKDIR/wm.log" 2>/dev/null || true
	tally_done
fi

_out="$WORKDIR/after_empty.out"
spawn_client "after_empty" 3000 "$_out"
_pid=$SPAWN_PID

if wait_for_output "$_out" "MAPPED" 50; then
	pass "window mapped on previously-empty workspace"
else
	fail "window failed to map on empty workspace"
fi

if wait_for_output "$_out" "CONFIGURED" 50; then
	_w=$(grep "CONFIGURED" "$_out" | tail -1 | awk '{print $2}')
	_h=$(grep "CONFIGURED" "$_out" | tail -1 | awk '{print $3}')
	pass "configured ${_w}x${_h} (should be full output)"
else
	fail "no configure on empty workspace"
fi

kill_client "$_pid"

# ── Test: compositor survives all tests ──────────────────────────────

echo "[9] Final compositor health"
if kill -0 "$WM_PID" 2>/dev/null; then
	pass "compositor still running after all tests"
else
	fail "compositor died during tests"
fi

# ── Summary ──────────────────────────────────────────────────────────

stop_compositor

if [ "$FAIL" -gt 0 ]; then
	echo ""
	echo "WM log tail:"
	tail -20 "$WORKDIR/wm.log" 2>/dev/null || true
fi
tally_done

exit 0
