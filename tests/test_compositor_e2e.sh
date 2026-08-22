#!/bin/sh
#
# End-to-end test: compositor ← bus ← scrotwmd ← wayland ← test client
#
# Exercises the FULL path: swm-wl launches scrotwmd as a bus session
# (driver-none), wl_test_client connects to scrotwmd's wayland, and
# the compositor receives the surface through the bus.
#
# Headless — no GPU, no display server required.
#
# Usage: sh test_compositor_e2e.sh <path/to/swm-wl> <path/to/scrotwmd>
#                                  <path/to/wl_test_client>
#

set -e

SWM_WL="${1:?usage: $0 <swm-wl> <scrotwmd> <wl_test_client>}"
SCROTWMD="${2:?usage: $0 <swm-wl> <scrotwmd> <wl_test_client>}"
TEST_CLIENT="${3:?usage: $0 <swm-wl> <scrotwmd> <wl_test_client>}"

PASS=0
FAIL=0
TOTAL=0
WM_PID=""
CLIENT_PID=""
GVIM_PID=""

# Scratch dir for test artifacts.
WORKDIR=$(mktemp -d)

cleanup() {
	if [ -n "$GVIM_PID" ]; then
		kill "$GVIM_PID" 2>/dev/null || true
		wait "$GVIM_PID" 2>/dev/null || true
	fi
	if [ -n "$CLIENT_PID" ]; then
		kill "$CLIENT_PID" 2>/dev/null || true
		wait "$CLIENT_PID" 2>/dev/null || true
	fi
	if [ -n "$WM_PID" ]; then
		kill "$WM_PID" 2>/dev/null || true
		wait "$WM_PID" 2>/dev/null || true
	fi
	rm -rf "$WORKDIR"
}
trap cleanup EXIT INT TERM

pass() {
	PASS=$((PASS + 1))
	TOTAL=$((TOTAL + 1))
	printf "  PASS: %s\n" "$1"
}

fail() {
	FAIL=$((FAIL + 1))
	TOTAL=$((TOTAL + 1))
	printf "  FAIL: %s\n" "$1"
	printf "  --- compositor log (last 30 lines) ---\n"
	tail -30 "$WORKDIR/wm.log" 2>/dev/null || true
	printf "  --- end log ---\n"
}

# Wait for a pattern in a log file.
# $1 = file, $2 = pattern, $3 = timeout (tenths of seconds)
wait_for_log() {
	_file="$1"
	_pat="$2"
	_max="$3"
	_tries=0
	while [ "$_tries" -lt "$_max" ]; do
		if grep -qE "$_pat" "$_file" 2>/dev/null; then
			return 0
		fi
		_tries=$((_tries + 1))
		sleep 0.1
	done
	return 1
}

# ── Resolve absolute paths (driver-none requires absolute) ──────────

SWM_WL="$(cd "$(dirname "$SWM_WL")" && pwd)/$(basename "$SWM_WL")"
SCROTWMD="$(cd "$(dirname "$SCROTWMD")" && pwd)/$(basename "$SCROTWMD")"
TEST_CLIENT="$(cd "$(dirname "$TEST_CLIENT")" && pwd)/$(basename "$TEST_CLIENT")"

for bin in "$SWM_WL" "$SCROTWMD" "$TEST_CLIENT"; do
	if [ ! -x "$bin" ]; then
		echo "ERROR: $bin not found or not executable"
		exit 1
	fi
done

# wtype(1) injects keystrokes via zwp_virtual_keyboard_v1.
WTYPE="$(command -v wtype 2>/dev/null || true)"

# ── Start compositor with session config ────────────────────────────

# Write config that defines a session using driver-none + scrotwmd.
# Set program[term] to the test client so Mod+Shift+Return spawns
# something predictable inside the session.
#
# 2560x1600 matches the real deployment and forces the paths that
# 1920x1080 never exercises: the compositor sets a custom output mode
# (headless has no mode list) and scrotwmd must GROW its headless
# output beyond its 1920x1080 default to fit tiled surfaces.
cat > "$WORKDIR/swm.conf" <<EOF
bar_enabled		= 0
border_width		= 1
workspace_limit		= 4
wayland_output_width	= 2560
wayland_output_height	= 1600
session_isolation[test]	= none
session_daemon[test]	= $SCROTWMD
program[term]		= $TEST_CLIENT -t keystroke_spawn -d 5000
EOF

unset LD_PRELOAD

echo "=== Compositor E2E Tests ==="
echo ""
echo "compositor: $SWM_WL"
echo "scrotwmd:   $SCROTWMD"
echo "client:     $TEST_CLIENT"
echo ""

# Renderer defaults to pixman (deterministic, no GPU needed).  Override
# with WLR_RENDERER=gles2 to exercise the GPU texture-upload path the
# real DRM deployment uses.
WLR_BACKENDS=headless \
WLR_RENDERER="${WLR_RENDERER:-pixman}" \
XDG_RUNTIME_DIR="$WORKDIR" \
"$SWM_WL" -f "$WORKDIR/swm.conf" > "$WORKDIR/wm.stdout" 2>"$WORKDIR/wm.log" &
WM_PID=$!

# Wait for compositor's wayland socket.
WL_SOCKET=""
_tries=0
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
	if [ -n "$WL_SOCKET" ] && [ -S "$WORKDIR/$WL_SOCKET" ]; then
		break
	fi
	WL_SOCKET=""
	sleep 0.1
done

echo "compositor started (PID $WM_PID, socket $WL_SOCKET)"

# ── Test 1: scrotwmd session launches ───────────────────────────────

echo ""
echo "--- test 1: scrotwmd session launches ---"

# The compositor should launch scrotwmd on startup and log the handshake.
if wait_for_log "$WORKDIR/wm.log" "session test: launched" 80; then
	pass "scrotwmd session launched"
else
	fail "scrotwmd session did not launch (no 'session test: launched' in log)"
	echo "RESULTS: $PASS passed, $FAIL failed out of $TOTAL tests"
	exit 1
fi

# scrotwmd should create its wayland socket.
if wait_for_log "$WORKDIR/wm.log" "wayland socket:" 30; then
	pass "scrotwmd created wayland socket"
else
	fail "scrotwmd did not create wayland socket"
	echo "RESULTS: $PASS passed, $FAIL failed out of $TOTAL tests"
	exit 1
fi

# Find scrotwmd's wayland socket name from its log line.
SWD_SOCKET=$(grep "wayland socket:" "$WORKDIR/wm.log" \
    | sed 's/.*wayland socket: //' | tr -d '\n')
echo "scrotwmd socket: $SWD_SOCKET"

if [ -S "$WORKDIR/$SWD_SOCKET" ]; then
	pass "scrotwmd socket file exists"
else
	fail "scrotwmd socket file not found at $WORKDIR/$SWD_SOCKET"
	echo "RESULTS: $PASS passed, $FAIL failed out of $TOTAL tests"
	exit 1
fi

# ── Test 2: client surface appears in compositor ────────────────────

echo ""
echo "--- test 2: client surface through full pipeline ---"

# Launch test client connected to scrotwmd's wayland.
env -u DISPLAY \
WAYLAND_DISPLAY="$SWD_SOCKET" \
XDG_RUNTIME_DIR="$WORKDIR" \
"$TEST_CLIENT" -t "e2e-test" -d 10000 > "$WORKDIR/client.out" 2>"$WORKDIR/client.err" &
CLIENT_PID=$!

# Wait for the compositor to log that it received the surface via bus.
if wait_for_log "$WORKDIR/wm.log" "session test: surface.*created" 80; then
	pass "compositor received bus surface"
else
	fail "compositor did not receive bus surface"
	echo "client stderr:"
	cat "$WORKDIR/client.err" 2>/dev/null || true
	echo "RESULTS: $PASS passed, $FAIL failed out of $TOTAL tests"
	exit 1
fi

# The client should get a CONFIGURED event back through the full pipeline:
# compositor tiles → (future: resize msg) → scrotwmd configures client
# For now, check that scrotwmd reports the surface mapped.
if wait_for_log "$WORKDIR/wm.log" "surface.*mapped" 30; then
	pass "scrotwmd mapped client surface"
else
	fail "scrotwmd did not map client surface"
fi

# ── Test 3: rendered output has pixels (grim capture) ───────────────
#
# Log-based checks CANNOT catch a black screen: every bus message can
# flow correctly while the frontend renders nothing.  Capture what the
# compositor actually outputs and verify the client's pixels are there.

echo ""
echo "--- test 3: rendered output (pixel capture) ---"

GRIM="$(command -v grim 2>/dev/null || true)"
PPM_REGION="$(dirname "$TEST_CLIENT")/ppm_region"

if [ -z "$GRIM" ] || [ ! -x "$PPM_REGION" ]; then
	echo "  SKIP: grim or ppm_region not available"
else
	# Give the pipeline a frame or two to settle.
	sleep 1
	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$GRIM" -t ppm "$WORKDIR/render1.ppm" 2>>"$WORKDIR/wm.log" || true

	# The tiled client covers the whole 2560x1600 output; check a
	# large central region for content.
	if "$PPM_REGION" "$WORKDIR/render1.ppm" 100 100 2400 1500 \
	    > "$WORKDIR/render1.txt" 2>&1; then
		pass "rendered frame contains client pixels"
	else
		cat "$WORKDIR/render1.txt" 2>/dev/null || true
		fail "rendered frame is black (frontend display path broken)"
	fi
fi

# ── Test 4: split rendering with a real application ─────────────────
#
# gvim into the session next to the test client.  Verifies the
# per-window frame distribution: both tiles must show content after
# the retile, at positions past scrotwmd's 1920x1080 initial output.

echo ""
echo "--- test 4: split rendering with real application (gvim) ---"

GVIM="$(command -v gvim 2>/dev/null || true)"

if [ -z "$GRIM" ] || [ -z "$GVIM" ] || [ ! -x "$PPM_REGION" ]; then
	echo "  SKIP: grim/gvim/ppm_region not available"
else
	env -u DISPLAY \
	WAYLAND_DISPLAY="$SWD_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	GDK_BACKEND=wayland \
	"$GVIM" -f --clean > /dev/null 2>"$WORKDIR/gvim.err" &
	GVIM_PID=$!
	sleep 6

	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$GRIM" -t ppm "$WORKDIR/render2.ppm" 2>>"$WORKDIR/wm.log" || true

	_left=ok
	_right=ok
	"$PPM_REGION" "$WORKDIR/render2.ppm" 100 100 1200 1500 \
	    > "$WORKDIR/render2l.txt" 2>&1 || _left=black
	"$PPM_REGION" "$WORKDIR/render2.ppm" 1350 100 2500 1500 \
	    > "$WORKDIR/render2r.txt" 2>&1 || _right=black

	if [ "$_left" = ok ] && [ "$_right" = ok ]; then
		pass "both tiles render (client left, gvim right)"
	else
		cat "$WORKDIR/render2l.txt" "$WORKDIR/render2r.txt" \
		    2>/dev/null || true
		fail "black tile after split (left=$_left right=$_right)"
	fi

	kill "$GVIM_PID" 2>/dev/null || true
	wait "$GVIM_PID" 2>/dev/null || true
	GVIM_PID=""
fi

# ── Test 5: client cleanup ──────────────────────────────────────────

echo ""
echo "--- test 5: surface cleanup on client exit ---"

# gvim's exit above may already have logged destroys — count, then
# poll for an increase rather than matching any occurrence.
_before=$(grep -cE "surface.*destroy|surface.*unmapped" "$WORKDIR/wm.log" \
    2>/dev/null || echo 0)

# Kill the test client.
kill "$CLIENT_PID" 2>/dev/null || true
wait "$CLIENT_PID" 2>/dev/null || true
CLIENT_PID=""

# scrotwmd should report surface destroyed; compositor should clean up.
# Allow time for: client exit → scrotwmd unmap → bus SURFACE_DESTROY → compositor log.
_after="$_before"
_tries=0
while [ "$_tries" -lt 50 ]; do
	_after=$(grep -cE "surface.*destroy|surface.*unmapped" \
	    "$WORKDIR/wm.log" 2>/dev/null || echo 0)
	if [ "$_after" -gt "$_before" ]; then
		break
	fi
	_tries=$((_tries + 1))
	sleep 0.1
done

if [ "$_after" -gt "$_before" ]; then
	pass "surface cleaned up on client exit"
else
	fail "no surface cleanup logged after client exit"
fi

# Compositor should still be running.
if kill -0 "$WM_PID" 2>/dev/null; then
	pass "compositor still running after client exit"
else
	fail "compositor crashed after client exit"
fi

# ── Test 6: Mod+Shift+Return spawns terminal via bus ───────────────

echo ""
echo "--- test 6: keystroke spawn (Mod+Shift+Return) ---"

if [ -z "$WTYPE" ]; then
	echo "  SKIP: wtype not found (install wtype for keystroke tests)"
else
	# Count surfaces before the keystroke.
	_before=$(grep -c "session test: surface.*created" "$WORKDIR/wm.log" 2>/dev/null || echo 0)

	# Inject Mod+Shift+Return into the compositor.
	# Default mod_key is Mod1 (Alt).  wtype talks to the compositor's
	# Wayland via zwp_virtual_keyboard_v1.
	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$WTYPE" -M alt -M shift -P Return -p Return -m shift -m alt 2>"$WORKDIR/wtype.err"

	# The keystroke triggers: compositor keybind → action_spawn_custom("term")
	# → bus_session_send_spawn → scrotwmd forks wl_test_client → client
	# connects to scrotwmd → SURFACE_CREATE flows back over bus.
	#
	# wait_for_log can't be used here — the pattern "surface.*created"
	# already matches from test 2.  Poll for count increase instead.
	_after="$_before"
	_tries=0
	while [ "$_tries" -lt 80 ]; do
		_after=$(grep -c "session test: surface.*created" "$WORKDIR/wm.log" 2>/dev/null || echo 0)
		if [ "$_after" -gt "$_before" ]; then
			break
		fi
		_tries=$((_tries + 1))
		sleep 0.1
	done

	if [ "$_after" -gt "$_before" ]; then
		pass "Mod+Shift+Return spawned surface via bus"
	else
		fail "no new surface created after Mod+Shift+Return"
	fi

	if kill -0 "$WM_PID" 2>/dev/null; then
		pass "compositor alive after keystroke spawn"
	else
		fail "compositor crashed after keystroke spawn"
	fi
fi

# ── Test 7: Mod+Return swaps main (no crash) ──────────────────────

echo ""
echo "--- test 7: Mod+Return (swap_main, no crash) ---"

if [ -z "$WTYPE" ]; then
	echo "  SKIP: wtype not found"
else
	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$WTYPE" -M alt -P Return -p Return -m alt 2>/dev/null

	sleep 0.3

	if kill -0 "$WM_PID" 2>/dev/null; then
		pass "compositor survived Mod+Return"
	else
		fail "compositor crashed on Mod+Return"
	fi
fi

# ── Test 8: Mod+j / Mod+k focus cycling (no crash) ────────────────

echo ""
echo "--- test 8: Mod+j / Mod+k focus cycle ---"

if [ -z "$WTYPE" ]; then
	echo "  SKIP: wtype not found"
else
	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$WTYPE" -M alt -P j -p j -m alt 2>/dev/null

	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$WTYPE" -M alt -P k -p k -m alt 2>/dev/null

	sleep 0.3

	if kill -0 "$WM_PID" 2>/dev/null; then
		pass "compositor survived focus cycling"
	else
		fail "compositor crashed on focus cycle"
	fi
fi

# ── Test 9: Mod+x close window (wind_del) ─────────────────────────

echo ""
echo "--- test 9: Mod+x close window (wind_del) ---"

if [ -z "$WTYPE" ]; then
	echo "  SKIP: wtype not found"
else
	# Mod+x is FN_WIND_DEL (close focused window).
	# Mod+Shift+q is FN_QUIT (kills compositor) — never use it here.
	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$WTYPE" -M alt -P x -p x -m alt 2>/dev/null

	sleep 1

	if kill -0 "$WM_PID" 2>/dev/null; then
		pass "compositor survived Mod+x (wind_del)"
	else
		fail "compositor crashed on Mod+x"
	fi
fi

# ── Test 10: compositor shutdown cleans up session ───────────────────

echo ""
echo "--- test 10: compositor shutdown ---"

kill "$WM_PID" 2>/dev/null || true

# Wait for clean exit.
_tries=0
_exited=0
while [ "$_tries" -lt 50 ]; do
	if ! kill -0 "$WM_PID" 2>/dev/null; then
		_exited=1
		break
	fi
	_tries=$((_tries + 1))
	sleep 0.1
done
wait "$WM_PID" 2>/dev/null || true
WM_PID=""

if [ "$_exited" -eq 1 ]; then
	pass "compositor exited cleanly"
else
	fail "compositor did not exit within 5 seconds"
fi

# ── Summary ─────────────────────────────────────────────────────────

echo ""
echo "--- $PASS/$TOTAL passed ---"
if [ "$FAIL" -gt 0 ]; then
	exit 1
fi
exit 0
