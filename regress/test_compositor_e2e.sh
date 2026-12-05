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

# End-to-end test: compositor ← bus ← scrotwmd ← wayland ← test client
#
# Exercises the FULL path: swm-wl launches scrotwmd as a bus session
# (driver-none), wl_test_client connects to scrotwmd's wayland, and
# the compositor receives the surface through the bus.
#
# Every visual state is captured with grim into regress/screenshots/
# as e2e_NN_<state>.png — the rendered output, not SHM contents —
# and asserted non-black via ppm_region.  Log-based checks cannot
# catch a black screen; screenshots can, and a human can review them
# after every run.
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
LOCK_CLIENT="$(dirname "$TEST_CLIENT")/wl_lock_client"
VKBD="$(dirname "$TEST_CLIENT")/wl_vkbd"
XCLIENT="$(dirname "$TEST_CLIENT")/x11_test_client"

PLAN=161
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"
WM_PID=""
CLIENT_PID=""
GVIM_PID=""

# Scratch dir for test artifacts.
WORKDIR=$(mktemp -d)

# Rendered screenshots persist here for human review, one set per run.
SHOTS="$(cd "$(dirname "$0")" && pwd)/screenshots"

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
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
	leg_stop $LEG_PIDS
	# shellcheck disable=SC2086
	[ -z "$LEG_DIRS" ] || rm -rf $LEG_DIRS
	rm -rf "$WORKDIR"
}

# What a numbered leg starts beside the main compositor: registered,
# so an early exit (set -e, a signal) takes it down too, and dropped
# when the leg stops it, so no pid is killed after it could be reused.
LEG_PIDS=""
LEG_DIRS=""
leg_started() {
	LEG_PIDS="$LEG_PIDS $*"
}
leg_dir() {
	LEG_DIRS="$LEG_DIRS $1"
}
leg_stop() {
	for _lp in "$@"; do
		[ -n "$_lp" ] || continue
		kill "$_lp" 2>/dev/null || true
		wait "$_lp" 2>/dev/null || true
		LEG_PIDS=$(echo " $LEG_PIDS " | sed "s/ $_lp / /; s/^ *//; s/ *$//")
	done
}
# leg_conf <dir>: the config a leg's own compositor runs on.
leg_conf() {
	cat > "$1/swm.conf" <<EOF2
modkey			= Mod1
bar_enabled		= 0
session_default		= host
wayland_output_width	= 1280
wayland_output_height	= 800
EOF2
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# Every failure carries the compositor's tail: it is the only witness.
fail() {
	tally_fail "$@"
	printf "  --- compositor log (last 30 lines) ---\n"
	tail -30 "$WORKDIR/wm.log" 2>/dev/null || true
	printf "  --- end log ---\n"
}

# key <keysym> [modifier...]: a chord, through the virtual keyboard.
key() {
	chord_args "$@"
	# shellcheck disable=SC2086 — deliberate word splitting.
	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$WTYPE" $_press -P "$_k" -p "$_k" $_release 2>>"$WORKDIR/wtype.err"
}

# Capture one rendered frame into $WORKDIR/shot.ppm.
capture_ppm() {
	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$GRIM" -t ppm "$WORKDIR/shot.ppm" 2>>"$WORKDIR/wm.log" || true
}

# Save the current rendered frame as a reviewable PNG.
capture_png() {
	env -u DISPLAY \
	WAYLAND_DISPLAY="$WL_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	"$GRIM" -t png "$SHOTS/$1.png" 2>>"$WORKDIR/wm.log" || true
}

# ── Resolve absolute paths (driver-none requires absolute) ──────────

SWM_WL="$(cd "$(dirname "$SWM_WL")" && pwd)/$(basename "$SWM_WL")"
SCROTWMD="$(cd "$(dirname "$SCROTWMD")" && pwd)/$(basename "$SCROTWMD")"
GARBAGE="$(cd "$(dirname "$0")" && pwd)/../build/regress/garbage_session"
[ -x "$GARBAGE" ] || GARBAGE="$(pwd)/build/regress/garbage_session"
LINGER="$(cd "$(dirname "$0")" && pwd)/../build/regress/linger_session"
[ -x "$LINGER" ] || LINGER="$(pwd)/build/regress/linger_session"
TEST_CLIENT="$(cd "$(dirname "$TEST_CLIENT")" && pwd)/$(basename "$TEST_CLIENT")"

for bin in "$SWM_WL" "$SCROTWMD" "$TEST_CLIENT"; do
	if [ ! -x "$bin" ]; then
		echo "ERROR: $bin not found or not executable"
		exit 1
	fi
done

# wtype(1) injects keystrokes via zwp_virtual_keyboard_v1.
WTYPE="$(command -v wtype 2>/dev/null || true)"
# grim(1) captures the rendered output via wlr-screencopy.
GRIM="$(command -v grim 2>/dev/null || true)"
PPM_REGION="$(dirname "$TEST_CLIENT")/ppm_region"
TESTAPP="$(dirname "$TEST_CLIENT")/wl_testapp"

if [ -z "$GRIM" ] || [ ! -x "$PPM_REGION" ]; then
	echo "WARNING: grim or ppm_region missing — rendering unverified"
	GRIM=""
fi

mkdir -p "$SHOTS"
rm -f "$SHOTS"/e2e_*.png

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
# The workspaces here carry no workspace_session; the default routes
# their spawns into this session.  Without it an unnamed workspace
# spawns nothing (fail closed).
session_default		= test
session_isolation[junk]	= none
session_daemon[junk]	= $GARBAGE
session_isolation[linger]	= none
session_daemon[linger]	= $LINGER
program[term]		= $TEST_CLIENT -t keystroke_spawn -d 60000
program[footspawn]	= foot -o colors-dark.background=001122 loksh -c 'uname -a; id; echo scrotwmos-render-check; exec loksh'
bind[footspawn]		= MOD+Shift+f
autorun			= ws[4]:$TEST_CLIENT -t autorun_ws4 -d 120000
EOF

unset LD_PRELOAD

echo "=== Compositor E2E Tests ==="
echo ""
echo "compositor: $SWM_WL"
echo "scrotwmd:   $SCROTWMD"
echo "client:     $TEST_CLIENT"
echo "shots:      $SHOTS"
echo ""

# Renderer defaults to pixman (deterministic, no GPU needed).  Override
# with WLR_RENDERER=gles2 to exercise the GPU texture-upload path the
# real DRM deployment uses.
WLR_BACKENDS=headless \
WLR_RENDERER="${WLR_RENDERER:-pixman}" \
XDG_RUNTIME_DIR="$WORKDIR" \
"$SWM_WL" -f "$WORKDIR/swm.conf" > "$WORKDIR/wm.stdout" 2>"$WORKDIR/wm.log" &
WM_PID=$!

WL_SOCKET=$(wl_socket "$WORKDIR/wm.log" "$WORKDIR" 50 "$WM_PID") || {
	echo "ERROR: compositor failed to start (no socket after 5s)"
	cat "$WORKDIR/wm.log"
	exit 1
}

echo "compositor started (PID $WM_PID, socket $WL_SOCKET)"

# ── Test 1: scrotwmd session launches ───────────────────────────────

echo ""
echo "--- test 1: scrotwmd session launches ---"

# The compositor should launch scrotwmd on startup and log the handshake.
if wait_log "session test: launched" "$WORKDIR/wm.log" 80; then
	pass "scrotwmd session launched"
else
	fail "scrotwmd session did not launch (no 'session test: launched' in log)"
	tally_done
fi

# scrotwmd should create its wayland socket.
if wait_log "wayland socket:" "$WORKDIR/wm.log" 30; then
	pass "scrotwmd created wayland socket"
else
	fail "scrotwmd did not create wayland socket"
	tally_done
fi

# Find scrotwmd's wayland socket name from its log line.
SWD_SOCKET=$(grep "wayland socket:" "$WORKDIR/wm.log" \
    | sed 's/.*wayland socket: //' | tr -d '\n')
echo "scrotwmd socket: $SWD_SOCKET"

if [ -S "$WORKDIR/$SWD_SOCKET" ]; then
	pass "scrotwmd socket file exists"
else
	fail "scrotwmd socket file not found at $WORKDIR/$SWD_SOCKET"
	tally_done
fi

# ── Test 2: client surface appears in compositor ────────────────────

echo ""
echo "--- test 2: client surface through full pipeline ---"

# Launch test client connected to scrotwmd's wayland.  No deadline
# (-d 0): this window stays alive through the whole visual tour below,
# until test 10 kills it, however long the tour runs.
env -u DISPLAY \
WAYLAND_DISPLAY="$SWD_SOCKET" \
XDG_RUNTIME_DIR="$WORKDIR" \
"$TEST_CLIENT" -t "e2e-test" -d 0 > "$WORKDIR/client.out" 2>"$WORKDIR/client.err" &
CLIENT_PID=$!

# Wait for the compositor to log that it received the surface via bus.
if wait_log "session test: surface.*created" "$WORKDIR/wm.log" 80; then
	pass "compositor received bus surface"
else
	fail "compositor did not receive bus surface"
	echo "client stderr:"
	cat "$WORKDIR/client.err" 2>/dev/null || true
	tally_done
fi

# The client should get a CONFIGURED event back through the full pipeline:
# compositor tiles → scrotwmd configures client at the tiled geometry.
if wait_log "surface.*mapped" "$WORKDIR/wm.log" 30; then
	pass "scrotwmd mapped client surface"
else
	fail "scrotwmd did not map client surface"
fi

# The cursor's tag: the
# window with the keyboard is session test's, the first configured, so
# the tag beside the arrow names it: its first letters, slot 0.
if wait_log "cursor: tag TE, slot 0" "$WORKDIR/wm.log" 30; then
	pass "the cursor's tag names the session with the keyboard"
else
	fail "the cursor's tag does not name session test"
fi

# F12 is the dom0 build's: this build, byol's
# and a test's init's, asks the monitor for no world's settings, so its log
# has no "settings:" refusal.
if ! grep -q "settings:" "$WORKDIR/wm.log"; then
	pass "no world's settings asked for: no F12 in this build"
else
	fail "this build asked for the world's settings: $(grep "settings:" \
	    "$WORKDIR/wm.log" | head -1)"
fi

# ── Test 3: rendered output — single client fills the screen ────────

echo ""
echo "--- test 3: rendered output (single client) ---"

if [ -z "$GRIM" ]; then
	skip_note "no pixel capture available" 1
else
	# Give the pipeline a frame or two to settle.
	sleep 1
	shot e2e_01_single_client 100 100 2400 1500
fi

# ── Test 4: split rendering with a real application ─────────────────
#
# gvim into the session next to the test client.  Verifies the
# per-window frame distribution: both tiles must show content after
# the retile, at positions past scrotwmd's 1920x1080 initial output.
# gvim stays open for the rest of the tour.

echo ""
echo "--- test 4: split rendering with real application (gvim) ---"

GVIM="$(command -v gvim 2>/dev/null || true)"

if [ -z "$GRIM" ] || [ -z "$GVIM" ]; then
	skip_note "grim/gvim not available" 2
else
	env -u DISPLAY \
	WAYLAND_DISPLAY="$SWD_SOCKET" \
	XDG_RUNTIME_DIR="$WORKDIR" \
	GDK_BACKEND=wayland \
	"$GVIM" -f --clean > /dev/null 2>"$WORKDIR/gvim.err" &
	GVIM_PID=$!

	# shot() polls until the region renders — no fixed gvim sleep.
	shot e2e_02_split_left 100 100 1200 1500
	shot e2e_03_split_gvim 1350 100 2500 1500
fi

# ── Test 5: foot terminal spawned in the session ────────────────────
#
# foot is the real deployment's terminal, launched the way the user
# launches it: a keybind spawn routed over the bus, forked by scrotwmd
# inside the session.  foot draws light text on a black background, so
# its prompt lights only a few percent of its tile.

echo ""
echo "--- test 5: foot terminal renders (session spawn) ---"

FOOT="$(command -v foot 2>/dev/null || true)"

# Without gvim test 4 skipped, the split is two windows, and the
# bottom-right band this assert is calibrated for does not exist.
if [ -z "$GRIM" ] || [ -z "$FOOT" ] || [ -z "$WTYPE" ] || \
    [ -z "$GVIM" ]; then
	skip_note "grim/foot/wtype/gvim not available" 1
else
	key f alt shift

	# Which right-column slot foot gets is stack policy, not what
	# this test asserts.  foot paints a background color nothing
	# else on this screen uses; require its canvas to hold a
	# tile-sized share of the right column (half of it, give or
	# take borders and glyphs), wherever the stack put it.
	_ok=0
	_tries=0
	while [ "$_tries" -lt 15 ]; do
		capture_ppm
		if "$PPM_REGION" -c 001122 "$WORKDIR/shot.ppm" \
		    1290 10 2540 1590 20 70 \
		    > "$WORKDIR/shot.txt" 2>&1; then
			_ok=1
			break
		fi
		_tries=$((_tries + 1))
		sleep 1
	done
	capture_png e2e_04_split_foot
	if [ "$_ok" -eq 1 ]; then
		pass "e2e_04_split_foot renders"
	else
		cat "$WORKDIR/shot.txt" 2>/dev/null || true
		fail "e2e_04_split_foot: foot canvas not in right column"
	fi
fi

# ── Test 6: keystroke spawn (Mod+Shift+Return) ──────────────────────

echo ""
echo "--- test 6: keystroke spawn (Mod+Shift+Return) ---"

if [ -z "$WTYPE" ]; then
	skip_note "wtype not found (install wtype for keystroke tests)" 2
else
	# Count surfaces before the keystroke.
	_before=$(lines_matching "$WORKDIR/wm.log" \
	    "session test: surface.*created")

	# The keystroke triggers: compositor keybind → spawn_custom("term")
	# → bus_session_send_spawn → scrotwmd forks wl_test_client →
	# SURFACE_CREATE flows back over the bus.
	key Return alt shift

	_after="$_before"
	_tries=0
	while [ "$_tries" -lt 80 ]; do
		_after=$(lines_matching "$WORKDIR/wm.log" \
		    "session test: surface.*created")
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

	if [ -n "$GRIM" ]; then
		sleep 1
		shot e2e_05_windows 100 100 2400 1500
	else
		skip_note "no pixel capture available" 1
	fi
fi

# ── Test 7: layout cycling (Mod+Space) ──────────────────────────────
#
# The cycle is vertical → horizontal → max → floating → vertical.

echo ""
echo "--- test 7: layout cycle (Mod+Space) ---"

if [ -z "$WTYPE" ] || [ -z "$GRIM" ]; then
	skip_note "wtype/grim not available" 4
else
	key space alt
	sleep 1
	shot e2e_06_layout_horizontal 100 100 2400 1500

	key space alt
	sleep 1
	shot e2e_07_layout_max 100 100 2400 1500

	# Floating: windows at natural size.  The 200x200 test client
	# centers at (1180,700) on 2560x1600 — assert inside its
	# content area, since most of the desktop is legitimately bare.
	key space alt
	sleep 1
	shot e2e_08_layout_floating 1190 710 1370 890

	# Fourth press returns to vertical tiling — the full-region
	# assert catches floating→tiled restore breakage.
	key space alt
	sleep 1
	shot e2e_09_layout_vertical 100 100 2400 1500
fi

# ── Test 8: workspace switch and return ─────────────────────────────
#
# Mod+2 hides every window (BUS_STATE_HIDDEN excludes them from the
# composited frame); Mod+1 must bring them all back.  The return
# capture catches hidden-surface re-show regressions.

echo ""
echo "--- test 8: workspace switch (Mod+2 / Mod+1) ---"

if [ -z "$WTYPE" ] || [ -z "$GRIM" ]; then
	skip_note "wtype/grim not available" 4
else
	key 2 alt
	sleep 1
	capture_png e2e_10_ws2_empty
	capture_ppm
	# Empty workspace with no bar must render black — a non-black
	# frame means the switch did not happen or windows leaked.
	if "$PPM_REGION" "$WORKDIR/shot.ppm" 100 100 2400 1500 \
	    > "$WORKDIR/shot.txt" 2>&1; then
		cat "$WORKDIR/shot.txt" 2>/dev/null || true
		fail "ws2 not empty (workspace switch did not happen)"
	else
		pass "ws2 empty after Mod+2"
	fi

	key 1 alt
	sleep 1
	shot e2e_11_ws1_return 100 100 2400 1500

	# Spawn workspace placement: the autorun targeted ws[4]; its
	# client must be there — placed via the xdg-activation token
	# minted at spawn, not on the workspace that was current when
	# it mapped.
	key 4 alt
	sleep 1
	shot e2e_12_autorun_ws4 100 100 2400 1500
	key 1 alt
	sleep 1
fi

# ── Test 9: window management keybinds (no crash) ───────────────────

echo ""
echo "--- test 9: swap_main / focus cycle / wind_del ---"

if [ -z "$WTYPE" ]; then
	skip_note "wtype not found" 1
else
	key Return alt
	sleep 0.3
	key j alt
	key k alt
	sleep 0.3
	# Mod+x is FN_WIND_DEL (close focused window).
	# Mod+Shift+q is FN_QUIT (kills compositor) — never use it here.
	key x alt
	sleep 1

	if kill -0 "$WM_PID" 2>/dev/null; then
		pass "compositor survived swap/focus/wind_del"
	else
		fail "compositor crashed during window management"
	fi
fi

# ── Test 9d: a configuration that did not parse does not start ──────
#
# A line the parser could not take is a rule the operator wrote and the
# compositor did not apply, and the ones that matter assign a workspace
# to a session — so half a configuration puts a vaulted workspace back
# on the host with nothing said.  Nothing starts on one.  A file that
# is merely absent is a different thing: the defaults are correct and
# the compositor comes up.
echo ""
echo "--- test 9d: a broken config refuses to start ---"

CWORK=$(mktemp -d /tmp/swmconf.XXXXXX)
printf 'bar_enabled\t= 0\nbogus_key\t= 1\n' > "$CWORK/bad.conf"
timeout 30 env WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
    XDG_RUNTIME_DIR="$CWORK" "$SWM_WL" -f "$CWORK/bad.conf" \
    > "$CWORK/bad.log" 2>&1 && _brc=0 || _brc=$?
# config_fatal's PRIVSEP_EXIT_CONFIG (122, lib/libsession/privsep.h: the
# monitor powers off on it), asserted exactly: timeout(1) exits 124 when
# it has to kill a process, and 124 is also non-zero, so "-ne 0" would
# pass a compositor that printed the refusal and then hung.
if [ "$_brc" -eq 122 ] &&
    grep -q 'line 2: unknown option: bogus_key' "$CWORK/bad.log" &&
    grep -q 'refusing to start' "$CWORK/bad.log" &&
    ! grep -q 'Running on Wayland display' "$CWORK/bad.log" &&
    [ -z "$(ls -A "$CWORK" 2> /dev/null | grep '^wayland-')" ]; then
	pass "a config with a line that did not parse refuses to start"
else
	echo "    exit=$_brc"
	sed 's/^/    /' "$CWORK/bad.log" | tail -5
	fail "a broken config started anyway, or failed for the wrong reason"
fi

# The parse stops at the first bad line: the second one is never
# reached, so it is never named.  Asserted by its absence, because
# "stopped" is only observable as the thing that did not happen.
printf 'first_bogus\t= 1\nbar_enabled\t= 0\nsecond_bogus\t= 2\n' \
    > "$CWORK/two.conf"
timeout 30 env WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
    XDG_RUNTIME_DIR="$CWORK" "$SWM_WL" -f "$CWORK/two.conf" \
    > "$CWORK/two.log" 2>&1 && _trc=0 || _trc=$?
if [ "$_trc" -eq 122 ] &&
    grep -q 'line 1: unknown option: first_bogus' "$CWORK/two.log" &&
    ! grep -q 'second_bogus' "$CWORK/two.log"; then
	pass "the parse stops at the first bad line and never reaches the second"
else
	echo "    exit=$_trc"
	sed 's/^/    /' "$CWORK/two.log" | tail -4
	fail "the parse ran past the first bad line, or did not exit 122"
fi

# The host is a routing target, not a session.  A session_* key on the
# reserved name would try to make it one; it is refused at parse, before
# any socket exists, and the compositor does not start.
printf 'bar_enabled\t= 0\nsession_isolation[host]\t= container\n' \
    > "$CWORK/host.conf"
timeout 30 env WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
    XDG_RUNTIME_DIR="$CWORK" "$SWM_WL" -f "$CWORK/host.conf" \
    > "$CWORK/host.log" 2>&1 && _hrc=0 || _hrc=$?
if [ "$_hrc" -eq 122 ] &&
    grep -q "reserved for the host" "$CWORK/host.log" &&
    ! grep -q 'Running on Wayland display' "$CWORK/host.log"; then
	pass "a session_* key on the reserved host name refuses to start"
else
	echo "    exit=$_hrc"
	sed 's/^/    /' "$CWORK/host.log" | tail -4
	fail "session_*[host] was accepted, or failed for the wrong reason"
fi

# A disposable starts no disposable: one that lists session_disposable
# itself is refused at the config's check, before any socket exists.
printf 'bar_enabled\t= 0\nsession_default\t= host\nprogram[gv]\t= true\n%s\n' \
    'session_class[d]	= disposable
session_isolation[d]	= vm
session_daemon[d]	= /bin/true
session_program[d]	= gv
session_disposable[d]	= d' > "$CWORK/disp.conf"
timeout 30 env WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
    XDG_RUNTIME_DIR="$CWORK" "$SWM_WL" -f "$CWORK/disp.conf" \
    > "$CWORK/disp.log" 2>&1 && _drc=0 || _drc=$?
if [ "$_drc" -eq 122 ] &&
    grep -q "session d: a disposable starts no disposable" \
    "$CWORK/disp.log" &&
    ! grep -q 'Running on Wayland display' "$CWORK/disp.log"; then
	pass "a disposable that lists session_disposable refuses to start"
else
	echo "    exit=$_drc"
	sed 's/^/    /' "$CWORK/disp.log" | tail -4
	fail "a disposable that starts disposables was accepted"
fi

# No session_default: refused before it starts.  session_default is
# REQUIRED -- it owns every workspace no workspace_session names -- so a
# config without it has workspaces that belong to nobody.  Fail closed:
# never a guess between the host and a jail, and never a live compositor
# that can only ever refuse.  Caught the moment the config is read, not
# at the keybind.
printf 'bar_enabled\t= 0\nprogram[term]\t= %s -t nodefault -d 60000\n' \
    "$TEST_CLIENT" > "$CWORK/nd.conf"
_ndrc=0
env WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
    XDG_RUNTIME_DIR="$CWORK" "$SWM_WL" -f "$CWORK/nd.conf" \
    > "$CWORK/nd.log" 2>&1 || _ndrc=$?
if [ "$_ndrc" -ne 0 ] &&
    grep -q 'config error: no session_default' "$CWORK/nd.log" &&
    ! pgrep -f "wl_test_client -t nodefault" > /dev/null; then
	pass "a config with no session_default is refused before it starts"
else
	sed 's/^/    /' "$CWORK/nd.log" | grep -v '^    >' | tail -5
	fail "a config with no session_default started, or was not refused (rc=$_ndrc)"
fi

# Naming a session on a workspace is not enough: the other workspaces
# still belong to nobody.  Before the rule, this config started.
printf 'bar_enabled\t= 0\nsession_isolation[named]\t= none\nworkspace_session[2]\t= named\n' \
    > "$CWORK/nd2.conf"
_nd2rc=0
timeout 10 env WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
    XDG_RUNTIME_DIR="$CWORK" "$SWM_WL" -f "$CWORK/nd2.conf" \
    > "$CWORK/nd2.log" 2>&1 || _nd2rc=$?
if [ "$_nd2rc" -ne 0 ] &&
    grep -q 'config error: no session_default' "$CWORK/nd2.log" &&
    ! grep -q 'Running on Wayland display' "$CWORK/nd2.log"; then
	pass "a workspace_session without session_default is refused"
else
	sed 's/^/    /' "$CWORK/nd2.log" | tail -4
	fail "a workspace_session without session_default started (rc=$_nd2rc)"
fi

# A configuration that can spawn nothing does not come up, even when it
# is merely absent: with no -f and nothing where scan_config looks, the
# defaults name no session_default and no workspace_session, so the
# spawn guard refuses to start rather than bring up a desktop where
# every launch is silently refused (fail closed).  HOME is an empty
# directory of our own; /etc/scrotwmos.conf is the other place it
# looks, and a box that has one would make this case about that file
# instead, so skip there.
if [ -e /etc/scrotwmos.conf ]; then
	skip_note "this box has /etc/scrotwmos.conf; the absent-config case cannot be posed" 1
else
	mkdir -p "$CWORK/home"
	_mrc=0
	timeout 10 env WLR_BACKENDS=headless \
	    WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	    XDG_RUNTIME_DIR="$CWORK" HOME="$CWORK/home" "$SWM_WL" \
	    > "$CWORK/miss.log" 2>&1 || _mrc=$?
	if [ "$_mrc" -ne 0 ] &&
	    grep -q 'config error: no session_default' "$CWORK/miss.log" &&
	    ! grep -q 'Running on Wayland display' "$CWORK/miss.log"; then
		pass "an absent config that can route nothing refuses to start"
	else
		sed 's/^/    /' "$CWORK/miss.log" | tail -4
		fail "an absent config came up but can spawn nothing (rc=$_mrc)"
	fi
fi

# Naming one that is not there is a different thing: the operator said
# where the configuration is and it is not there, which is the same
# mistake as a line that did not parse.  Nothing starts on it.
timeout 30 env WLR_BACKENDS=headless WLR_RENDERER="${WLR_RENDERER:-pixman}" \
    XDG_RUNTIME_DIR="$CWORK" "$SWM_WL" -f "$CWORK/nosuch.conf" \
    > "$CWORK/named.log" 2>&1 && _nrc=0 || _nrc=$?
if [ "$_nrc" -eq 122 ] &&
    grep -q 'refusing to start' "$CWORK/named.log" &&
    ! grep -q 'Running on Wayland display' "$CWORK/named.log"; then
	pass "a config named with -f and not there refuses to start"
else
	echo "    exit=$_nrc"
	sed 's/^/    /' "$CWORK/named.log" | tail -4
	fail "a config named with -f and missing started on defaults"
fi
rm -rf "$CWORK"

# ── Test 9c/9g: an overlay lands on the workspace its session owns ──
#
# A dock is a window, so it goes where the session's windows go: a
# workspace that session owns -- one workspace_session names it on, or,
# for session_default, every workspace no workspace_session names.  If
# none of those is on screen, it is created there, hidden, and does not
# take the seat -- a window on a workspace no region shows is not on
# screen, and the seat belongs to what is.
#
#   9c: session_default = host, `bound` on ws 2, focus on ws 1.  The
#       overlay lands on ws 2, hidden, no seat.
#   9g: session_default = bound, and `bound` on ws 2 too, focus on ws 1.
#       Ws 1 is bound's by default, so the launcher the user asked for
#       lands there, on screen, and takes the seat -- it used to be
#       created hidden on ws 2 and never appear.
#
# Each its own compositor: this needs a session the config binds and a
# focus that is somewhere else, and the suite's main instance binds none.
# usage: overlay_case <label> <session_default> <want-ws> <on|off>
overlay_case() {
	_lbl=$1 _def=$2 _want=$3 _screen=$4
	echo ""
	echo "--- test $_lbl: an overlay lands on the workspace its session owns (default=$_def) ---"
	CWORK2=$(mktemp -d /tmp/swmbound.XXXXXX)
	printf '%s\n' "bar_enabled		= 0" \
	    "session_isolation[bound]	= none" \
	    "session_daemon[bound]	= $SCROTWMD" \
	    "workspace_session[2]	= bound" \
	    "session_default		= $_def" > "$CWORK2/swm.conf"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$CWORK2" \
	"$SWM_WL" -f "$CWORK2/swm.conf" > "$CWORK2/wm.log" 2>&1 &
	BWM=$!

	_i=0
	BSOCK=""
	while [ $_i -lt 100 ]; do
		BSOCK=$(sed -n 's/.*wayland socket: //p' "$CWORK2/wm.log" |
		    head -1)
		[ -n "$BSOCK" ] && [ -S "$CWORK2/$BSOCK" ] && break
		BSOCK=""
		sleep 0.1
		_i=$((_i + 1))
	done

	BOVL=""
	if [ -z "$BSOCK" ]; then
		tail -5 "$CWORK2/wm.log" | sed 's/^/    /'
		fail "$_lbl: the bound-session compositor did not start"
		fail "$_lbl: the overlay's seat"
	else
		# Focus is workspace 1, which names no session.
		env -u DISPLAY WAYLAND_DISPLAY="$BSOCK" \
		    XDG_RUNTIME_DIR="$CWORK2" \
		    "$TEST_CLIENT" -l 3 -d 8000 > "$CWORK2/overlay.log" 2>&1 &
		BOVL=$!
		_i=0
		_made=0
		while [ $_i -lt 100 ]; do
			grep -q 'created (layer' "$CWORK2/wm.log" \
			    2> /dev/null && _made=1 && break
			sleep 0.1
			_i=$((_i + 1))
		done
		if [ "$_screen" = off ]; then
			_pat="created (layer .*) on ws $_want, not on screen"
		else
			_pat="created (layer .*) on ws $_want\$"
		fi
		if [ "$_made" -eq 1 ] && grep -q "$_pat" "$CWORK2/wm.log"; then
			pass "$_lbl: the overlay lands on ws $_want ($_screen screen)"
		else
			grep -E 'overlay|surface' "$CWORK2/wm.log" | tail -4 |
			    sed 's/^/    /'
			fail "$_lbl: the overlay did not land on ws $_want ($_screen screen)"
		fi
		# The seat: read the moment itself -- the compositor says so
		# when a session gains the seat.
		sleep 1
		if [ "$_screen" = off ]; then
			if [ "$_made" -eq 1 ] &&
			    ! grep -q 'has the seat' "$CWORK2/wm.log"; then
				pass "$_lbl: a hidden overlay does not take the seat"
			else
				grep -E 'workspace|overlay' "$CWORK2/wm.log" |
				    tail -4 | sed 's/^/    /'
				fail "$_lbl: an off-screen session's overlay moved the seat"
			fi
		else
			if [ "$_made" -eq 1 ] &&
			    grep -q 'has the seat' "$CWORK2/wm.log"; then
				pass "$_lbl: the launcher on screen takes the seat"
			else
				grep -E 'workspace|overlay|seat' "$CWORK2/wm.log" |
				    tail -4 | sed 's/^/    /'
				fail "$_lbl: the launcher on screen did not take the seat"
			fi
		fi
	fi
	[ -n "$BOVL" ] && { kill "$BOVL" 2> /dev/null || true; wait "$BOVL" 2> /dev/null || true; }
	kill "$BWM" 2> /dev/null || true
	wait "$BWM" 2> /dev/null || true
	rm -rf "$CWORK2"
}
overlay_case 9c host 2 off
overlay_case 9g bound 1 on

# ── Test 9p: a session's window lands where the session is shown ────
#
# Two monitors (two regions of one output): ws 1, the host's, on the
# left with a window; ws 3 on the right.  The session `bound` owns ws 2
# and ws 3.  A program started inside the session with no workspace
# hint -- Firefox typed into a terminal on ws 3 -- comes up while the
# pointer has gone left, so the focus is on ws 1, which is not the
# session's.  The window belongs on ws 3, the session's workspace on
# screen.  It landed on ws 2, the session's first, which no monitor
# shows: the user saw nothing open.
echo ""
echo "--- test 9p: an unhinted window lands on its session's workspace on screen ---"

WLRCTL="$(command -v wlrctl 2>/dev/null || true)"
if [ -z "$WLRCTL" ] || [ -z "$WTYPE" ] || [ ! -x "$TESTAPP" ]; then
	skip_note "need wlrctl, wtype and wl_testapp" 1
else
	SWORK=$(mktemp -d /tmp/swmshown.XXXXXX)
	leg_dir "$SWORK"
	cat > "$SWORK/swm.conf" <<EOF2
modkey			= Mod4
bar_enabled		= 0
wayland_output_width	= 2560
wayland_output_height	= 800
region			= screen[1]:1280x800+0+0
region			= screen[1]:1280x800+1280+0
session_default		= host
session_isolation[bound]	= none
session_daemon[bound]	= $SCROTWMD
workspace_session[2]	= bound
workspace_session[3]	= bound
bind[rg_1]		= MOD+q
bind[rg_2]		= MOD+w
EOF2
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$SWORK" \
	"$SWM_WL" -f "$SWORK/swm.conf" > "$SWORK/wm.log" 2>&1 &
	SWM=$!
	leg_started "$SWM"
	senv() {
		_ss="$1"
		shift
		env -u DISPLAY WAYLAND_DISPLAY="$_ss" XDG_RUNTIME_DIR="$SWORK" \
		    "$@" 2>> "$SWORK/wm.log" || true
	}
	BSOCK=""
	SSOCK=$(wl_socket "$SWORK/wm.log" "$SWORK" 100) || true
	wait_log 'wayland socket: ' "$SWORK/wm.log" 100 &&
	    BSOCK=$(sed -n 's/.*wayland socket: //p' "$SWORK/wm.log" | head -1)
	SAPP=""
	SCLI=""
	if [ -z "$SSOCK" ] || [ -z "$BSOCK" ]; then
		tail -5 "$SWORK/wm.log" | sed 's/^/    /'
		fail "9p: the compositor or the session did not start"
	else
		# ws 1, left: a host window.
		senv "$SSOCK" "$WTYPE" -M logo -k q -m logo
		leg_spawn "$SWORK" "$SSOCK" \
		    "$TESTAPP" -t host -c 336699 -d 60000 \
		    > "$SWORK/app.log" &
		SAPP=$!
		leg_started "$SAPP"
		sleep 1
		# ws 3, right.
		senv "$SSOCK" "$WTYPE" -M logo -k w -m logo
		sleep 0.3
		senv "$SSOCK" "$WTYPE" -M logo -k 3 -m logo
		sleep 0.5
		# The pointer goes left, over the host window: its focus.
		senv "$SSOCK" "$WLRCTL" pointer move -9000 -9000
		senv "$SSOCK" "$WLRCTL" pointer move 640 400
		sleep 1
		# A program the session starts by itself: no spawn, no hint.
		env -u DISPLAY WAYLAND_DISPLAY="$BSOCK" \
		    XDG_RUNTIME_DIR="$SWORK" \
		    "$TEST_CLIENT" -t unhinted -d 8000 > "$SWORK/cli.log" 2>&1 &
		SCLI=$!
		leg_started "$SCLI"
		if wait_log 'session bound: surface [0-9][0-9]* created' \
		    "$SWORK/wm.log" 100 &&
		    grep -qE 'session bound: surface [0-9]+ created .* on ws 3$' \
		    "$SWORK/wm.log"; then
			pass "9p: an unhinted window lands on ws 3, its session's on screen"
		else
			grep 'session bound: surface' "$SWORK/wm.log" |
			    sed 's/^/    /'
			fail "9p: an unhinted window did not land on ws 3, its session's on screen"
		fi
	fi
	leg_stop $SCLI $SAPP $SWM
fi

# ── Test 9f: the lock screen keeps the keyboard ─────────────────────
#
# A window dying behind a lock screen must not move the seat.  Handing
# it to the window behind the lock types the passphrase into an
# application; handing it to nobody leaves the lock screen untypable
# and the user shut out of their own machine.  Both were reachable
# from any client exiting on a timer, and neither is visible in a log:
# the only witness is the lock client, which is told by the seat.
echo ""
echo "--- test 9f: a client dying behind the lock does not move the seat ---"

LWORK=$(mktemp -d /tmp/swmlock.XXXXXX)
cat > "$LWORK/swm.conf" <<EOF
modkey			= Mod1
bar_enabled		= 0
session_default		= host
EOF
WLR_BACKENDS=headless \
WLR_RENDERER="${WLR_RENDERER:-pixman}" \
XDG_RUNTIME_DIR="$LWORK" \
"$SWM_WL" -f "$LWORK/swm.conf" > "$LWORK/wm.log" 2>&1 &
LWM=$!

LSOCK=$(wl_socket "$LWORK/wm.log" "$LWORK" 100) || true

LVICTIM=""
LLOCK=""
if [ -z "$LSOCK" ]; then
	tail -5 "$LWORK/wm.log" | sed 's/^/    /'
	fail "the lock-test compositor did not start"
	fail "the lock screen keeps the keyboard when a client dies"
else
	# A window to kill later, focused before the lock goes up.
	env -u DISPLAY WAYLAND_DISPLAY="$LSOCK" XDG_RUNTIME_DIR="$LWORK" \
	    "$TEST_CLIENT" -t victim -d 20000 > /dev/null 2>&1 &
	LVICTIM=$!
	sleep 2

	env -u DISPLAY WAYLAND_DISPLAY="$LSOCK" XDG_RUNTIME_DIR="$LWORK" \
	    "$LOCK_CLIENT" -d 15000 > "$LWORK/lock.log" 2>&1 &
	LLOCK=$!

	_i=0
	_locked=0
	while [ $_i -lt 100 ]; do
		grep -q '^LOCKED' "$LWORK/lock.log" 2> /dev/null &&
		    _locked=1 && break
		sleep 0.1
		_i=$((_i + 1))
	done

	if [ "$_locked" -eq 1 ]; then
		pass "the session locks"
	else
		tail -5 "$LWORK/lock.log" 2> /dev/null | sed 's/^/    /'
		fail "the session never locked"
	fi

	# Can the passphrase still be typed once a window behind the
	# lock has died?  Counting what the seat told the lock client is
	# not enough, and neither is typing afterwards: a headless
	# compositor has no keyboard until wtype connects one, so a
	# keyboard that arrives after the death repairs the very thing
	# under test.  The keyboard has to be there first and stay.
	#
	# One wtype spans the kill: it types, sleeps with the virtual
	# keyboard still connected, and types again.  The first key
	# proves the lock screen had the keyboard; the second proves it
	# still does.
	if [ -z "$WTYPE" ]; then
		kill "$LVICTIM" 2> /dev/null || true
		wait "$LVICTIM" 2> /dev/null || true
		LVICTIM=""
		skip_note "wtype missing; the passphrase is not asserted" 1
	else
		env -u DISPLAY WAYLAND_DISPLAY="$LSOCK" \
		    XDG_RUNTIME_DIR="$LWORK" "$WTYPE" \
		    -k a -s 6000 -k b 2>> "$LWORK/wm.log" &
		LTYPE=$!

		_i=0
		while [ $_i -lt 60 ]; do
			[ "$(grep -c '^KEY ' "$LWORK/lock.log" \
			    2> /dev/null || echo 0)" -ge 1 ] && break
			sleep 0.1
			_i=$((_i + 1))
		done
		_first=$(grep -c '^KEY ' "$LWORK/lock.log" 2> /dev/null || true)
		[ -n "$_first" ] || _first=0

		kill "$LVICTIM" 2> /dev/null || true
		wait "$LVICTIM" 2> /dev/null || true
		LVICTIM=""

		# More than were there before the kill, not "some": a
		# press and its release are two, so any fixed floor is
		# met by the first key and asks nothing about the
		# second.
		_i=0
		while [ $_i -lt 120 ]; do
			[ "$(grep -c '^KEY ' "$LWORK/lock.log" \
			    2> /dev/null || echo 0)" -gt "$_first" ] && break
			sleep 0.1
			_i=$((_i + 1))
		done
		_second=$(grep -c '^KEY ' "$LWORK/lock.log" 2> /dev/null || true)
		[ -n "$_second" ] || _second=0
		wait "$LTYPE" 2> /dev/null || true

		if [ "$_locked" -eq 1 ] && [ "$_first" -ge 1 ] &&
		    [ "$_second" -gt "$_first" ]; then
			pass "the lock screen still takes keys after a client dies"
		else
			echo "    locked=$_locked keys before=$_first after=$_second"
			sed 's/^/    /' "$LWORK/lock.log" 2> /dev/null | tail -6
			fail "the lock screen still takes keys after a client dies"
		fi
	fi
fi
[ -n "$LVICTIM" ] && { kill "$LVICTIM" 2> /dev/null || true
    wait "$LVICTIM" 2> /dev/null || true; }
[ -n "$LLOCK" ] && { kill "$LLOCK" 2> /dev/null || true
    wait "$LLOCK" 2> /dev/null || true; }
kill "$LWM" 2> /dev/null || true
wait "$LWM" 2> /dev/null || true
rm -rf "$LWORK"

# ── Test 9h: a locker that unlocks leaves the compositor running ────
#
# wlroots destroys an ext-session-lock itself once its unlock signal
# returns.  Destroying it again from the handler tripped wlroots'
# listener assertion and took the compositor down on every clean
# unlock, and first told the client "finished", which means the lock
# was refused.  9f's locker never unlocks, so nothing saw it.
echo ""
echo "--- test 9h: a locker that unlocks leaves the compositor running ---"

UWORK=$(mktemp -d /tmp/swmunlk.XXXXXX)
leg_dir "$UWORK"
cat > "$UWORK/swm.conf" <<EOF2
modkey			= Mod1
bar_enabled		= 0
session_default		= host
EOF2
WLR_BACKENDS=headless \
WLR_RENDERER="${WLR_RENDERER:-pixman}" \
XDG_RUNTIME_DIR="$UWORK" \
"$SWM_WL" -f "$UWORK/swm.conf" > "$UWORK/wm.log" 2>&1 &
UWM=$!
leg_started "$UWM"
USOCK=$(wl_socket "$UWORK/wm.log" "$UWORK" 100) || true
if [ -z "$USOCK" ]; then
	tail -5 "$UWORK/wm.log" | sed 's/^/    /'
	fail "a locker unlocks and is told unlocked, not refused"
	fail "the compositor outlives a clean unlock"
else
	# Bounded, and allowed to fail: on the bug this leg looks for the
	# compositor dies under the client, and set -e would end the suite
	# before the assertion that says so.
	env -u DISPLAY WAYLAND_DISPLAY="$USOCK" XDG_RUNTIME_DIR="$UWORK" \
	    timeout 20 "$LOCK_CLIENT" -u -d 1500 > "$UWORK/lock.log" 2>&1 ||
	    true
	if grep -q '^LOCKED' "$UWORK/lock.log" &&
	    grep -q '^UNLOCKED' "$UWORK/lock.log" &&
	    ! grep -q '^FINISHED' "$UWORK/lock.log"; then
		pass "a locker unlocks and is told unlocked, not refused"
	else
		sed 's/^/    /' "$UWORK/lock.log" | tail -4
		fail "a locker unlocks and is told unlocked, not refused"
	fi
	# Alive, answering: a second client can still connect and lock.
	env -u DISPLAY WAYLAND_DISPLAY="$USOCK" XDG_RUNTIME_DIR="$UWORK" \
	    timeout 20 "$LOCK_CLIENT" -u -d 500 > "$UWORK/lock2.log" 2>&1 ||
	    true
	if kill -0 "$UWM" 2> /dev/null &&
	    grep -q '^LOCKED' "$UWORK/lock2.log" &&
	    ! grep -q 'Assertion' "$UWORK/wm.log"; then
		pass "the compositor outlives a clean unlock"
	else
		grep -E 'Assertion|Segmentation' "$UWORK/wm.log" |
		    sed 's/^/    /'
		fail "the compositor outlives a clean unlock"
	fi
fi
leg_stop "$UWM"
rm -rf "$UWORK"

# ── Test 9m: MOD+Shift+Delete locks, on the host ────────────────────
#
# The lock key is spectrwm's, "lock" on MOD+Shift+Delete.  byol's
# workspaces belong to its sessions, and a spawn goes to the focused
# workspace's session: the locker went there, to scrotwmd's display,
# which has no session lock ("missing globals").  The lock is this
# compositor's, so it runs on the host, as idle's does.  Here every
# workspace is a scrotwmd session's, as byol's are.
echo ""
echo "--- test 9m: MOD+Shift+Delete locks, on the host ---"

KWORK=$(mktemp -d /tmp/swmlkey.XXXXXX)
leg_dir "$KWORK"
KLOCK="$(cd "$(dirname "$LOCK_CLIENT")" && pwd)/$(basename "$LOCK_CLIENT")"
cat > "$KWORK/swm.conf" <<EOF2
modkey			= Mod1
bar_enabled		= 0
session_isolation[test]	= none
session_daemon[test]	= $SCROTWMD
session_default		= test
program[lock]		= sh -c 'exec "$KLOCK" -u -d 1500 > "$KWORK/lock.log" 2>&1'
EOF2
WLR_BACKENDS=headless \
WLR_RENDERER="${WLR_RENDERER:-pixman}" \
XDG_RUNTIME_DIR="$KWORK" \
"$SWM_WL" -f "$KWORK/swm.conf" > "$KWORK/wm.log" 2>&1 &
KWM=$!
leg_started "$KWM"
KSOCK=$(wl_socket "$KWORK/wm.log" "$KWORK" 100) || true
if [ -z "$KSOCK" ]; then
	tail -5 "$KWORK/wm.log" | sed 's/^/    /'
	fail "MOD+Shift+Delete locks the screen"
elif [ -z "$WTYPE" ]; then
	skip_note "wtype missing; the lock key is not pressed" 1
else
	env -u DISPLAY WAYLAND_DISPLAY="$KSOCK" XDG_RUNTIME_DIR="$KWORK" \
	    "$WTYPE" -M alt -M shift -k Delete -m shift -m alt \
	    2>> "$KWORK/wm.log" || true
	_i=0
	while [ $_i -lt 100 ]; do
		grep -q '^UNLOCKED' "$KWORK/lock.log" 2> /dev/null && break
		sleep 0.1
		_i=$((_i + 1))
	done
	if grep -q '^LOCKED' "$KWORK/lock.log" 2> /dev/null &&
	    grep -q '^UNLOCKED' "$KWORK/lock.log"; then
		pass "MOD+Shift+Delete locks the screen"
	else
		sed 's/^/    /' "$KWORK/lock.log" 2> /dev/null | tail -4
		grep 'spawn_custom' "$KWORK/wm.log" | sed 's/^/    /'
		fail "MOD+Shift+Delete locks the screen"
	fi
fi
leg_stop "$KWM"
rm -rf "$KWORK"

# ── Test 9i: a click behind the lock stays behind the lock ──────────
#
# The lock covers every window, but the seat's pointer focus is not a
# picture: it stays on whatever surface the pointer was over until the
# pointer moves.  A button or a wheel turned before then went to that
# window, under the lock, where nobody can see what it pressed.  The
# window has to hear nothing and the lock screen has to hear it, with
# the pointer never moved; a positive control first proves the same
# click and wheel reach the window before the lock, so "the window
# heard nothing" cannot pass because nothing was sent.
echo ""
echo "--- test 9i: a click or a scroll while locked stays on the lock ---"

WLRCTL="$(command -v wlrctl 2>/dev/null || true)"

if [ -z "$WLRCTL" ] || [ ! -x "$TESTAPP" ] || [ ! -x "$LOCK_CLIENT" ]; then
	skip_note "need wlrctl, wl_testapp and wl_lock_client" 6
else
	PWORK=$(mktemp -d /tmp/swmptr.XXXXXX)
	leg_dir "$PWORK"
	leg_conf "$PWORK"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$PWORK" \
	"$SWM_WL" -f "$PWORK/swm.conf" > "$PWORK/wm.log" 2>&1 &
	PWM=$!
	leg_started "$PWM"
	PAPP=""
	PLOCK=""
	penv() {
		env -u DISPLAY WAYLAND_DISPLAY="$PSOCK" \
		    XDG_RUNTIME_DIR="$PWORK" "$@" 2>> "$PWORK/wm.log"
	}

	PSOCK=$(wl_socket "$PWORK/wm.log" "$PWORK" 100) || true
	if [ -z "$PSOCK" ]; then
		tail -5 "$PWORK/wm.log" | sed 's/^/    /'
		fail "a click reaches the window before the lock"
		fail "a scroll reaches the window before the lock"
		fail "the session locks with the pointer still"
		fail "a click while locked reaches the lock, not the window"
		fail "a scroll while locked reaches the lock, not the window"
		fail "after the unlock a click reaches the window, unmoved"
	else
		leg_spawn "$PWORK" "$PSOCK" \
		    "$TESTAPP" -t behind -c 336699 -d 60000 \
		    > "$PWORK/app.log" &
		PAPP=$!
		leg_started "$PAPP"
		wait_log '^MAPPED' "$PWORK/app.log" 50 || true

		# Into a corner, then onto the window's middle, once.
		penv "$WLRCTL" pointer move -9000 -9000 || true
		penv "$WLRCTL" pointer move 640 400 || true
		wait_log '^POINTER_ENTER' "$PWORK/app.log" 50 || true

		_b=$(lines_matching "$PWORK/app.log" '^BUTTON ')
		penv "$WLRCTL" pointer click left || true
		if wait_lines_above "$PWORK/app.log" '^BUTTON ' "$_b" 50; then
			pass "a click reaches the window before the lock"
		else
			sed 's/^/    /' "$PWORK/app.log" | tail -4
			fail "a click reaches the window before the lock"
		fi
		_a=$(lines_matching "$PWORK/app.log" '^AXIS ')
		penv "$WLRCTL" pointer scroll 5 0 || true
		if wait_lines_above "$PWORK/app.log" '^AXIS ' "$_a" 50; then
			pass "a scroll reaches the window before the lock"
		else
			fail "a scroll reaches the window before the lock"
		fi

		# The pointer does not move from here to the unlock.  LOCKED
		# comes before the client draws; a click before its surface
		# maps has no one to go to, so wait for the pointer's enter.
		leg_spawn "$PWORK" "$PSOCK" \
		    "$LOCK_CLIENT" -u -d 8000 > "$PWORK/lock.log" &
		PLOCK=$!
		leg_started "$PLOCK"
		if wait_log '^LOCKED' "$PWORK/lock.log" 100 &&
		    wait_log '^PTR_ENTER' "$PWORK/lock.log" 100; then
			pass "the session locks with the pointer still"
		else
			sed 's/^/    /' "$PWORK/lock.log" | tail -4
			fail "the session locks with the pointer still"
		fi

		# Either the lock screen hears it or the window does;
		# wait for whichever comes first, then say which.
		_b=$(lines_matching "$PWORK/app.log" '^BUTTON ')
		penv "$WLRCTL" pointer click left || true
		_i=0
		while [ "$_i" -lt 50 ]; do
			[ "$(lines_matching "$PWORK/lock.log" '^BUTTON ')" -gt 0 ] &&
			    break
			[ "$(lines_matching "$PWORK/app.log" '^BUTTON ')" -gt "$_b" ] &&
			    break
			_i=$((_i + 1))
			sleep 0.1
		done
		if [ "$(lines_matching "$PWORK/app.log" '^BUTTON ')" -eq "$_b" ] &&
		    [ "$(lines_matching "$PWORK/lock.log" '^BUTTON ')" -gt 0 ]; then
			pass "a click while locked reaches the lock, not the window"
		else
			echo "    window buttons: $_b -> $(lines_matching \
			    "$PWORK/app.log" '^BUTTON '), lock buttons:" \
			    "$(lines_matching "$PWORK/lock.log" '^BUTTON ')"
			fail "a click while locked reaches the lock, not the window"
		fi

		_a=$(lines_matching "$PWORK/app.log" '^AXIS ')
		penv "$WLRCTL" pointer scroll 5 0 || true
		_i=0
		while [ "$_i" -lt 50 ]; do
			[ "$(lines_matching "$PWORK/lock.log" '^AXIS ')" -gt 0 ] &&
			    break
			[ "$(lines_matching "$PWORK/app.log" '^AXIS ')" -gt "$_a" ] &&
			    break
			_i=$((_i + 1))
			sleep 0.1
		done
		if [ "$(lines_matching "$PWORK/app.log" '^AXIS ')" -eq "$_a" ] &&
		    [ "$(lines_matching "$PWORK/lock.log" '^AXIS ')" -gt 0 ]; then
			pass "a scroll while locked reaches the lock, not the window"
		else
			echo "    window axes: $_a -> $(lines_matching \
			    "$PWORK/app.log" '^AXIS '), lock axes:" \
			    "$(lines_matching "$PWORK/lock.log" '^AXIS ')"
			fail "a scroll while locked reaches the lock, not the window"
		fi

		# Unlocked, the window has the pointer back without a move.
		wait_log '^UNLOCKED' "$PWORK/lock.log" 150 || true
		_b=$(lines_matching "$PWORK/app.log" '^BUTTON ')
		penv "$WLRCTL" pointer click left || true
		if grep -q '^UNLOCKED' "$PWORK/lock.log" &&
		    wait_lines_above "$PWORK/app.log" '^BUTTON ' "$_b" 50; then
			pass "after the unlock a click reaches the window, unmoved"
		else
			sed 's/^/    /' "$PWORK/lock.log" | tail -4
			fail "after the unlock a click reaches the window, unmoved"
		fi
	fi
	leg_stop "$PLOCK" "$PAPP" "$PWM"
	rm -rf "$PWORK"
fi

# ── Test 9j: a menu open when the lock comes up gives up the seat ────
#
# An open menu grabs the seat, and under that grab wlroots keeps the
# keyboard on the menu whatever the compositor says: clearing focus,
# entering the lock surface, both are ignored by design.  A menu left
# open when the screen locked kept every key typed at the lock screen,
# the password included, and the lock surface never got the pointer.
# The lock has to end the grab: the menu is told it is done, the keys
# go to the lock screen, and the pointer with them.
echo ""
echo "--- test 9j: a menu open when the lock comes up gives up the seat ---"

if [ -z "$WLRCTL" ] || [ -z "$WTYPE" ] || [ ! -x "$TESTAPP" ] ||
    [ ! -x "$LOCK_CLIENT" ]; then
	skip_note "need wlrctl, wtype, wl_testapp and wl_lock_client" 5
else
	MWORK=$(mktemp -d /tmp/swmmenu.XXXXXX)
	leg_dir "$MWORK"
	leg_conf "$MWORK"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$MWORK" \
	"$SWM_WL" -f "$MWORK/swm.conf" > "$MWORK/wm.log" 2>&1 &
	MWM=$!
	leg_started "$MWM"
	MAPP=""
	MLOCK=""
	menv() {
		env -u DISPLAY WAYLAND_DISPLAY="$MSOCK" \
		    XDG_RUNTIME_DIR="$MWORK" "$@" 2>> "$MWORK/wm.log"
	}
	MSOCK=$(wl_socket "$MWORK/wm.log" "$MWORK" 100) || true
	if [ -z "$MSOCK" ]; then
		tail -5 "$MWORK/wm.log" | sed 's/^/    /'
		fail "an open menu holds the keyboard before the lock"
		fail "the session locks with the menu open"
		fail "the lock ends the menu's grab"
		fail "a key typed at the lock reaches the lock, not the menu"
		fail "the lock surface gets the pointer with a menu open"
	else
		mkfifo "$MWORK/cmd"
		exec 7<> "$MWORK/cmd"
		# An app_id with an escape in it: the log must show it as text.
		leg_spawn "$MWORK" "$MSOCK" \
		    "$TESTAPP" -t menu -a "$(printf 'menu\033[2J')" \
		    -c 336699 -d 60000 \
		    < "$MWORK/cmd" > "$MWORK/app.log" &
		MAPP=$!
		leg_started "$MAPP"
		wait_log '^FOCUS_IN' "$MWORK/app.log" 50 || true
		menv "$WLRCTL" pointer move -9000 -9000 || true
		menv "$WLRCTL" pointer move 640 400 || true
		menv "$WLRCTL" pointer click left || true
		wait_log '^BUTTON' "$MWORK/app.log" 50 || true
		echo popup >&7
		wait_log '^POPUP_MAPPED' "$MWORK/app.log" 50 || true

		_k=$(lines_matching "$MWORK/app.log" '^KEY press')
		menv "$WTYPE" -k x || true
		if grep -q '^POPUP_MAPPED' "$MWORK/app.log" &&
		    wait_lines_above "$MWORK/app.log" '^KEY press' "$_k" 50; then
			pass "an open menu holds the keyboard before the lock"
		else
			grep -v COMMITTED "$MWORK/app.log" | sed 's/^/    /' |
			    tail -6
			fail "an open menu holds the keyboard before the lock"
		fi

		leg_spawn "$MWORK" "$MSOCK" \
		    "$LOCK_CLIENT" -d 8000 > "$MWORK/lock.log" &
		MLOCK=$!
		leg_started "$MLOCK"
		if wait_log '^LOCKED' "$MWORK/lock.log" 100; then
			pass "the session locks with the menu open"
		else
			fail "the session locks with the menu open"
		fi
		# Told, and said: the compositor names the grab it ended, the
		# window's app_id escaped, and no raw ESC reaches its log.
		if wait_log '^POPUP_DONE' "$MWORK/app.log" 50 &&
		    grep -qE 'lock coming up: ending a seat grab held by menu\\x1b\[2J \(pid [1-9][0-9]*\)' \
		    "$MWORK/wm.log" &&
		    ! grep -q "$(printf '\033')" "$MWORK/wm.log"; then
			pass "the lock ends the menu's grab"
		else
			grep 'seat grab' "$MWORK/wm.log" | sed 's/^/    /'
			fail "the lock ends the menu's grab"
		fi

		# Either the lock screen hears the key or the menu does.
		_k=$(lines_matching "$MWORK/app.log" '^KEY press')
		_l=$(lines_matching "$MWORK/lock.log" '^KEY ')
		menv "$WTYPE" -k y || true
		_i=0
		while [ "$_i" -lt 50 ]; do
			[ "$(lines_matching "$MWORK/lock.log" '^KEY ')" -gt \
			    "$_l" ] && break
			[ "$(lines_matching "$MWORK/app.log" '^KEY press')" \
			    -gt "$_k" ] && break
			_i=$((_i + 1))
			sleep 0.1
		done
		if [ "$(lines_matching "$MWORK/app.log" '^KEY press')" \
		    -eq "$_k" ] &&
		    [ "$(lines_matching "$MWORK/lock.log" '^KEY ')" -gt "$_l" ]
		then
			pass "a key typed at the lock reaches the lock, not the menu"
		else
			echo "    menu keys: $_k -> $(lines_matching \
			    "$MWORK/app.log" '^KEY press'), lock keys: $_l ->" \
			    "$(lines_matching "$MWORK/lock.log" '^KEY ')"
			fail "a key typed at the lock reaches the lock, not the menu"
		fi
		if wait_log '^PTR_ENTER' "$MWORK/lock.log" 50; then
			pass "the lock surface gets the pointer with a menu open"
		else
			fail "the lock surface gets the pointer with a menu open"
		fi
		exec 7>&-
	fi
	leg_stop "$MLOCK" "$MAPP" "$MWM"
	rm -rf "$MWORK"
fi

# ── Test 9k: the lock draws no window's cursor ──────────────────────
#
# A window sets the cursor's image whenever it has the pointer, and
# the image is drawn over everything, the lock included.  With the
# pointer's focus left on it, a window could draw over the lock screen
# until the pointer moved.  A window with a magenta cursor proves the
# image is on the screen before the lock; once locked, the window asks
# for it again, and there is still no magenta.
echo ""
echo "--- test 9k: the lock draws no window's cursor ---"

if [ -z "$WLRCTL" ] || [ -z "$GRIM" ] || [ ! -x "$TESTAPP" ] ||
    [ ! -x "$LOCK_CLIENT" ] || [ ! -x "$PPM_REGION" ]; then
	skip_note "need wlrctl, grim, ppm_region, wl_testapp, wl_lock_client" 2
else
	KWORK=$(mktemp -d /tmp/swmcur.XXXXXX)
	leg_dir "$KWORK"
	leg_conf "$KWORK"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$KWORK" \
	"$SWM_WL" -f "$KWORK/swm.conf" > "$KWORK/wm.log" 2>&1 &
	KWM=$!
	leg_started "$KWM"
	KAPP=""
	KLOCK=""
	kenv() {
		env -u DISPLAY WAYLAND_DISPLAY="$KSOCK" \
		    XDG_RUNTIME_DIR="$KWORK" "$@" 2>> "$KWORK/wm.log"
	}
	KSOCK=$(wl_socket "$KWORK/wm.log" "$KWORK" 100) || true
	if [ -z "$KSOCK" ]; then
		fail "a window's own cursor is drawn over it"
		fail "under the lock, no window's cursor is drawn"
	else
		mkfifo "$KWORK/cmd"
		exec 6<> "$KWORK/cmd"
		leg_spawn "$KWORK" "$KSOCK" \
		    "$TESTAPP" -t cur -c 336699 -C ff00ff -d 60000 \
		    < "$KWORK/cmd" > "$KWORK/app.log" &
		KAPP=$!
		leg_started "$KAPP"
		wait_log '^FOCUS_IN' "$KWORK/app.log" 50 || true
		kenv "$WLRCTL" pointer move -9000 -9000 || true
		kenv "$WLRCTL" pointer move 640 400 || true
		wait_log '^POINTER_ENTER' "$KWORK/app.log" 50 || true

		# The cursor's hotspot is its top left: the square is below
		# and to the right of the pointer.
		_seen=0
		_i=0
		while [ "$_i" -lt 30 ]; do
			kenv "$GRIM" -c -t ppm "$KWORK/before.ppm" || true
			"$PPM_REGION" -c ff00ff "$KWORK/before.ppm" \
			    644 404 660 420 90 > /dev/null 2>&1 &&
			    _seen=1 && break
			_i=$((_i + 1))
			sleep 0.1
		done
		if [ "$_seen" -eq 1 ]; then
			pass "a window's own cursor is drawn over it"
		else
			fail "a window's own cursor is drawn over it"
		fi

		leg_spawn "$KWORK" "$KSOCK" \
		    "$LOCK_CLIENT" -d 8000 > "$KWORK/lock.log" &
		KLOCK=$!
		leg_started "$KLOCK"
		wait_log '^LOCKED' "$KWORK/lock.log" 100 || true
		echo cursor >&6
		wait_log '^OK cursor' "$KWORK/app.log" 50 || true
		# The lock surface's own pixels are there: then the shot
		# shows what the lock shows.
		_gone=0
		_i=0
		while [ "$_i" -lt 30 ]; do
			kenv "$GRIM" -c -t ppm "$KWORK/after.ppm" || true
			if "$PPM_REGION" -c 202040 "$KWORK/after.ppm" \
			    100 100 200 200 90 > /dev/null 2>&1; then
				# Exit 1 is "outside": under 1% magenta.  In
				# a test, so set -e lets it fail; elif reads
				# its status.
				if "$PPM_REGION" -c ff00ff "$KWORK/after.ppm" \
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
		if grep -q '^LOCKED' "$KWORK/lock.log" &&
		    grep -q '^OK cursor' "$KWORK/app.log" &&
		    [ "$_gone" -eq 1 ]; then
			pass "under the lock, no window's cursor is drawn"
		else
			"$PPM_REGION" -c ff00ff "$KWORK/after.ppm" \
			    644 404 660 420 2>&1 | sed 's/^/    /'
			fail "under the lock, no window's cursor is drawn"
		fi
		exec 6>&-
	fi
	leg_stop "$KLOCK" "$KAPP" "$KWM"
	rm -rf "$KWORK"
fi

# ── Test 9s: a cursor shape a window asks for is drawn ──────────────
#
# Firefox hides the pointer while one types (set_cursor with no
# surface) and shows it again by name (cursor-shape-v1 set_shape).  A
# shape asked for was dropped: the pointer stayed hidden until it left
# every window.  Hidden, the window's own color fills the square below
# the pointer; once a shape is asked for, the theme's arrow is in it.
echo ""
echo "--- test 9s: a cursor shape a window asks for is drawn ---"

if [ -z "$WLRCTL" ] || [ -z "$GRIM" ] || [ ! -x "$TESTAPP" ] ||
    [ ! -x "$PPM_REGION" ]; then
	skip_note "need wlrctl, grim, ppm_region, wl_testapp" 2
else
	SWORK=$(mktemp -d "${TMPDIR:-/tmp}/swmshape.XXXXXX")
	leg_dir "$SWORK"
	leg_conf "$SWORK"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$SWORK" \
	"$SWM_WL" -f "$SWORK/swm.conf" > "$SWORK/wm.log" 2>&1 &
	SWM=$!
	leg_started "$SWM"
	SAPP=""
	senv() {
		env -u DISPLAY WAYLAND_DISPLAY="$SSOCK" \
		    XDG_RUNTIME_DIR="$SWORK" "$@" 2>> "$SWORK/wm.log"
	}
	# Exit 0 when the square below the pointer is in [$1, $2] percent
	# the window's color, within 3 s.
	shape_shot() {
		_i=0
		while [ "$_i" -lt 30 ]; do
			senv "$GRIM" -c -t ppm "$SWORK/shot.ppm" || true
			"$PPM_REGION" -c 336699 "$SWORK/shot.ppm" \
			    640 400 660 420 "$1" "$2" > /dev/null 2>&1 &&
			    return 0
			_i=$((_i + 1))
			sleep 0.1
		done
		return 1
	}
	SSOCK=$(wl_socket "$SWORK/wm.log" "$SWORK" 100) || true
	if [ -z "$SSOCK" ]; then
		fail "a hidden cursor is not drawn"
		fail "a cursor shape a window asks for is drawn"
	else
		mkfifo "$SWORK/cmd"
		exec 6<> "$SWORK/cmd"
		leg_spawn "$SWORK" "$SSOCK" \
		    "$TESTAPP" -t shape -c 336699 -p solid -d 60000 \
		    < "$SWORK/cmd" > "$SWORK/app.log" &
		SAPP=$!
		leg_started "$SAPP"
		wait_log '^FOCUS_IN' "$SWORK/app.log" 50 || true
		senv "$WLRCTL" pointer move -9000 -9000 || true
		senv "$WLRCTL" pointer move 640 400 || true
		wait_log '^POINTER_ENTER' "$SWORK/app.log" 50 || true

		echo hide >&6
		wait_log '^OK hide' "$SWORK/app.log" 50 || true
		if grep -q '^OK hide' "$SWORK/app.log" && shape_shot 99 100
		then
			pass "a hidden cursor is not drawn"
		else
			fail "a hidden cursor is not drawn"
		fi

		echo shape default >&6
		wait_log '^OK shape' "$SWORK/app.log" 50 || true
		if grep -q '^OK shape' "$SWORK/app.log" && shape_shot 1 95
		then
			pass "a cursor shape a window asks for is drawn"
		else
			"$PPM_REGION" -c 336699 "$SWORK/shot.ppm" \
			    640 400 660 420 2>&1 | sed 's/^/    /'
			fail "a cursor shape a window asks for is drawn"
		fi
		exec 6>&-
	fi
	leg_stop "$SAPP" "$SWM"
	rm -rf "$SWORK"
fi

# ── Test 9r: started locked, black until a locker unlocks ───────────
#
# byol's boot the TPM opened starts its compositor with SWM_LOCKED=1:
# no one typed a password, so nothing may be
# drawn but black until a lock client takes the lock and unlocks.  A
# window maps meanwhile; its color must not show until the unlock, and
# then must.
echo ""
echo "--- test 9r: started locked: black until a locker unlocks ---"

if [ -z "$GRIM" ] || [ ! -x "$TESTAPP" ] || [ ! -x "$LOCK_CLIENT" ] ||
    [ ! -x "$PPM_REGION" ]; then
	skip_note "need grim, ppm_region, wl_testapp and wl_lock_client" 3
else
	SWORK=$(mktemp -d /tmp/swmslk.XXXXXX)
	leg_dir "$SWORK"
	leg_conf "$SWORK"
	SWM_LOCKED=1 \
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$SWORK" \
	"$SWM_WL" -f "$SWORK/swm.conf" > "$SWORK/wm.log" 2>&1 &
	SWM=$!
	leg_started "$SWM"
	SAPP=""
	senv() {
		env -u DISPLAY WAYLAND_DISPLAY="$SSOCK" \
		    XDG_RUNTIME_DIR="$SWORK" "$@" 2>> "$SWORK/wm.log"
	}
	SSOCK=$(wl_socket "$SWORK/wm.log" "$SWORK" 100) || true
	if [ -z "$SSOCK" ]; then
		fail "started locked: a window behind it never shows"
		fail "started locked: a locker takes the lock and unlocks"
		fail "started locked: after the unlock the window shows"
	else
		leg_spawn "$SWORK" "$SSOCK" \
		    "$TESTAPP" -t slk -c 336699 -d 30000 \
		    > "$SWORK/app.log" &
		SAPP=$!
		leg_started "$SAPP"
		wait_log '^MAPPED\|^CONFIGURED\|^FOCUS' "$SWORK/app.log" 50 ||
		    true
		sleep 0.5
		# Locked: no pixel of the window, black where it is.
		senv "$GRIM" -c -t ppm "$SWORK/locked.ppm" || true
		if grep -q 'locked from the start' "$SWORK/wm.log" &&
		    "$PPM_REGION" -c 000000 "$SWORK/locked.ppm" \
		    100 100 1180 700 99 > /dev/null 2>&1; then
			pass "started locked: a window behind it never shows"
		else
			"$PPM_REGION" -c 336699 "$SWORK/locked.ppm" \
			    100 100 1180 700 2>&1 | sed 's/^/    /'
			fail "started locked: a window behind it never shows"
		fi
		senv timeout 20 "$LOCK_CLIENT" -u -d 1000 \
		    > "$SWORK/lock.log" 2>&1 || true
		if grep -q '^LOCKED' "$SWORK/lock.log" &&
		    grep -q '^UNLOCKED' "$SWORK/lock.log" &&
		    ! grep -q '^FINISHED' "$SWORK/lock.log"; then
			pass "started locked: a locker takes the lock and unlocks"
		else
			sed 's/^/    /' "$SWORK/lock.log" | tail -4
			fail "started locked: a locker takes the lock and unlocks"
		fi
		_seen=0
		_i=0
		while [ "$_i" -lt 30 ]; do
			senv "$GRIM" -c -t ppm "$SWORK/open.ppm" || true
			# The test window is half its color, half a darker
			# shade of it.
			"$PPM_REGION" -c 336699 "$SWORK/open.ppm" \
			    100 100 1180 700 25 > /dev/null 2>&1 &&
			    _seen=1 && break
			_i=$((_i + 1))
			sleep 0.1
		done
		if [ "$_seen" -eq 1 ]; then
			pass "started locked: after the unlock the window shows"
		else
			fail "started locked: after the unlock the window shows"
		fi
	fi
	leg_stop "$SAPP" "$SWM"
	rm -rf "$SWORK"
fi

# ── Test 9l: a menu opened under the lock does not keep the seat ────
#
# A window hidden by the lock can still open a menu that grabs the
# seat: wlroots does not check the grab's serial.  Under the grab the
# lock surface's keyboard enter is ignored, the lock screen cannot be
# typed into, and the user is locked out.  The lock takes the seat in
# two places, each ending the grabs first, and each has a leg:
#   map       a keyboard is there all along; a slow locker (-w) draws
#             after the menu opened, and its map takes the keyboard;
#   keyboard  the lock is drawn with no keyboard at all; the menu opens,
#             then the first keyboard arrives and is given to the lock.
echo ""
echo "--- test 9l: a menu opened under the lock does not keep the seat ---"

# grab_leg map|keyboard.  Every step waits on the event before it: the
# lock client draws when told (-w), the keyboard types when told
# (wl_vkbd), and each says so.
grab_leg() {
	_how="$1"
	GWORK=$(mktemp -d /tmp/swmgrab.XXXXXX)
	leg_dir "$GWORK"
	leg_conf "$GWORK"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$GWORK" \
	"$SWM_WL" -f "$GWORK/swm.conf" > "$GWORK/wm.log" 2>&1 &
	GWM=$!
	leg_started "$GWM"
	GAPP=""
	GLOCK=""
	GKBD=""
	GSOCK=$(wl_socket "$GWORK/wm.log" "$GWORK" 100) || true
	if [ -z "$GSOCK" ]; then
		tail -5 "$GWORK/wm.log" | sed 's/^/    /'
		fail "$_how: the session locks"
		fail "$_how: a hidden window opens a menu under the lock"
		fail "$_how: the lock screen takes a key"
		fail "$_how: the menu is told it is done"
		leg_stop "$GWM"
		rm -rf "$GWORK"
		return
	fi
	genv() {
		env -u DISPLAY WAYLAND_DISPLAY="$GSOCK" \
		    XDG_RUNTIME_DIR="$GWORK" "$@" 2>> "$GWORK/wm.log"
	}
	mkfifo "$GWORK/app.cmd" "$GWORK/lock.cmd" "$GWORK/kbd.cmd"
	exec 5<> "$GWORK/app.cmd"
	exec 3<> "$GWORK/lock.cmd"
	exec 4<> "$GWORK/kbd.cmd"
	leg_spawn "$GWORK" "$GSOCK" "$TESTAPP" -t hidden -c 336699 -d 60000 \
	    < "$GWORK/app.cmd" > "$GWORK/app.log" &
	GAPP=$!
	leg_started "$GAPP"
	wait_log '^MAPPED' "$GWORK/app.log" 50 || true
	genv "$WLRCTL" pointer move -9000 -9000 || true
	genv "$WLRCTL" pointer move 640 400 || true
	genv "$WLRCTL" pointer click left || true
	wait_log '^BUTTON' "$GWORK/app.log" 50 || true

	# map: the keyboard is there before the lock and stays.
	if [ "$_how" = map ]; then
		leg_spawn "$GWORK" "$GSOCK" \
		    "$VKBD" < "$GWORK/kbd.cmd" > "$GWORK/kbd.log" &
		GKBD=$!
		leg_started "$GKBD"
		wait_log '^READY' "$GWORK/kbd.log" 50 || true
		leg_spawn "$GWORK" "$GSOCK" \
		    "$LOCK_CLIENT" -w -d 30000 < "$GWORK/lock.cmd" \
		    > "$GWORK/lock.log" &
	else
		leg_spawn "$GWORK" "$GSOCK" \
		    "$LOCK_CLIENT" -d 30000 < "$GWORK/lock.cmd" \
		    > "$GWORK/lock.log" &
	fi
	GLOCK=$!
	leg_started "$GLOCK"
	# map: locked, not yet drawn.  keyboard: locked and drawn.
	_ok=0
	if [ "$_how" = map ]; then
		if wait_log '^LOCKED' "$GWORK/lock.log" 100 &&
		    ! grep -q '^DRAWN' "$GWORK/lock.log"; then
			_ok=1
		fi
	elif wait_log '^DRAWN' "$GWORK/lock.log" 100 &&
	    grep -q '^LOCKED' "$GWORK/lock.log"; then
		_ok=1
	fi
	if [ "$_ok" -eq 1 ]; then
		pass "$_how: the session locks"
	else
		sed 's/^/    /' "$GWORK/lock.log" | tail -4
		fail "$_how: the session locks"
	fi

	echo popup >&5
	if wait_log '^POPUP_MAPPED' "$GWORK/app.log" 50 &&
	    { [ "$_how" = keyboard ] ||
	    ! grep -q '^DRAWN' "$GWORK/lock.log"; }; then
		pass "$_how: a hidden window opens a menu under the lock"
	else
		grep -v COMMITTED "$GWORK/app.log" | sed 's/^/    /' | tail -4
		fail "$_how: a hidden window opens a menu under the lock"
	fi

	if [ "$_how" = map ]; then
		# The lock surface maps now, after the menu.
		echo draw >&3
		wait_log '^DRAWN' "$GWORK/lock.log" 100 || true
	else
		# The first keyboard the compositor sees, after the menu.
		leg_spawn "$GWORK" "$GSOCK" \
		    "$VKBD" < "$GWORK/kbd.cmd" > "$GWORK/kbd.log" &
		GKBD=$!
		leg_started "$GKBD"
		wait_log '^READY' "$GWORK/kbd.log" 50 || true
	fi
	echo "key z" >&4
	if wait_log '^SENT z' "$GWORK/kbd.log" 50 &&
	    wait_lines_above "$GWORK/lock.log" '^KEY ' 0 50; then
		pass "$_how: the lock screen takes a key"
	else
		sed 's/^/    /' "$GWORK/lock.log" | tail -4
		fail "$_how: the lock screen takes a key"
	fi
	# Told, and said, at the site that took the seat.
	if [ "$_how" = map ]; then
		_site='surface mapped on HEADLESS-1'
	else
		_site='keyboard added'
	fi
	if wait_log '^POPUP_DONE' "$GWORK/app.log" 50 &&
	    grep -qE "lock $_site: ending a seat grab held by .* \(pid [1-9][0-9]*\)" \
	    "$GWORK/wm.log"; then
		pass "$_how: the menu is told it is done"
	else
		grep 'seat grab' "$GWORK/wm.log" | sed 's/^/    /'
		fail "$_how: the menu is told it is done"
	fi
	exec 3>&- 4>&- 5>&-
	leg_stop "$GKBD" "$GLOCK" "$GAPP" "$GWM"
	rm -rf "$GWORK"
}

if [ -z "$WLRCTL" ] || [ ! -x "$VKBD" ] || [ ! -x "$TESTAPP" ] ||
    [ ! -x "$LOCK_CLIENT" ]; then
	skip_note "need wlrctl, wl_vkbd, wl_testapp and wl_lock_client" 8
else
	grab_leg map
	grab_leg keyboard
fi

# ── Test 9n: an X tooltip closing under the lock takes no keyboard ──
#
# When an override-redirect window (an X tooltip, an X menu) unmapped,
# the keyboard went back to the window that had it before, locked or
# not: any X client could map and unmap one under an ext-session-lock
# and the keys typed at the lock screen, the password, went to its own
# window.  An X window takes keys before the lock; once locked it maps
# and unmaps a tooltip, and the next key must reach the lock screen.
echo ""
echo "--- test 9n: an X tooltip closing under the lock takes no keyboard ---"

if [ ! -x "$XCLIENT" ] || [ ! -x "$VKBD" ] || [ ! -x "$LOCK_CLIENT" ] ||
    ! command -v Xwayland > /dev/null 2>&1; then
	skip_note "need Xwayland, x11_test_client, wl_vkbd, wl_lock_client" 4
else
	XWORK=$(mktemp -d /tmp/swmxor.XXXXXX)
	leg_dir "$XWORK"
	leg_conf "$XWORK"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$XWORK" \
	"$SWM_WL" -f "$XWORK/swm.conf" > "$XWORK/wm.log" 2>&1 &
	XWM=$!
	leg_started "$XWM"
	XAPP=""
	XLOCK=""
	XKBD=""
	XDISP=""
	XSOCK=$(wl_socket "$XWORK/wm.log" "$XWORK" 100) || true
	wait_log 'XWayland ready on :' "$XWORK/wm.log" 100 &&
	    XDISP=$(sed -n 's/.*XWayland ready on \(:[0-9]*\).*/\1/p' \
	    "$XWORK/wm.log" | head -1)
	if [ -z "$XSOCK" ] || [ -z "$XDISP" ]; then
		tail -5 "$XWORK/wm.log" | sed 's/^/    /'
		fail "an X window takes keys before the lock"
		fail "the session locks over the X window"
		fail "the X window maps and unmaps a tooltip under the lock"
		fail "after the tooltip a key reaches the lock, not the X window"
	else
		mkfifo "$XWORK/app.cmd" "$XWORK/kbd.cmd"
		exec 3<> "$XWORK/app.cmd"
		exec 4<> "$XWORK/kbd.cmd"
		leg_spawn "$XWORK" "$XSOCK" env DISPLAY="$XDISP" \
		    "$XCLIENT" -I -t behind -d 60000 \
		    < "$XWORK/app.cmd" > "$XWORK/app.log" &
		XAPP=$!
		leg_started "$XAPP"
		leg_spawn "$XWORK" "$XSOCK" \
		    "$VKBD" < "$XWORK/kbd.cmd" > "$XWORK/kbd.log" &
		XKBD=$!
		leg_started "$XKBD"
		wait_log '^READY' "$XWORK/kbd.log" 50 || true
		wait_log '^FOCUS_IN main' "$XWORK/app.log" 100 || true

		_k=$(lines_matching "$XWORK/app.log" '^KEY ')
		echo "key a" >&4
		if wait_log '^SENT a' "$XWORK/kbd.log" 50 &&
		    wait_lines_above "$XWORK/app.log" '^KEY ' "$_k" 50; then
			pass "an X window takes keys before the lock"
		else
			sed 's/^/    /' "$XWORK/app.log" | tail -4
			fail "an X window takes keys before the lock"
		fi

		leg_spawn "$XWORK" "$XSOCK" \
		    "$LOCK_CLIENT" -d 30000 > "$XWORK/lock.log" &
		XLOCK=$!
		leg_started "$XLOCK"
		if wait_log '^DRAWN' "$XWORK/lock.log" 100 &&
		    wait_log '^KBD_ENTER' "$XWORK/lock.log" 50; then
			pass "the session locks over the X window"
		else
			sed 's/^/    /' "$XWORK/lock.log" | tail -4
			fail "the session locks over the X window"
		fi

		echo or_map >&3
		wait_log '^OR_MAPPED' "$XWORK/app.log" 50 || true
		echo or_unmap >&3
		if wait_log '^OR_UNMAPPED' "$XWORK/app.log" 50; then
			pass "the X window maps and unmaps a tooltip under the lock"
		else
			sed 's/^/    /' "$XWORK/app.log" | tail -4
			fail "the X window maps and unmaps a tooltip under the lock"
		fi

		# The unmap and the key come on two connections, so nothing
		# orders one after the other; the unmap is sent first, and a
		# compositor without the gate would have to leave its X
		# connection unread past the poll's margin to pass this.
		_k=$(lines_matching "$XWORK/app.log" '^KEY ')
		_l=$(lines_matching "$XWORK/lock.log" '^KEY ')
		echo "key b" >&4
		if wait_log '^SENT b' "$XWORK/kbd.log" 50 &&
		    wait_lines_above "$XWORK/lock.log" '^KEY ' "$_l" 50 &&
		    [ "$(lines_matching "$XWORK/app.log" '^KEY ')" -eq "$_k" ]
		then
			pass "after the tooltip a key reaches the lock, not the X window"
		else
			echo "    X keys: $_k -> $(lines_matching \
			    "$XWORK/app.log" '^KEY '), lock keys: $_l ->" \
			    "$(lines_matching "$XWORK/lock.log" '^KEY ')"
			fail "after the tooltip a key reaches the lock, not the X window"
		fi
		exec 3>&- 4>&-
	fi
	leg_stop "$XKBD" "$XLOCK" "$XAPP" "$XWM"
	rm -rf "$XWORK"
fi

# ── Test 9o: the lock names the menu that is left, not one gone ─────
#
# wlroots keeps one grab per seat and names it after the last client to
# grab; when that client's menu goes while another's stays, the grab
# keeps its pointer to a client that may be freed.  The lock's grab line
# read the owner through it.  Two windows open menus, the second leaves;
# the lock must name the first, by its own pid.
echo ""
echo "--- test 9o: the lock names the menu that is left, not one gone ---"

if [ ! -x "$TESTAPP" ] || [ ! -x "$LOCK_CLIENT" ]; then
	skip_note "need wl_testapp and wl_lock_client" 2
else
	OWORK2=$(mktemp -d /tmp/swmtwo.XXXXXX)
	leg_dir "$OWORK2"
	leg_conf "$OWORK2"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$OWORK2" \
	"$SWM_WL" -f "$OWORK2/swm.conf" > "$OWORK2/wm.log" 2>&1 &
	TWM=$!
	leg_started "$TWM"
	TAPA=""
	TAPB=""
	TLOCK=""
	TSOCK=$(wl_socket "$OWORK2/wm.log" "$OWORK2" 100) || true
	if [ -z "$TSOCK" ]; then
		tail -5 "$OWORK2/wm.log" | sed 's/^/    /'
		fail "two windows open menus and the second leaves"
		fail "the lock names the menu left, by its own pid"
	else
		mkfifo "$OWORK2/a.cmd" "$OWORK2/b.cmd"
		exec 3<> "$OWORK2/a.cmd"
		exec 4<> "$OWORK2/b.cmd"
		leg_spawn "$OWORK2" "$TSOCK" \
		    "$TESTAPP" -t first -a menu-a -d 60000 \
		    < "$OWORK2/a.cmd" > "$OWORK2/a.log" &
		TAPA=$!
		leg_started "$TAPA"
		leg_spawn "$OWORK2" "$TSOCK" \
		    "$TESTAPP" -t second -a menu-b -d 60000 \
		    < "$OWORK2/b.cmd" > "$OWORK2/b.log" &
		TAPB=$!
		leg_started "$TAPB"
		wait_log '^MAPPED' "$OWORK2/a.log" 50 || true
		wait_log '^MAPPED' "$OWORK2/b.log" 50 || true

		echo popup >&3
		wait_log '^POPUP_MAPPED' "$OWORK2/a.log" 50 || true
		echo popup >&4
		wait_log '^POPUP_MAPPED' "$OWORK2/b.log" 50 || true
		echo quit >&4
		_gone=0
		_i=0
		while [ "$_i" -lt 50 ]; do
			kill -0 "$TAPB" 2> /dev/null || { _gone=1; break; }
			_i=$((_i + 1))
			sleep 0.1
		done
		leg_stop "$TAPB"
		TAPB=""
		if grep -q '^POPUP_MAPPED' "$OWORK2/a.log" &&
		    grep -q '^POPUP_MAPPED' "$OWORK2/b.log" &&
		    ! grep -q '^POPUP_DONE' "$OWORK2/a.log" &&
		    [ "$_gone" -eq 1 ]; then
			pass "two windows open menus and the second leaves"
		else
			grep -v COMMITTED "$OWORK2/a.log" "$OWORK2/b.log" |
			    sed 's/^/    /' | tail -8
			fail "two windows open menus and the second leaves"
		fi

		leg_spawn "$OWORK2" "$TSOCK" \
		    "$LOCK_CLIENT" -d 10000 > "$OWORK2/lock.log" &
		TLOCK=$!
		leg_started "$TLOCK"
		wait_log '^LOCKED' "$OWORK2/lock.log" 100 || true
		if wait_log '^POPUP_DONE' "$OWORK2/a.log" 50 &&
		    grep -q "lock coming up: ending a seat grab held by menu-a (pid $TAPA)" \
		    "$OWORK2/wm.log" &&
		    kill -0 "$TWM" 2> /dev/null; then
			pass "the lock names the menu left, by its own pid"
		else
			echo "    first window's pid: $TAPA"
			grep 'seat grab\|Assertion\|Segmentation' \
			    "$OWORK2/wm.log" | sed 's/^/    /'
			fail "the lock names the menu left, by its own pid"
		fi
		exec 3>&- 4>&-
	fi
	leg_stop "$TLOCK" "$TAPB" "$TAPA" "$TWM"
	rm -rf "$OWORK2"
fi

# ── Test 9e: a session's menu renders where a menu has to ───────────
#
# A layer surface says which zwlr_layer_shell_v1 layer it wants, and
# the compositor parents a session's into the scene tree that layer
# names — the same tree a native layer surface of that layer gets.
# OVERLAY is above the bar.  A menu drawn under the bar is a menu you
# cannot read, and no log line says so: only the pixels do.  So the
# bar is on here, and the strip this reads is inside both.
echo ""
echo "--- test 9e: a session's OVERLAY layer renders above the bar ---"

if [ -z "$GRIM" ]; then
	skip_note "no pixel capture available" 1
else
	OWORK=$(mktemp -d /tmp/swmovl.XXXXXX)
	cat > "$OWORK/swm.conf" <<EOF
bar_enabled		= 1
session_default		= host
bar_font		= Terminus (TTF):pixelsize=22:antialias=false
session_isolation[ovl]	= none
session_daemon[ovl]	= $SCROTWMD
workspace_session[1]	= ovl
EOF
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$OWORK" \
	"$SWM_WL" -f "$OWORK/swm.conf" > "$OWORK/wm.log" 2>&1 &
	OWM=$!

	_i=0
	OSOCK=""
	OHOST=""
	while [ $_i -lt 100 ]; do
		OSOCK=$(sed -n 's/.*wayland socket: //p' "$OWORK/wm.log" |
		    head -1)
		OHOST=$(sed -n \
		    's/.*Running on Wayland display \(.*\)$/\1/p' \
		    "$OWORK/wm.log" | head -1)
		[ -n "$OSOCK" ] && [ -n "$OHOST" ] &&
		    [ -S "$OWORK/$OSOCK" ] && break
		OSOCK=""
		sleep 0.1
		_i=$((_i + 1))
	done

	OOVL=""
	if [ -z "$OSOCK" ] || [ -z "$OHOST" ]; then
		tail -5 "$OWORK/wm.log" | sed 's/^/    /'
		fail "the overlay-over-bar compositor did not start"
	else
		# Magenta: nothing the bar draws is close to it.
		env -u DISPLAY WAYLAND_DISPLAY="$OSOCK" \
		    XDG_RUNTIME_DIR="$OWORK" \
		    "$TEST_CLIENT" -l 3 -c ff00ff -d 8000 \
		    > "$OWORK/overlay.log" 2>&1 &
		OOVL=$!
		_i=0
		_made=0
		while [ $_i -lt 100 ]; do
			grep -q 'created (layer .*) on ws 1' \
			    "$OWORK/wm.log" 2> /dev/null && _made=1 && break
			sleep 0.1
			_i=$((_i + 1))
		done
		sleep 1

		env -u DISPLAY WAYLAND_DISPLAY="$OHOST" \
		    XDG_RUNTIME_DIR="$OWORK" \
		    "$GRIM" -t ppm "$OWORK/shot.ppm" \
		    2>> "$OWORK/wm.log" || true
		env -u DISPLAY WAYLAND_DISPLAY="$OHOST" \
		    XDG_RUNTIME_DIR="$OWORK" \
		    "$GRIM" -t png "$SHOTS/e2e_9e_overlay_over_bar.png" \
		    2>> "$OWORK/wm.log" || true

		# Rows 4..20: inside the bar and inside the 28px
		# overlay both.  The overlay owns them or it is under
		# the bar.
		if [ "$_made" -eq 1 ] && [ -s "$OWORK/shot.ppm" ] &&
		    "$PPM_REGION" -c ff00ff "$OWORK/shot.ppm" \
		    4 4 1900 20 90 100 > "$OWORK/ovl.txt" 2>&1; then
			pass "a session's OVERLAY layer surface covers the bar"
		else
			cat "$OWORK/ovl.txt" 2> /dev/null | sed 's/^/    /'
			grep -E 'created \(layer|session' "$OWORK/wm.log" |
			    tail -4 | sed 's/^/    /'
			fail "the session's overlay did not render above the bar"
		fi
	fi
	[ -n "$OOVL" ] && { kill "$OOVL" 2> /dev/null || true
	    wait "$OOVL" 2> /dev/null || true; }
	kill "$OWM" 2> /dev/null || true
	wait "$OWM" 2> /dev/null || true
	rm -rf "$OWORK"
fi

# ── Test 9t: a session's menu maps and is drawn ─────────────────────
#
# An xdg_popup maps only after its configure, and the compositor sends
# it: wlroots sends none of its own.  scrotwmd sent none, so no menu of
# a session's program opened (gvim's, Firefox's, Chromium's).  The menu
# is wl_testapp's, its top right marker green: no green is anywhere
# else in that window's left part.
echo ""
echo "--- test 9t: a session's menu maps and is drawn ---"

if [ -z "$GRIM" ] || [ -z "$WLRCTL" ] || [ ! -x "$TESTAPP" ]; then
	skip_note "need grim, wlrctl and wl_testapp" 2
else
	QWORK=$(mktemp -d)
	leg_dir "$QWORK"
	cat > "$QWORK/swm.conf" <<EOF2
bar_enabled		= 0
wayland_output_width	= 1280
wayland_output_height	= 800
session_isolation[pop]	= none
session_daemon[pop]	= $SCROTWMD
session_default		= pop
EOF2
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$QWORK" \
	"$SWM_WL" -f "$QWORK/swm.conf" > "$QWORK/wm.log" 2>&1 &
	QWM=$!
	leg_started "$QWM"
	qenv() {
		env -u DISPLAY WAYLAND_DISPLAY="$QHOST" \
		    XDG_RUNTIME_DIR="$QWORK" "$@" 2>> "$QWORK/wm.log"
	}
	QHOST=$(wl_socket "$QWORK/wm.log" "$QWORK" 100) || true
	wait_log "wayland socket:" "$QWORK/wm.log" 100 || true
	QSOCK=$(sed -n 's/.*wayland socket: //p' "$QWORK/wm.log" | head -1)
	if [ -z "$QHOST" ] || [ -z "$QSOCK" ]; then
		tail -5 "$QWORK/wm.log" | sed 's/^/    /'
		fail "a session's menu maps"
		fail "a session's menu is drawn"
	else
		mkfifo "$QWORK/cmd"
		exec 8<> "$QWORK/cmd"
		env -u DISPLAY WAYLAND_DISPLAY="$QSOCK" \
		    XDG_RUNTIME_DIR="$QWORK" \
		    "$TESTAPP" -t menu -c 336699 -d 30000 \
		    < "$QWORK/cmd" > "$QWORK/app.log" 2>&1 &
		QAPP=$!
		leg_started "$QAPP"
		wait_log '^CONFIGURED .*tiled' "$QWORK/app.log" 50 || true
		sleep 0.5
		qenv "$WLRCTL" pointer move -9000 -9000 || true
		qenv "$WLRCTL" pointer move 640 400 || true
		qenv "$WLRCTL" pointer click left || true
		wait_log '^BUTTON .* release' "$QWORK/app.log" 50 || true
		echo popup >&8
		if wait_log '^POPUP_MAPPED' "$QWORK/app.log" 50; then
			pass "a session's menu maps"
		else
			grep -v COMMITTED "$QWORK/app.log" | sed 's/^/    /' |
			    tail -4
			fail "a session's menu maps"
		fi
		sleep 1
		qenv "$GRIM" -t ppm "$QWORK/shot.ppm" || true
		qenv "$GRIM" -t png "$SHOTS/e2e_9t_session_menu.png" || true
		if [ -s "$QWORK/shot.ppm" ] &&
		    "$PPM_REGION" -c 00ff00 "$QWORK/shot.ppm" \
		    0 0 1200 790 0.01 100 > "$QWORK/pop.txt" 2>&1; then
			pass "a session's menu is drawn"
		else
			sed 's/^/    /' "$QWORK/pop.txt" 2> /dev/null
			fail "a session's menu is drawn"
		fi
		exec 8>&-
		leg_stop "$QAPP"
	fi
	leg_stop "$QWM"
fi

# ── Test 9u: the keyboard follows the pointer off an open menu ──────
#
# An open menu's grab must not keep the keyboard on its window when
# focus moves (xdg_keyboard_grab_enter does nothing).  The menu
# stays open; the keys go to the window the pointer focused, and back
# to the menu's when the pointer is back.  In a session (scrotwmd sets
# the focus the host gives) and on the host (byol's windows).
echo ""
echo "--- test 9u: the keyboard follows the pointer off an open menu ---"

# menu_leg <socket> <what>: two windows on socket, a menu open in the
# one on the left, the pointer to the right one and back.
menu_leg() {
	_ms="$1"; _mw="$2"
	exec 8<> "$MFWORK/$_mw.a.cmd"
	exec 9<> "$MFWORK/$_mw.b.cmd"
	leg_spawn "$MFWORK" "$_ms" "$TESTAPP" -t first -d 30000 \
	    < "$MFWORK/$_mw.a.cmd" > "$MFWORK/$_mw.a.log" &
	MFA=$!
	leg_started "$MFA"
	wait_log '^CONFIGURED .*tiled' "$MFWORK/$_mw.a.log" 50 || true
	leg_spawn "$MFWORK" "$_ms" "$TESTAPP" -t second -d 30000 \
	    < "$MFWORK/$_mw.b.cmd" > "$MFWORK/$_mw.b.log" &
	MFB=$!
	leg_started "$MFB"
	wait_log '^CONFIGURED .*tiled' "$MFWORK/$_mw.b.log" 50 || true
	sleep 0.5
	mfenv "$WLRCTL" pointer move -9000 -9000 || true
	mfenv "$WLRCTL" pointer move 320 400 || true
	mfenv "$WLRCTL" pointer click left || true
	# The menu's window: the one the click on the left reached.
	if wait_log '^BUTTON .* release' "$MFWORK/$_mw.a.log" 20; then
		_mm=a; _mo=b; echo popup >&8
	else
		_mm=b; _mo=a; echo popup >&9
	fi
	wait_log '^POPUP_MAPPED' "$MFWORK/$_mw.$_mm.log" 50 || true

	_ko=$(lines_matching "$MFWORK/$_mw.$_mo.log" '^KEY press')
	_km=$(lines_matching "$MFWORK/$_mw.$_mm.log" '^KEY press')
	mfenv "$WLRCTL" pointer move 640 0 || true
	wait_log '^FOCUS_IN' "$MFWORK/$_mw.$_mo.log" 50 || true
	mfenv "$WTYPE" -k x || true
	if grep -q '^POPUP_MAPPED' "$MFWORK/$_mw.$_mm.log" &&
	    wait_lines_above "$MFWORK/$_mw.$_mo.log" '^KEY press' "$_ko" 50 &&
	    ! lines_above "$MFWORK/$_mw.$_mm.log" '^KEY press' "$_km"; then
		pass "$_mw: keys reach the window the pointer moved to"
	else
		grep -v COMMITTED "$MFWORK/$_mw.a.log" "$MFWORK/$_mw.b.log" |
		    sed 's/^/    /' | tail -8
		fail "$_mw: keys reach the window the pointer moved to"
	fi
	if grep -q '^POPUP_MAPPED' "$MFWORK/$_mw.$_mm.log" &&
	    ! grep -q '^POPUP_DONE' "$MFWORK/$_mw.$_mm.log"; then
		pass "$_mw: the menu stays open"
	else
		fail "$_mw: the menu stays open"
	fi

	_km=$(lines_matching "$MFWORK/$_mw.$_mm.log" '^KEY press')
	mfenv "$WLRCTL" pointer move -640 0 || true
	sleep 0.5
	mfenv "$WTYPE" -k y || true
	if wait_lines_above "$MFWORK/$_mw.$_mm.log" '^KEY press' "$_km" 50 &&
	    ! grep -q '^POPUP_DONE' "$MFWORK/$_mw.$_mm.log"; then
		pass "$_mw: keys reach the menu's window again"
	else
		grep -v COMMITTED "$MFWORK/$_mw.$_mm.log" | sed 's/^/    /' |
		    tail -6
		fail "$_mw: keys reach the menu's window again"
	fi
	exec 8>&- 9>&-
	leg_stop "$MFA"
	leg_stop "$MFB"
}

if [ -z "$WTYPE" ] || [ -z "$WLRCTL" ] || [ ! -x "$TESTAPP" ]; then
	skip_note "need wtype, wlrctl and wl_testapp" 6
else
	MFWORK=$(mktemp -d)
	leg_dir "$MFWORK"
	cat > "$MFWORK/swm.conf" <<EOF2
bar_enabled		= 0
wayland_output_width	= 1280
wayland_output_height	= 800
session_isolation[pop]	= none
session_daemon[pop]	= $SCROTWMD
session_default		= pop
EOF2
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$MFWORK" \
	"$SWM_WL" -f "$MFWORK/swm.conf" > "$MFWORK/wm.log" 2>&1 &
	MFWM=$!
	leg_started "$MFWM"
	mfenv() {
		env -u DISPLAY WAYLAND_DISPLAY="$MFHOST" \
		    XDG_RUNTIME_DIR="$MFWORK" "$@" 2>> "$MFWORK/wm.log"
	}
	MFHOST=$(wl_socket "$MFWORK/wm.log" "$MFWORK" 100) || true
	wait_log "wayland socket:" "$MFWORK/wm.log" 100 || true
	MFSOCK=$(sed -n 's/.*wayland socket: //p' "$MFWORK/wm.log" | head -1)
	if [ -z "$MFHOST" ] || [ -z "$MFSOCK" ]; then
		tail -5 "$MFWORK/wm.log" | sed 's/^/    /'
		for _mw in session host; do
			fail "$_mw: keys reach the window the pointer moved to"
			fail "$_mw: the menu stays open"
			fail "$_mw: keys reach the menu's window again"
		done
	else
		mkfifo "$MFWORK/session.a.cmd" "$MFWORK/session.b.cmd" \
		    "$MFWORK/host.a.cmd" "$MFWORK/host.b.cmd"
		menu_leg "$MFSOCK" session
		menu_leg "$MFHOST" host
	fi
	leg_stop "$MFWM"
fi

# ── Test 9v: a window that maps under an open launcher ──────────────
#
# MOD+p opens a launcher (wmenu): a TOP layer surface over the bar
# that takes the keyboard exclusively.  A window that maps while it is
# open -- a program the launcher started a moment before -- went on
# top of the focus and took the keys: the launcher stayed on screen
# over the bar with no keyboard, and no Escape could close it.  The
# launcher keeps the keys and stays on top; the window maps behind it.
# The launcher closed, the keys go to a window and the bar is drawn.
# Opened over another program's open menu, it has the keys too; a
# workspace switch leaves them with it.  It is killed, not closed: a
# launcher that crashes is gone the same way.
# wl_test_client -l 2 is the launcher, wmenu's shape.  On the host
# (byol's launcher) and in a session (a world's).
echo ""
echo "--- test 9v: a window that maps under an open launcher ---"

LM_BAR=000080		# bar_color
LM_MENU=ff00ff		# the launcher

# lm_strip <color> <minpct> [maxpct]: the top strip, inside the bar and
# the launcher both, read until it is that color.
lm_strip() {
	_j=0
	while [ $_j -lt 20 ]; do
		lmenv "$GRIM" -t ppm "$LMWORK/shot.ppm" || true
		[ -s "$LMWORK/shot.ppm" ] &&
		    "$PPM_REGION" -c "$1" "$LMWORK/shot.ppm" \
		    4 4 1200 16 "$2" "${3:-100}" > "$LMWORK/strip.txt" 2>&1 &&
		    return 0
		sleep 0.2
		_j=$((_j + 1))
	done
	return 1
}

# lm_leg <socket> <what>: a window, the launcher, a window under it.
lm_leg() {
	_ls="$1"; _lw="$2"
	leg_spawn "$LMWORK" "$_ls" "$TEST_CLIENT" -t first -d 30000 \
	    > "$LMWORK/$_lw.a.log" &
	LMA=$!
	leg_started "$LMA"
	wait_log '^FOCUS_IN' "$LMWORK/$_lw.a.log" 50 || true
	leg_spawn "$LMWORK" "$_ls" "$TEST_CLIENT" -l 2 -c "$LM_MENU" \
	    -d 30000 > "$LMWORK/$_lw.m.log" &
	LMM=$!
	leg_started "$LMM"
	wait_log '^FOCUS_IN' "$LMWORK/$_lw.m.log" 50 || true
	leg_spawn "$LMWORK" "$_ls" "$TEST_CLIENT" -t second -d 30000 \
	    > "$LMWORK/$_lw.b.log" &
	LMB=$!
	leg_started "$LMB"
	wait_log '^MAPPED' "$LMWORK/$_lw.b.log" 50 || true
	sleep 0.5

	_ka=$(lines_matching "$LMWORK/$_lw.a.log" '^KEY .* pressed')
	_kb=$(lines_matching "$LMWORK/$_lw.b.log" '^KEY .* pressed')
	_km=$(lines_matching "$LMWORK/$_lw.m.log" '^KEY .* pressed')
	lmenv "$WTYPE" -k x || true
	if wait_lines_above "$LMWORK/$_lw.m.log" '^KEY .* pressed' "$_km" 30 &&
	    ! lines_above "$LMWORK/$_lw.a.log" '^KEY .* pressed' "$_ka" &&
	    ! lines_above "$LMWORK/$_lw.b.log" '^KEY .* pressed' "$_kb"; then
		pass "$_lw: the launcher keeps the keys"
	else
		grep -E 'FOCUS|KEY .* pressed|MAPPED' "$LMWORK/$_lw.a.log" \
		    "$LMWORK/$_lw.m.log" "$LMWORK/$_lw.b.log" |
		    sed 's/^/    /' | tail -10
		fail "$_lw: the launcher keeps the keys"
	fi
	if lm_strip "$LM_MENU" 90; then
		pass "$_lw: the launcher stays on top"
	else
		sed 's/^/    /' "$LMWORK/strip.txt" 2> /dev/null
		fail "$_lw: the launcher stays on top"
	fi

	# The launcher closes, as Escape or Return closes wmenu.
	leg_stop "$LMM"
	_ka=$(lines_matching "$LMWORK/$_lw.a.log" '^KEY .* pressed')
	_kb=$(lines_matching "$LMWORK/$_lw.b.log" '^KEY .* pressed')
	sleep 0.5
	lmenv "$WTYPE" -k y || true
	if wait_lines_above "$LMWORK/$_lw.b.log" '^KEY .* pressed' "$_kb" 30 ||
	    lines_above "$LMWORK/$_lw.a.log" '^KEY .* pressed' "$_ka"; then
		pass "$_lw: the launcher closed, the keys reach a window"
	else
		grep -E 'FOCUS|KEY .* pressed' "$LMWORK/$_lw.a.log" \
		    "$LMWORK/$_lw.b.log" | sed 's/^/    /' | tail -8
		fail "$_lw: the launcher closed, the keys reach a window"
	fi
	if lm_strip "$LM_BAR" 30 && ! lm_strip "$LM_MENU" 1; then
		pass "$_lw: the launcher closed, the bar is back"
	else
		sed 's/^/    /' "$LMWORK/strip.txt" 2> /dev/null
		fail "$_lw: the launcher closed, the bar is back"
	fi
	leg_stop "$LMA"
	leg_stop "$LMB"
}

# lm_grab <socket> <what>: the launcher opened over another program's
# open menu, whose grab ignores a keyboard enter: the keys are the
# launcher's all the same.
lm_grab() {
	_ls="$1"; _lw="$2"
	exec 8<> "$LMWORK/$_lw.g.cmd"
	leg_spawn "$LMWORK" "$_ls" "$TESTAPP" -t menu -d 30000 \
	    < "$LMWORK/$_lw.g.cmd" > "$LMWORK/$_lw.g.log" &
	LMG=$!
	leg_started "$LMG"
	wait_log '^CONFIGURED .*tiled' "$LMWORK/$_lw.g.log" 50 || true
	sleep 0.5
	lmenv "$WLRCTL" pointer move -9000 -9000 || true
	lmenv "$WLRCTL" pointer move 640 400 || true
	lmenv "$WLRCTL" pointer click left || true
	wait_log '^BUTTON .* release' "$LMWORK/$_lw.g.log" 50 || true
	echo popup >&8
	wait_log '^POPUP_MAPPED' "$LMWORK/$_lw.g.log" 50 || true
	leg_spawn "$LMWORK" "$_ls" "$TEST_CLIENT" -l 2 -c "$LM_MENU" \
	    -d 30000 > "$LMWORK/$_lw.gm.log" &
	LMM=$!
	leg_started "$LMM"
	wait_log '^MAPPED' "$LMWORK/$_lw.gm.log" 50 || true
	sleep 0.5
	_kg=$(lines_matching "$LMWORK/$_lw.g.log" '^KEY press')
	_km=$(lines_matching "$LMWORK/$_lw.gm.log" '^KEY .* pressed')
	lmenv "$WTYPE" -k x || true
	if grep -q '^POPUP_MAPPED' "$LMWORK/$_lw.g.log" &&
	    wait_lines_above "$LMWORK/$_lw.gm.log" '^KEY .* pressed' \
	    "$_km" 30 &&
	    ! lines_above "$LMWORK/$_lw.g.log" '^KEY press' "$_kg"; then
		pass "$_lw: a launcher over an open menu has the keys"
	else
		grep -vh COMMITTED "$LMWORK/$_lw.g.log" "$LMWORK/$_lw.gm.log" |
		    sed 's/^/    /' | tail -8
		fail "$_lw: a launcher over an open menu has the keys"
	fi
	leg_stop "$LMM"
	exec 8>&-
	leg_stop "$LMG"
}

# lm_ws: on the host, a workspace switch while the launcher is open
# leaves it the keys; closed, they go to the workspace shown.
lm_ws() {
	lmenv "$WTYPE" -M alt -k 2 -m alt || true
	sleep 0.5
	leg_spawn "$LMWORK" "$LMHOST" "$TEST_CLIENT" -t third -d 30000 \
	    > "$LMWORK/ws.c.log" &
	LMC=$!
	leg_started "$LMC"
	wait_log '^FOCUS_IN' "$LMWORK/ws.c.log" 50 || true
	lmenv "$WTYPE" -M alt -k 1 -m alt || true
	sleep 0.5
	leg_spawn "$LMWORK" "$LMHOST" "$TEST_CLIENT" -l 2 -c "$LM_MENU" \
	    -d 30000 > "$LMWORK/ws.m.log" &
	LMM=$!
	leg_started "$LMM"
	wait_log '^FOCUS_IN' "$LMWORK/ws.m.log" 50 || true
	lmenv "$WTYPE" -M alt -k 2 -m alt || true
	sleep 0.5
	_kc=$(lines_matching "$LMWORK/ws.c.log" '^KEY .* pressed')
	_km=$(lines_matching "$LMWORK/ws.m.log" '^KEY .* pressed')
	lmenv "$WTYPE" -k x || true
	if wait_lines_above "$LMWORK/ws.m.log" '^KEY .* pressed' "$_km" 30 &&
	    ! lines_above "$LMWORK/ws.c.log" '^KEY .* pressed' "$_kc"; then
		pass "host: a workspace switch leaves the launcher the keys"
	else
		grep -E 'FOCUS|KEY .* pressed' "$LMWORK/ws.c.log" \
		    "$LMWORK/ws.m.log" | sed 's/^/    /' | tail -8
		fail "host: a workspace switch leaves the launcher the keys"
	fi
	leg_stop "$LMM"
	_kc=$(lines_matching "$LMWORK/ws.c.log" '^KEY .* pressed')
	sleep 0.5
	lmenv "$WTYPE" -k y || true
	if wait_lines_above "$LMWORK/ws.c.log" '^KEY .* pressed' "$_kc" 30
	then
		pass "host: the launcher closed, the keys reach the workspace shown"
	else
		grep -E 'FOCUS|KEY .* pressed' "$LMWORK/ws.c.log" |
		    sed 's/^/    /' | tail -6
		fail "host: the launcher closed, the keys reach the workspace shown"
	fi
	leg_stop "$LMC"
}

if [ -z "$WTYPE" ] || [ -z "$GRIM" ]; then
	skip_note "need wtype and grim" 12
else
	LMWORK=$(mktemp -d)
	leg_dir "$LMWORK"
	cat > "$LMWORK/swm.conf" <<EOF2
bar_enabled		= 1
bar_color		= rgb:00/00/80
bar_font		= Terminus (TTF):pixelsize=22:antialias=false
wayland_output_width	= 1280
wayland_output_height	= 800
session_isolation[lm]	= none
session_daemon[lm]	= $SCROTWMD
session_default		= lm
EOF2
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$LMWORK" \
	"$SWM_WL" -f "$LMWORK/swm.conf" > "$LMWORK/wm.log" 2>&1 &
	LMWM=$!
	leg_started "$LMWM"
	lmenv() {
		env -u DISPLAY WAYLAND_DISPLAY="$LMHOST" \
		    XDG_RUNTIME_DIR="$LMWORK" "$@" 2>> "$LMWORK/wm.log"
	}
	LMHOST=$(wl_socket "$LMWORK/wm.log" "$LMWORK" 100) || true
	wait_log "wayland socket:" "$LMWORK/wm.log" 100 || true
	LMSOCK=$(sed -n 's/.*wayland socket: //p' "$LMWORK/wm.log" | head -1)
	if [ -z "$LMHOST" ] || [ -z "$LMSOCK" ]; then
		tail -5 "$LMWORK/wm.log" | sed 's/^/    /'
		for _lw in host session; do
			fail "$_lw: the launcher keeps the keys"
			fail "$_lw: the launcher stays on top"
			fail "$_lw: the launcher closed, the keys reach a window"
			fail "$_lw: the launcher closed, the bar is back"
			fail "$_lw: a launcher over an open menu has the keys"
		done
		fail "host: a workspace switch leaves the launcher the keys"
		fail "host: the launcher closed, the keys reach the workspace shown"
	else
		lm_leg "$LMHOST" host
		lm_leg "$LMSOCK" session
		if [ -z "$WLRCTL" ] || [ ! -x "$TESTAPP" ]; then
			skip_note "need wlrctl and wl_testapp" 2
		else
			mkfifo "$LMWORK/host.g.cmd" "$LMWORK/session.g.cmd"
			lm_grab "$LMHOST" host
			lm_grab "$LMSOCK" session
		fi
		lm_ws
	fi
	leg_stop "$LMWM"
fi

# ── Test 9x: an X11 Chromium in a session has SIGHUP, no close ──────
#
# A session's X11 windows reach scrotwmd through xwayland-satellite:
# each is a toplevel of the satellite's, not of its program.  The stop
# asked each to close, the satellite passed it on as WM_DELETE_WINDOW,
# and Chromium dropped each window but the last from its session.  Its
# browser, found in /proc, has SIGHUP from scrotwmd (wl_close.c
# close_proxy_hup); its windows, by class, are asked once it is gone;
# another program's at once.  No xwayland-satellite here: scrotwmd-xsat
# runs xsat_double.sh in its place, one toplevel of wl_testapp's, and
# the browser is hup_probe named chromium, started by the satellite,
# inside the session: forked twice (an orphan, ours as scrotwmd is a
# subreaper), or under a parent that never reaps it (a zombie once it
# ends, gone all the same).
echo ""
echo "--- test 9x: SIGTERM: a session's X11 Chromium has SIGHUP, no close ---"

# xsat_leg <run> <class>: the HUP, GONE and CLOSED lines in order, _xo.
xsat_leg() {
	XWORK=$(mktemp -d /tmp/swmxsat.XXXXXX)
	leg_dir "$XWORK"
	mkdir "$XWORK/x"
	cp "$HUPPROBE" "$XWORK/x/chromium"
	cat > "$XWORK/swm.conf" <<EOF2
modkey			= Mod1
bar_enabled		= 0
wayland_output_width	= 1280
wayland_output_height	= 800
session_isolation[xs]	= none
session_daemon[xs]	= $XSATD
session_default		= xs
EOF2
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$XWORK" \
	SWM_XSAT_APP="$TESTAPP" \
	SWM_XSAT_CHROMIUM="$XWORK/x/chromium" \
	SWM_XSAT_RUN="$1" \
	SWM_XSAT_CLASS="$2" \
	"$SWM_WL" -f "$XWORK/swm.conf" > "$XWORK/wm.log" 2>&1 &
	XWM=$!
	leg_started "$XWM"
	if wait_log '^UP' "$XWORK/order.log" 100 &&
	    wait_log '^MAPPED' "$XWORK/order.log" 100; then
		kill "$XWM" 2>/dev/null || true
		wait "$XWM" 2>/dev/null || true
		LEG_PIDS=$(echo " $LEG_PIDS " | sed "s/ $XWM / /; \
		    s/^ *//; s/ *$//")
		_xo=$(grep -E '^(HUP|GONE|CLOSED|TIMEOUT)' \
		    "$XWORK/order.log" | tr '\n' ' ')
	else
		leg_stop $XWM
		_xo="no start"
	fi
}

XSATD="$(dirname "$SCROTWMD")/scrotwmd-xsat"
HUPPROBE="$(dirname "$TEST_CLIENT")/hup_probe"
if [ ! -x "$XSATD" ] || [ ! -x "$TESTAPP" ] || [ ! -x "$HUPPROBE" ]; then
	skip_note "need scrotwmd-xsat, wl_testapp and hup_probe" 4
else
	xsat_leg twice Chromium
	if [ "$_xo" = "HUP scrotwmd-xsat GONE CLOSED " ]; then
		pass "9x: an orphan X11 Chromium: SIGHUP from scrotwmd, its window's close after it is gone"
	else
		echo "    order: $_xo"
		fail "9x: an orphan X11 Chromium: SIGHUP from scrotwmd, its window's close after it is gone"
	fi
	xsat_leg zombie Chromium
	if [ "$_xo" = "HUP scrotwmd-xsat GONE CLOSED " ]; then
		pass "9x: an X11 Chromium left a zombie: its window's close once it ends"
	else
		echo "    order: $_xo"
		fail "9x: an X11 Chromium left a zombie: its window's close once it ends"
	fi
	# Google Chrome beta's: its class a prefix's, not one listed.
	xsat_leg twice Google-chrome-beta
	if [ "$_xo" = "HUP scrotwmd-xsat GONE CLOSED " ]; then
		pass "9x: Chrome beta's X11 window: its close after it is gone"
	else
		echo "    order: $_xo"
		fail "9x: Chrome beta's X11 window: its close after it is gone"
	fi
	# Another program's window: the close at once, Chromium up still.
	xsat_leg twice Other
	case "$_xo" in
	*"HUP scrotwmd-xsat"*CLOSED*GONE*|CLOSED*"HUP scrotwmd-xsat"*GONE*)
		pass "9x: another X11 window has its close while Chromium is up"
		;;
	*)
		echo "    order: $_xo"
		fail "9x: another X11 window has its close while Chromium is up"
		;;
	esac
fi

# ── Test 9w: the pointer goes off an open menu ──────────────────────
#
# An open menu's grab cleared the pointer focus on every other
# program's surface (xdg_pointer_grab_enter, wlroots 0.20): with gvim's
# menu open, Firefox had no hover, no scroll and no click, and the
# click that closed the menu was lost.  The menu stays open while the
# pointer is on the other window, which has the hover and the scroll; a
# click there closes the menu, submenu too, and reaches the window.  A
# held button keeps the grab's way.  In a session (scrotwmd) and on the
# host (byol's windows, and recheck_pointer_focus); a click from one to
# the other closes the menu either way; a session's window hidden by a
# workspace switch never keeps the pointer.  wl_menu.c is held to
# wlroots 0.20 at build time; these checks hold the behaviour.
echo ""
echo "--- test 9w: the pointer goes off an open menu ---"

VPTR="$(dirname "$TEST_CLIENT")/wl_vptr"

# mp_to <x> <y>: the pointer to x,y, from where mp_to last put it.
mp_to() {
	mpenv "$WLRCTL" pointer move $(($1 - MPX)) $(($2 - MPY)) || true
	MPX=$1; MPY=$2
}

# mp_home: the pointer to 0,0 whatever it was, then to x,y.
mp_home() {
	mpenv "$WLRCTL" pointer move -9000 -9000 || true
	MPX=0; MPY=0
	mp_to "$1" "$2"
}

# mp_pair <socket> <socket> <what>: one window on each socket, the left
# one's name in MPL, the right one's in MPR (window a or b), from the
# click on the left; 1 if the click reached neither.
mp_pair() {
	exec 8<> "$MPWORK/$3.a.cmd"
	exec 9<> "$MPWORK/$3.b.cmd"
	: > "$MPWORK/$3.a.log"
	: > "$MPWORK/$3.b.log"
	leg_spawn "$MPWORK" "$1" "$TESTAPP" -t first -d 60000 \
	    < "$MPWORK/$3.a.cmd" > "$MPWORK/$3.a.log" &
	MPA=$!
	leg_started "$MPA"
	wait_log '^CONFIGURED .*tiled' "$MPWORK/$3.a.log" 50 || true
	leg_spawn "$MPWORK" "$2" "$TESTAPP" -t second -d 60000 \
	    < "$MPWORK/$3.b.cmd" > "$MPWORK/$3.b.log" &
	MPB=$!
	leg_started "$MPB"
	wait_log '^CONFIGURED .*tiled' "$MPWORK/$3.b.log" 50 || true
	wait_log '^CONFIGURED .*tiled' "$MPWORK/$3.a.log" 50 || true
	sleep 0.5
	mp_home 320 400
	mpenv "$WLRCTL" pointer click left || true
	MPL=; MPR=
	if poll 30 grep -qE '^BUTTON .* release' "$MPWORK/$3.a.log" \
	    "$MPWORK/$3.b.log"; then
		if grep -q '^BUTTON .* release' "$MPWORK/$3.a.log"; then
			MPL=a; MPR=b
		else
			MPL=b; MPR=a
		fi
	fi
	[ -n "$MPL" ]
}

# mp_cmd <what> <window> <command>: to the window's testapp.
mp_cmd() {
	if [ "$2" = a ]; then echo "$3" >&8; else echo "$3" >&9; fi
}

# mp_count <what> <window> <pattern>: lines so far.
mp_count() {
	lines_matching "$MPWORK/$1.$2.log" "$3"
}

# mp_synced <what> <window>: the window has all the compositor sent.
mp_synced() {
	_sy=$(mp_count "$1" "$2" '^OK sync')
	mp_cmd "$1" "$2" sync
	wait_lines_above "$MPWORK/$1.$2.log" '^OK sync' "$_sy" 50 || true
}

mp_stop() {
	exec 8>&- 9>&-
	leg_stop "$MPA" "$MPB"
}

MP_LEG_CHECKS="the click on the left reaches a window
the pointer enters the other window, and stays
a scroll reaches it, the menu stays open
the pointer back on the menu enters it
with a submenu open, the pointer enters the other window
a click there closes both menus and reaches it
a held button from the menu's window keeps the pointer from the other"

# mp_fail_leg <what>: each of a leg's checks failed (no pipe: fail
# counts in this shell).
mp_fail_leg() {
	while read -r _c; do
		fail "$1: $_c"
	done <<EOF2
$MP_LEG_CHECKS
EOF2
}

# mp_leg <socket> <what>: two windows on socket, a menu open in the
# one on the left, the pointer to the right one and back.
mp_leg() {
	_pw="$2"
	if ! mp_pair "$1" "$1" "$_pw"; then
		mp_fail_leg "$_pw"
		[ "$_pw" = host ] &&
		    fail "$_pw: a menu opened under the pointer leaves it"
		mp_stop
		return
	fi
	pass "$_pw: the click on the left reaches a window"
	_m=$MPL; _o=$MPR
	_ml="$MPWORK/$_pw.$_m.log"; _ol="$MPWORK/$_pw.$_o.log"
	mp_cmd "$_pw" "$_m" popup
	wait_log '^POPUP_MAPPED' "$_ml" 50 || true

	# On, then a motion on it: the keys follow the first (its
	# recheck enters it), the second is the motion's own.
	_pe=$(mp_count "$_pw" "$_o" '^POINTER_ENTER')
	mp_to 960 400
	wait_lines_above "$_ol" '^POINTER_ENTER' "$_pe" 50 || true
	_pl=$(mp_count "$_pw" "$_o" '^POINTER_LEAVE')
	mp_to 980 420
	mp_synced "$_pw" "$_o"
	if grep -q '^POPUP_MAPPED' "$_ml" &&
	    lines_above "$_ol" '^POINTER_ENTER' "$_pe" &&
	    ! lines_above "$_ol" '^POINTER_LEAVE' "$_pl"; then
		pass "$_pw: the pointer enters the other window, and stays"
	else
		grep -v COMMITTED "$_ml" "$_ol" | sed 's/^/    /' | tail -8
		fail "$_pw: the pointer enters the other window, and stays"
	fi

	_pa=$(mp_count "$_pw" "$_o" '^AXIS')
	mpenv "$WLRCTL" pointer scroll 5 0 || true
	if wait_lines_above "$_ol" '^AXIS' "$_pa" 50 &&
	    grep -q '^POPUP_MAPPED' "$_ml" &&
	    ! grep -q '^POPUP_DONE' "$_ml"; then
		pass "$_pw: a scroll reaches it, the menu stays open"
	else
		fail "$_pw: a scroll reaches it, the menu stays open"
	fi

	_pe=$(mp_count "$_pw" "$_m" '^POINTER_ENTER popup')
	mp_to 200 170
	if wait_lines_above "$_ml" '^POINTER_ENTER popup' "$_pe" 50 &&
	    ! grep -q '^POPUP_DONE' "$_ml"; then
		pass "$_pw: the pointer back on the menu enters it"
	else
		grep -v COMMITTED "$_ml" | sed 's/^/    /' | tail -6
		fail "$_pw: the pointer back on the menu enters it"
	fi

	mp_cmd "$_pw" "$_m" submenu
	wait_log '^SUBMENU_MAPPED' "$_ml" 50 || true
	_pe=$(mp_count "$_pw" "$_o" '^POINTER_ENTER')
	mp_to 960 400
	if grep -q '^SUBMENU_MAPPED' "$_ml" &&
	    wait_lines_above "$_ol" '^POINTER_ENTER' "$_pe" 50; then
		pass "$_pw: with a submenu open, the pointer enters the other window"
	else
		grep -v COMMITTED "$_ml" "$_ol" | sed 's/^/    /' | tail -8
		fail "$_pw: with a submenu open, the pointer enters the other window"
	fi

	_pb=$(mp_count "$_pw" "$_o" '^BUTTON .* press')
	mpenv "$WLRCTL" pointer click left || true
	if wait_lines_above "$_ol" '^BUTTON .* press' "$_pb" 50 &&
	    wait_log '^POPUP_DONE' "$_ml" 50 &&
	    wait_log '^SUBMENU_DONE' "$_ml" 50; then
		pass "$_pw: a click there closes both menus and reaches it"
	else
		grep -v COMMITTED "$_ml" "$_ol" | sed 's/^/    /' | tail -8
		fail "$_pw: a click there closes both menus and reaches it"
	fi

	# A press held on the menu's window, the pointer to the other:
	# the grab's way, the press's program has the pointer.
	_pd=$(mp_count "$_pw" "$_m" '^POPUP_DONE')
	_pm=$(mp_count "$_pw" "$_m" '^POPUP_MAPPED')
	mp_to 320 600
	_pb=$(mp_count "$_pw" "$_m" '^BUTTON .* press')
	mpenv "$WLRCTL" pointer click left || true
	wait_lines_above "$_ml" '^BUTTON .* release' "$_pb" 50 || true
	mp_cmd "$_pw" "$_m" popup
	wait_lines_above "$_ml" '^POPUP_MAPPED' "$_pm" 50 || true
	exec 7<> "$MPWORK/$_pw.v.cmd"
	leg_spawn "$MPWORK" "$MPHOST" "$VPTR" < "$MPWORK/$_pw.v.cmd" \
	    > "$MPWORK/$_pw.v.log" &
	_vp=$!
	leg_started "$_vp"
	wait_log '^READY' "$MPWORK/$_pw.v.log" 50 || true
	_pb=$(mp_count "$_pw" "$_m" '^BUTTON .* press')
	echo press >&7
	wait_lines_above "$_ml" '^BUTTON .* press' "$_pb" 50 || true
	# On the host the other window's sync follows the drag; in a
	# session the release does, to the press's window (implicit
	# grab), the same way the drag came.
	_pe=$(mp_count "$_pw" "$_o" '^POINTER_ENTER')
	_pr=$(mp_count "$_pw" "$_m" '^BUTTON .* release')
	mp_to 960 400
	if [ "$_pw" = session ]; then
		echo release >&7
		wait_lines_above "$_ml" '^BUTTON .* release' "$_pr" 50 ||
		    true
	fi
	mp_synced "$_pw" "$_o"
	if { [ "$_pw" = host ] ||
	    lines_above "$_ml" '^BUTTON .* release' "$_pr"; } &&
	    ! lines_above "$_ol" '^POINTER_ENTER' "$_pe"; then
		pass "$_pw: a held button from the menu's window keeps the pointer from the other"
	else
		grep -v COMMITTED "$_ml" "$_ol" | sed 's/^/    /' | tail -8
		fail "$_pw: a held button from the menu's window keeps the pointer from the other"
	fi
	[ "$_pw" = host ] && echo release >&7
	wait_lines_above "$MPWORK/$_pw.v.log" '^SENT' 1 50 || true
	echo quit >&7
	exec 7>&-
	leg_stop "$_vp"

	# Host: a menu opened under the pointer on another window
	# (recheck_pointer_focus at its commit) leaves that window the
	# pointer.
	if [ "$_pw" = host ]; then
		_pe=$(mp_count "$_pw" "$_o" '^POINTER_ENTER')
		mp_to 970 410
		wait_lines_above "$_ol" '^POINTER_ENTER' "$_pe" 50 || true
		_pl=$(mp_count "$_pw" "$_o" '^POINTER_LEAVE')
		_pm=$(mp_count "$_pw" "$_m" '^POPUP_MAPPED')
		mp_cmd "$_pw" "$_m" popup
		wait_lines_above "$_ml" '^POPUP_MAPPED' "$_pm" 50 || true
		mp_synced "$_pw" "$_o"
		if lines_above "$_ml" '^POPUP_MAPPED' "$_pm" &&
		    ! lines_above "$_ol" '^POINTER_LEAVE' "$_pl"; then
			pass "$_pw: a menu opened under the pointer leaves it"
		else
			grep -v COMMITTED "$_ml" "$_ol" | sed 's/^/    /' |
			    tail -8
			fail "$_pw: a menu opened under the pointer leaves it"
		fi
	fi
	mp_stop
}

# mp_cross: a host window and a session's side by side; a menu in each
# in turn, a click on the other closes it and reaches the window.
mp_cross() {
	if ! mp_pair "$MPHOST" "$MPSOCK" cross; then
		fail "cross: the click on the left reaches a window"
		fail "cross: a click on the other's window closes the left one's menu"
		fail "cross: a click on the other's window closes the right one's menu"
		mp_stop
		return
	fi
	pass "cross: the click on the left reaches a window"
	for _side in left right; do
		if [ $_side = left ]; then
			_m=$MPL; _o=$MPR; _ox=960
		else
			_m=$MPR; _o=$MPL; _ox=320
		fi
		_ml="$MPWORK/cross.$_m.log"; _ol="$MPWORK/cross.$_o.log"
		_pm=$(mp_count cross "$_m" '^POPUP_MAPPED')
		_pd=$(mp_count cross "$_m" '^POPUP_DONE')
		mp_cmd cross "$_m" popup
		wait_lines_above "$_ml" '^POPUP_MAPPED' "$_pm" 50 || true
		mp_to "$_ox" 600
		_pb=$(mp_count cross "$_o" '^BUTTON .* press')
		mpenv "$WLRCTL" pointer click left || true
		if lines_above "$_ml" '^POPUP_MAPPED' "$_pm" &&
		    wait_lines_above "$_ol" '^BUTTON .* press' "$_pb" 50 &&
		    wait_lines_above "$_ml" '^POPUP_DONE' "$_pd" 50; then
			pass "cross: a click on the other's window closes the $_side one's menu"
		else
			grep -v COMMITTED "$_ml" "$_ol" | sed 's/^/    /' |
			    tail -8
			fail "cross: a click on the other's window closes the $_side one's menu"
		fi
	done
	mp_stop
}

MP_FOUR_CHECKS="the windows are where the layout puts them
a release over another window goes to the window pressed
after it, the pointer enters past a menu again
a pointer gone with its button down leaves none held
a menu where the last input went closes on a click elsewhere, told as the left button
a session that says a menu open but had no input hears of no press
a session below bus minor 14 has its MENU refused
a menu, keys since to another session: a click elsewhere tells it nothing
a release while the screen locks goes to the window pressed
a release after the pressed window closed: the pointer enters past a menu again"

mp_fail_four() {
	while read -r _c; do
		fail "four: $_c"
	done <<EOF2
$MP_FOUR_CHECKS
EOF2
}

# mp_fcmd <window> <command>: to s1, s2 (session A), t (session B), h;
# s3 (session A) once s1 is gone.
mp_fcmd() {
	case "$1" in
	s1|s3)	echo "$2" >&3 ;;
	s2)	echo "$2" >&4 ;;
	t)	echo "$2" >&5 ;;
	h)	echo "$2" >&6 ;;
	esac
}

# mp_fat <window>: the pointer to the middle of the window's cell.
mp_fat() {
	eval "mp_to \$MP4X_$1 \$MP4Y_$1"
}

# mp_four: on workspace 1 two windows of one session and one of the
# host; on 2, one of another session (a workspace is one session's);
# and two sessions that are only a bus each (menu_session), minors 13
# and 14, each saying a menu open.
mp_four() {
	_fl="$MPWORK/four"
	exec 3<> "$_fl.s1.cmd" 4<> "$_fl.s2.cmd" 5<> "$_fl.t.cmd" \
	    6<> "$_fl.h.cmd"
	MP4P=
	for _w in s1:$MPSA s2:$MPSA t:$MPSB h:$MPHOST; do
		_n=${_w%%:*}; _s=${_w#*:}
		: > "$_fl.$_n.log"
		case $_n in
		s1) _fd=3 ;; s2) _fd=4 ;; t) _fd=5 ;; h) _fd=6 ;;
		esac
		leg_spawn "$MPWORK" "$_s" "$TESTAPP" -t "$_n" -d 120000 \
		    <&$_fd > "$_fl.$_n.log" &
		MP4P="$MP4P $!"
		eval "MP4PID_$_n=$!"
		leg_started $!
		[ $_n = t ] && continue		# hidden on workspace 2
		wait_log '^CONFIGURED .*tiled' "$_fl.$_n.log" 50 || true
	done
	wait_log '^MAPPED' "$_fl.t.log" 50 || true
	sleep 0.5
	# Which window each cell of workspace 1 has: a click on each.
	mp_probe s1 s2 h
	if [ -z "${MP4X_s1:-}" ] || [ -z "${MP4X_s2:-}" ] ||
	    [ -z "${MP4X_h:-}" ]; then
		grep -v COMMITTED "$_fl".*.log | sed 's/^/    /' | tail -12
		mp_fail_four
		exec 3>&- 4>&- 5>&- 6>&-
		leg_stop $MP4P
		return
	fi
	pass "four: the windows are where the layout puts them"

	# A press on s1 held, the pointer to h, the release there: the
	# release is s1's (the press's), h has none.
	exec 7<> "$MPWORK/four.v.cmd"
	leg_spawn "$MPWORK" "$MPHOST" "$VPTR" < "$MPWORK/four.v.cmd" \
	    > "$MPWORK/four.v.log" &
	_vp=$!
	leg_started "$_vp"
	wait_log '^READY' "$MPWORK/four.v.log" 50 || true
	mp_fat s1
	_r1=$(lines_matching "$_fl.s1.log" '^BUTTON .* release')
	_bh=$(lines_matching "$_fl.h.log" '^BUTTON')
	echo press >&7
	wait_lines_above "$MPWORK/four.v.log" '^SENT' 0 50 || true
	mp_fat h
	echo release >&7
	wait_lines_above "$MPWORK/four.v.log" '^SENT' 1 50 || true
	mp_synced_f h
	if wait_lines_above "$_fl.s1.log" '^BUTTON .* release' "$_r1" 50 &&
	    ! lines_above "$_fl.h.log" '^BUTTON' "$_bh"; then
		pass "four: a release over another window goes to the window pressed"
	else
		grep -v COMMITTED "$_fl.s1.log" "$_fl.h.log" |
		    sed 's/^/    /' | tail -8
		fail "four: a release over another window goes to the window pressed"
	fi

	# Then a menu in s1: the pointer still enters s2 past it, so the
	# session counts no button held.
	_pm=$(lines_matching "$_fl.s1.log" '^POPUP_MAPPED')
	mp_fcmd s1 popup
	wait_lines_above "$_fl.s1.log" '^POPUP_MAPPED' "$_pm" 50 || true
	_pe=$(lines_matching "$_fl.s2.log" '^POINTER_ENTER')
	mp_fat s2
	if lines_above "$_fl.s1.log" '^POPUP_MAPPED' "$_pm" &&
	    wait_lines_above "$_fl.s2.log" '^POINTER_ENTER' "$_pe" 50; then
		pass "four: after it, the pointer enters past a menu again"
	else
		grep -v COMMITTED "$_fl.s1.log" "$_fl.s2.log" |
		    sed 's/^/    /' | tail -8
		fail "four: after it, the pointer enters past a menu again"
	fi
	_pd=$(lines_matching "$_fl.s1.log" '^POPUP_DONE')
	mpenv "$WLRCTL" pointer click left || true
	wait_lines_above "$_fl.s1.log" '^POPUP_DONE' "$_pd" 50 || true

	# A pointer gone with its button down on h: wlroots lets its
	# buttons go; the next click on s2 is s2's, not the gone press's.
	mp_fat h
	echo press >&7
	wait_lines_above "$MPWORK/four.v.log" '^SENT' 2 50 || true
	kill -9 "$_vp" 2> /dev/null || true
	leg_stop "$_vp"
	exec 7>&-
	mp_synced_f h
	mp_fat s2
	_b2=$(lines_matching "$_fl.s2.log" '^BUTTON .* press')
	mpenv "$WLRCTL" pointer click left || true
	if wait_lines_above "$_fl.s2.log" '^BUTTON .* press' "$_b2" 50; then
		pass "four: a pointer gone with its button down leaves none held"
	else
		grep -v COMMITTED "$_fl.s2.log" "$_fl.h.log" |
		    sed 's/^/    /' | tail -8
		fail "four: a pointer gone with its button down leaves none held"
	fi

	# A click on s1 (the session's input), a menu there, then a right
	# click on h: the menu closes, told as the left button.
	mp_fat s1
	mpenv "$WLRCTL" pointer click left || true
	_pm=$(lines_matching "$_fl.s1.log" '^POPUP_MAPPED')
	_pd=$(lines_matching "$_fl.s1.log" '^POPUP_DONE')
	mp_fcmd s1 popup
	wait_lines_above "$_fl.s1.log" '^POPUP_MAPPED' "$_pm" 50 || true
	mp_fat h
	_told=$(lines_matching "$MPWORK/wm.log" \
	    'session pop: told of a press outside its menu')
	_rx=$(lines_matching "$MPWORK/wm.log" \
	    'bus rx a press outside, button 272$')
	mpenv "$WLRCTL" pointer click right || true
	if wait_lines_above "$_fl.s1.log" '^POPUP_DONE' "$_pd" 50 &&
	    wait_lines_above "$MPWORK/wm.log" \
	    'bus rx a press outside, button 272$' "$_rx" 50; then
		pass "four: a menu where the last input went closes on a click elsewhere, told as the left button"
	else
		grep -v COMMITTED "$_fl.s1.log" | sed 's/^/    /' | tail -6
		fail "four: a menu where the last input went closes on a click elsewhere, told as the left button"
	fi
	# menu14 says a menu open and never had the user's input: the
	# host says each it tells, at once, so after pop's line there is
	# none of menu14's.
	if wait_lines_above "$MPWORK/wm.log" \
	    'session pop: told of a press outside its menu' "$_told" 50 &&
	    ! grep -q 'session menu14: told' "$MPWORK/wm.log" &&
	    ! grep -q 'menu_session: minor 14: POINTER' "$MPWORK/wm.log"; then
		pass "four: a session that says a menu open but had no input hears of no press"
	else
		grep 'told\|menu_session' "$MPWORK/wm.log" | sed 's/^/    /' |
		    tail -6
		fail "four: a session that says a menu open but had no input hears of no press"
	fi
	if wait_log 'session menu13: MENU below bus minor 14, refused' \
	    "$MPWORK/wm.log" 50; then
		pass "four: a session below bus minor 14 has its MENU refused"
	else
		grep 'menu13' "$MPWORK/wm.log" | sed 's/^/    /' | tail -4
		fail "four: a session below bus minor 14 has its MENU refused"
	fi

	# A menu in s1, keys since to t (another session, workspace 2),
	# then a click on h: s1 is not told.  Then a click on s2 closes it
	# in its session; by then the host has said all it told.
	mp_fat s1
	mpenv "$WLRCTL" pointer click left || true
	_pm=$(lines_matching "$_fl.s1.log" '^POPUP_MAPPED')
	_pd=$(lines_matching "$_fl.s1.log" '^POPUP_DONE')
	mp_fcmd s1 popup
	wait_lines_above "$_fl.s1.log" '^POPUP_MAPPED' "$_pm" 50 || true
	mpenv "$WTYPE" -M alt -P 2 -p 2 -m alt || true
	wait_log '^FOCUS_IN' "$_fl.t.log" 50 || true
	_kt=$(lines_matching "$_fl.t.log" '^KEY press')
	mpenv "$WTYPE" -k x || true
	wait_lines_above "$_fl.t.log" '^KEY press' "$_kt" 50 || true
	_fo=$(lines_matching "$_fl.t.log" '^FOCUS_OUT')
	mpenv "$WTYPE" -M alt -P 1 -p 1 -m alt || true
	wait_lines_above "$_fl.t.log" '^FOCUS_OUT' "$_fo" 50 || true
	_told=$(lines_matching "$MPWORK/wm.log" \
	    'session pop: told of a press outside its menu')
	mp_fat h
	mpenv "$WLRCTL" pointer click left || true
	mp_fat s2
	mpenv "$WLRCTL" pointer click left || true
	if lines_above "$_fl.t.log" '^KEY press' "$_kt" &&
	    wait_lines_above "$_fl.s1.log" '^POPUP_DONE' "$_pd" 50 &&
	    ! lines_above "$MPWORK/wm.log" \
	    'session pop: told of a press outside its menu' "$_told"; then
		pass "four: a menu, keys since to another session: a click elsewhere tells it nothing"
	else
		grep -v COMMITTED "$_fl.s1.log" "$_fl.t.log" |
		    sed 's/^/    /' | tail -8
		fail "four: a menu, keys since to another session: a click elsewhere tells it nothing"
	fi

	# A press on s1 held while the screen locks: its release, while
	# locked, is still s1's.
	exec 7<> "$MPWORK/four.v.cmd"
	leg_spawn "$MPWORK" "$MPHOST" "$VPTR" < "$MPWORK/four.v.cmd" \
	    > "$MPWORK/four.v.log" &
	_vp=$!
	leg_started "$_vp"
	wait_log '^READY' "$MPWORK/four.v.log" 50 || true
	mp_fat s1
	_b1=$(lines_matching "$_fl.s1.log" '^BUTTON .* press')
	echo press >&7
	wait_lines_above "$_fl.s1.log" '^BUTTON .* press' "$_b1" 50 || true
	: > "$MPWORK/four.lock.log"
	mpenv "$LOCK_CLIENT" -u -d 4000 > "$MPWORK/four.lock.log" &
	_lk=$!
	leg_started "$_lk"
	wait_log '^LOCKED' "$MPWORK/four.lock.log" 50 || true
	_r1=$(lines_matching "$_fl.s1.log" '^BUTTON .* release')
	echo release >&7
	wait_lines_above "$MPWORK/four.v.log" '^SENT' 1 50 || true
	_unl=0
	grep -q '^UNLOCKED' "$MPWORK/four.lock.log" && _unl=1
	if grep -q '^LOCKED' "$MPWORK/four.lock.log" && [ "$_unl" = 0 ] &&
	    wait_lines_above "$_fl.s1.log" '^BUTTON .* release' "$_r1" 50
	then
		pass "four: a release while the screen locks goes to the window pressed"
	else
		sed 's/^/    /' "$MPWORK/four.lock.log" | tail -3
		grep -v COMMITTED "$_fl.s1.log" | sed 's/^/    /' | tail -4
		fail "four: a release while the screen locks goes to the window pressed"
	fi
	wait_log '^UNLOCKED' "$MPWORK/four.lock.log" 100 || true
	leg_stop "$_lk"

	# A press on s1 held, s1 gone, the release over h: the session
	# counts it all the same.  Then a menu in s2 and a new window s3
	# of the session: the pointer enters s3 past the menu.
	mp_fat s1
	_b1=$(lines_matching "$_fl.s1.log" '^BUTTON .* press')
	echo press >&7
	wait_lines_above "$_fl.s1.log" '^BUTTON .* press' "$_b1" 50 || true
	_gone=$(lines_matching "$MPWORK/wm.log" \
	    'session pop: surface .* destroyed')
	leg_stop "$MP4PID_s1"
	wait_lines_above "$MPWORK/wm.log" 'session pop: surface .* destroyed' \
	    "$_gone" 50 || true
	mp_fat h
	echo release >&7
	wait_lines_above "$MPWORK/four.v.log" '^SENT' 3 50 || true
	echo quit >&7
	exec 7>&-
	leg_stop "$_vp"
	exec 3>&-
	exec 3<> "$_fl.s3.cmd"
	: > "$_fl.s3.log"
	leg_spawn "$MPWORK" "$MPSA" "$TESTAPP" -t s3 -d 120000 <&3 \
	    > "$_fl.s3.log" &
	MP4P="$MP4P $!"
	leg_started $!
	wait_log '^CONFIGURED .*tiled' "$_fl.s3.log" 50 || true
	sleep 0.5
	MP4X_s1=; MP4X_s2=; MP4X_h=; MP4X_s3=
	mp_probe s2 h s3
	# On s2 first: the move to s3 then is a motion onto it.
	[ -n "$MP4X_s2" ] && mp_fat s2
	_pm=$(lines_matching "$_fl.s2.log" '^POPUP_MAPPED')
	mp_fcmd s2 popup
	wait_lines_above "$_fl.s2.log" '^POPUP_MAPPED' "$_pm" 50 || true
	_pe=$(lines_matching "$_fl.s3.log" '^POINTER_ENTER')
	[ -n "$MP4X_s3" ] && mp_fat s3
	if [ -n "$MP4X_s2" ] && [ -n "$MP4X_s3" ] &&
	    lines_above "$_fl.s2.log" '^POPUP_MAPPED' "$_pm" &&
	    wait_lines_above "$_fl.s3.log" '^POINTER_ENTER' "$_pe" 50; then
		pass "four: a release after the pressed window closed: the pointer enters past a menu again"
	else
		grep -v COMMITTED "$_fl.s2.log" "$_fl.s3.log" |
		    sed 's/^/    /' | tail -8
		fail "four: a release after the pressed window closed: the pointer enters past a menu again"
	fi
	exec 3>&- 4>&- 5>&- 6>&-
	leg_stop $MP4P
}

# mp_probe <window>...: each window's cell of workspace 1 (a click on
# each of the three) in MP4X_<w>, MP4Y_<w>.
mp_probe() {
	for _c in 320:400 960:200 960:600; do
		mp_home "${_c%%:*}" "${_c#*:}"
		for _n in "$@"; do
			eval "_b_$_n=\$(lines_matching \"$_fl.$_n.log\" \
			    '^BUTTON .* release')"
		done
		mpenv "$WLRCTL" pointer click left || true
		for _n in "$@"; do
			eval "_b=\$_b_$_n"
			if wait_lines_above "$_fl.$_n.log" '^BUTTON .* release' \
			    "$_b" 10; then
				eval "MP4X_$_n=${_c%%:*}; MP4Y_$_n=${_c#*:}"
				break
			fi
		done
	done
}

# mp_synced_f <window>: the window has all the compositor sent.
mp_synced_f() {
	_sy=$(lines_matching "$MPWORK/four.$1.log" '^OK sync')
	mp_fcmd "$1" sync
	wait_lines_above "$MPWORK/four.$1.log" '^OK sync' "$_sy" 50 || true
}

MENUS="$(dirname "$TEST_CLIENT")/menu_session"
if [ -z "$WLRCTL" ] || [ ! -x "$TESTAPP" ] || [ ! -x "$VPTR" ] ||
    [ -z "$WTYPE" ] || [ ! -x "$MENUS" ] || [ ! -x "$LOCK_CLIENT" ]; then
	skip_note "need wlrctl, wtype, wl_testapp, wl_vptr and menu_session" 29
else
	MPWORK=$(mktemp -d)
	leg_dir "$MPWORK"
	mpenv() {
		env -u DISPLAY WAYLAND_DISPLAY="$MPHOST" \
		    XDG_RUNTIME_DIR="$MPWORK" "$@" 2>> "$MPWORK/wm.log"
	}
	# mp_wm <focus_mode>: a compositor, its sockets in MPHOST, MPSOCK.
	mp_wm() {
		cat > "$MPWORK/swm.conf" <<EOF2
modkey			= Mod1
bar_enabled		= 0
focus_mode		= $1
wayland_output_width	= 1280
wayland_output_height	= 800
session_isolation[pop]	= none
session_daemon[pop]	= $SCROTWMD
session_default		= pop
$MP_EXTRA
EOF2
		: > "$MPWORK/wm.log"
		WLR_BACKENDS=headless \
		WLR_RENDERER="${WLR_RENDERER:-pixman}" \
		XDG_RUNTIME_DIR="$MPWORK" \
		"$SWM_WL" -f "$MPWORK/swm.conf" > "$MPWORK/wm.log" 2>&1 &
		MPWM=$!
		leg_started "$MPWM"
		MPHOST=$(wl_socket "$MPWORK/wm.log" "$MPWORK" 100) || true
		wait_log "wayland socket:" "$MPWORK/wm.log" 100 || true
		MPSOCK=$(sed -n 's/.*wayland socket: //p' "$MPWORK/wm.log" |
		    head -1)
		[ -n "$MPHOST" ] && [ -n "$MPSOCK" ]
	}
	MP_EXTRA=
	for _f in session.a session.b host.a host.b cross.a cross.b \
	    session.v host.v hidden.a hidden.b four.s1 four.s2 four.t four.h \
	    four.v four.s3 probe; do
		mkfifo "$MPWORK/$_f.cmd"
	done
	if mp_wm default; then
		mp_leg "$MPSOCK" session
		mp_leg "$MPHOST" host
		mp_cross
	else
		tail -5 "$MPWORK/wm.log" | sed 's/^/    /'
		for _pw in session host; do
			mp_fail_leg "$_pw"
		done
		fail "host: a menu opened under the pointer leaves it"
		fail "cross: the click on the left reaches a window"
		fail "cross: a click on the other's window closes the left one's menu"
		fail "cross: a click on the other's window closes the right one's menu"
	fi
	leg_stop "$MPWM"

	# Two sessions of scrotwmd and two of menu_session (bus minors 13
	# and 14, a menu open each), and the host.
	ln -s "$MENUS" "$MPWORK/menu13"
	ln -s "$MENUS" "$MPWORK/menu14"
	MP_EXTRA="session_isolation[pop2]	= none
session_daemon[pop2]	= $SCROTWMD
workspace_session[2]	= pop2
session_isolation[menu13] = none
session_daemon[menu13]	= $MPWORK/menu13
session_isolation[menu14] = none
session_daemon[menu14]	= $MPWORK/menu14"
	if mp_wm default && poll 100 sh -c \
	    '[ "$(grep -c "wayland socket:" "$1")" -ge 2 ]' sh \
	    "$MPWORK/wm.log"; then
		MPSA=$(sed -n 's/.*wayland socket: //p' "$MPWORK/wm.log" |
		    sed -n 1p)
		MPSB=$(sed -n 's/.*wayland socket: //p' "$MPWORK/wm.log" |
		    sed -n 2p)
		# Which socket is pop's: a window on the first says.
		exec 7<> "$MPWORK/probe.cmd"
		leg_spawn "$MPWORK" "$MPSA" "$TESTAPP" -t probe -d 60000 \
		    <&7 > /dev/null &
		_pp=$!
		leg_started "$_pp"
		poll 100 grep -q 'session pop2*: surface .* created' \
		    "$MPWORK/wm.log" || true
		if grep -q 'session pop2: surface .* created' \
		    "$MPWORK/wm.log"; then
			_s=$MPSA; MPSA=$MPSB; MPSB=$_s
		fi
		leg_stop "$_pp"
		exec 7>&-
		mp_four
	else
		tail -5 "$MPWORK/wm.log" | sed 's/^/    /'
		mp_fail_four
	fi
	leg_stop "$MPWM"
	MP_EXTRA=

	# A session's window under the pointer, the keys on its other
	# (focus_mode manual), then a workspace switch: the LEAVE names
	# the window with the keys, and the hidden one must lose the
	# pointer all the same.
	if mp_wm manual && mp_pair "$MPSOCK" "$MPSOCK" hidden; then
		_pl=$(mp_count hidden "$MPR" '^POINTER_ENTER')
		mp_to 960 400
		mpenv "$WLRCTL" pointer click left || true
		wait_lines_above "$MPWORK/hidden.$MPR.log" '^POINTER_ENTER' \
		    "$_pl" 50 || true
		_pe=$(mp_count hidden "$MPL" '^POINTER_ENTER')
		mp_to 320 400
		wait_lines_above "$MPWORK/hidden.$MPL.log" '^POINTER_ENTER' \
		    "$_pe" 50 || true
		_pl=$(mp_count hidden "$MPL" '^POINTER_LEAVE')
		mpenv "$WTYPE" -M alt -P 2 -p 2 -m alt || true
		if lines_above "$MPWORK/hidden.$MPL.log" '^POINTER_ENTER' \
		    "$_pe" &&
		    wait_lines_above "$MPWORK/hidden.$MPL.log" \
		    '^POINTER_LEAVE' "$_pl" 50; then
			pass "hidden: a window a workspace switch hides loses the pointer"
		else
			grep -v COMMITTED "$MPWORK/hidden.a.log" \
			    "$MPWORK/hidden.b.log" | sed 's/^/    /' | tail -10
			fail "hidden: a window a workspace switch hides loses the pointer"
		fi
		mp_stop
	else
		tail -5 "$MPWORK/wm.log" | sed 's/^/    /'
		fail "hidden: a window a workspace switch hides loses the pointer"
		mp_stop
	fi
	leg_stop "$MPWM"
fi

# ── Test 10: surface cleanup on client exit ──────────────────────────

echo ""
echo "--- test 9b: the window actions leave a dock alone ---"

# A session's overlay is a dock, and a dock is a window: on a
# workspace, in the winlist, in the focus list, like every other one.
# It takes the keyboard so keystrokes route to it over the bus, and the
# actions that move a window must leave it where it is — libswm's
# layouts skip a dock, and the actions ask libswm.  The guest chooses
# when to open one, so this is a client deciding what the compositor
# does next, and it must not be able to decide that it dies.
env -u DISPLAY WAYLAND_DISPLAY="$SWD_SOCKET" XDG_RUNTIME_DIR="$WORKDIR" \
    "$TEST_CLIENT" -l 3 -d 8000 > "$WORKDIR/overlay.log" 2>&1 &
OVL=$!
_i=0
_made=0
while [ $_i -lt 50 ]; do
	grep -q 'surface .* created (layer' "$WORKDIR/wm.log" 2> /dev/null &&
	    _made=1 && break
	sleep 0.2
	_i=$((_i + 1))
done
if [ "$_made" -eq 1 ]; then
	# Every action that reads the focused window's place:
	# mvws_2, swap_main, swap_next, float_toggle, iconify, raise.
	key 2 alt shift
	key Return alt
	key j alt shift
	key t alt
	key w alt
	key r alt
	sleep 1
	if kill -0 "$WM_PID" 2> /dev/null; then
		pass "the window actions leave an overlay alone"
	else
		tail -5 "$WORKDIR/wm.log" | sed 's/^/    /'
		fail "the compositor died acting on an overlay"
	fi
else
	tail -3 "$WORKDIR/overlay.log" 2> /dev/null | sed 's/^/    /'
	fail "the overlay surface was never created"
fi
kill "$OVL" 2> /dev/null || true
wait "$OVL" 2> /dev/null || true

echo "--- test 10: surface cleanup on client exit ---"

# Earlier windows may already have logged destroys — count, then
# poll for an increase rather than matching any occurrence.
_before=$(lines_matching "$WORKDIR/wm.log" \
    "surface.*destroy|surface.*unmapped")

# Kill the test client.
kill "$CLIENT_PID" 2>/dev/null || true
wait "$CLIENT_PID" 2>/dev/null || true
CLIENT_PID=""

# scrotwmd should report surface destroyed; compositor should clean up.
# Allow time for: client exit → scrotwmd unmap → bus SURFACE_DESTROY → compositor log.
_after="$_before"
_tries=0
while [ "$_tries" -lt 50 ]; do
	_after=$(lines_matching "$WORKDIR/wm.log" \
	    "surface.*destroy|surface.*unmapped")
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

# ── Test 10b: a desynced session is dropped, not waited out ─────────
#
# The junk session handshakes, then writes bytes that can never parse
# as a bus header.  A half-broken peer raises no HANGUP — the only
# correct road is the recv-error funnel: same teardown as a crash,
# compositor alive.  This is the path a clean kill never drives.

echo ""
echo "--- test 10b: desynced session dropped ---"

if wait_log "session junk: bus recv error, session gone" "$WORKDIR/wm.log" 50 \
    && \
    wait_log "session junk: destroying" "$WORKDIR/wm.log" 50; then
	pass "desynced session funneled into teardown"
else
	grep 'session junk' "$WORKDIR/wm.log" | tail -3 | sed 's/^/    /'
	fail "desynced session was not dropped"
fi
if kill -0 "$WM_PID" 2>/dev/null; then
	pass "compositor survives a desynced session"
else
	fail "compositor died with the desynced session"
fi

# ── Test 10c: two reapers, one pid — the sweep wins, nobody stalls ──
#
# kill -9 the scrotwmd session.  The compositor's SIGCHLD sweep reaps
# the pid and stamps the session (bus_session_pid_reaped) before the
# deferred destroy runs; the destroy must treat the reaped pid as
# gone — fast, no 5s freeze, no signal into a recycled number.  This
# only fires with driver none: under privsep (the container e2e) the
# monitor owns the pids and the sweep never sees them.

echo ""
echo "--- test 10c: session death, sweep-first ---"

# The sweep's stamp, deterministically: the linger session's pid
# exited 7 at launch while its child holds the bus open — SIGCHLD
# with no hangup, so only the sweep can have reaped it.  (A plain
# kill -9 closes the fd first and the destroy's own waitpid wins the
# race legitimately; both orders are correct, only this one stamps.)
if wait_log "session linger: pid [0-9]* exited 7" "$WORKDIR/wm.log" 50; then
	pass "sweep reaped the session pid and stamped it"
else
	grep 'session linger' "$WORKDIR/wm.log" | tail -3 | sed 's/^/    /'
	fail "sweep never stamped the reaped session pid"
fi

# And the loud crash: kill -9 the scrotwmd session.  Whichever
# reaper wins, teardown must be prompt (the old ECHILD bug polled a
# 5s timeout inside the event loop) and clean.
TEST_SPID=$(sed -n 's/^.*session test: launched (pid \([0-9][0-9]*\), bus fd.*$/\1/p' "$WORKDIR/wm.log" | head -1)
if [ -z "$TEST_SPID" ]; then
	fail "session test pid not found in log"
else
	kill -9 "$TEST_SPID" 2>/dev/null
	if wait_log "session test: bus hangup/error, session gone" \
	    "$WORKDIR/wm.log" 40 && \
	    wait_log "session test: destroying" "$WORKDIR/wm.log" 40; then
		pass "killed session torn down without a stall"
	else
		grep 'session test' "$WORKDIR/wm.log" | tail -5 |
		    sed 's/^/    /'
		fail "killed session teardown missing or stalled"
	fi
	if grep -q 'session test: destroy failed' "$WORKDIR/wm.log"; then
		fail "driver destroy failed on the killed session"
	else
		pass "driver destroy clean on the killed session"
	fi
	if kill -0 "$WM_PID" 2>/dev/null; then
		pass "compositor survives the killed session"
	else
		fail "compositor died with the killed session"
	fi
fi

# ── Test 11: compositor shutdown cleans up session ──────────────────
#
# SIGTERM is byol's power off (runit's stop): every session told to
# stop at once, the loop run on till each is gone, 19 s at most
# (main.c the_end).  The linger session never stops by itself: it is
# waited for, then ended.  30 s: the 19, the teardown, and room.

echo ""
echo "--- test 11: compositor shutdown ---"

kill "$WM_PID" 2>/dev/null || true

# Wait for clean exit.
_tries=0
_exited=0
while [ "$_tries" -lt 300 ]; do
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
	fail "compositor did not exit within 30 seconds"
fi
if grep -q 'end: [1-9][0-9]* sessions told to stop' \
    "$WORKDIR/wm.log" &&
    grep -q 'end: 1 sessions not stopped, ended' "$WORKDIR/wm.log"
then
	pass "SIGTERM: the sessions told to stop, the one left ended"
else
	fail "SIGTERM: no ordered end of the sessions in the log"
fi

# ── Test 11h: SIGTERM closes the host's windows before any signal ──
#
# The end asks each window to close first (main.c the_end, end_close),
# as Firefox needs to save its session: a signal ends it unsaved.  The
# host's autorun is a shell that starts wl_test_client and execs a hung
# one (-H) that takes its close and stays: the group's leader, it holds
# the close wait to its end.  Two X11 clients from outside: one takes
# WM_DELETE_WINDOW (-D), one does not; that one is not killed for it
# (wlroots' close would), it is left to the signals.  wl_test_client
# and x11_test_client say CLOSED on their close, DONE as they exit on
# their own; a SIGHUP first ends them with neither.

echo ""
echo "--- test 11h: SIGTERM: windows closed before any signal ---"

if [ ! -x "$XCLIENT" ] || ! command -v Xwayland > /dev/null 2>&1; then
	skip_note "need Xwayland and x11_test_client" 4
else
	HWORK=$(mktemp -d /tmp/swmend.XXXXXX)
	leg_dir "$HWORK"
	leg_conf "$HWORK"
	cat > "$HWORK/client.sh" <<EOF2
"$TEST_CLIENT" -t end_close -d 60000 > "$HWORK/wl.out" &
exec "$TEST_CLIENT" -H -t end_hung -d 60000 > "$HWORK/hung.out"
EOF2
	echo "autorun = ws[1]:sh $HWORK/client.sh" >> "$HWORK/swm.conf"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$HWORK" \
	"$SWM_WL" -f "$HWORK/swm.conf" > "$HWORK/wm.log" 2>&1 &
	HWM=$!
	leg_started "$HWM"
	HDISP=""
	wait_log 'XWayland ready on :' "$HWORK/wm.log" 100 &&
	    HDISP=$(sed -n 's/.*XWayland ready on \(:[0-9]*\).*/\1/p' \
	    "$HWORK/wm.log" | head -1)
	HXA=""
	HXB=""
	if [ -n "$HDISP" ]; then
		env DISPLAY="$HDISP" "$XCLIENT" -D -t end_xdel -d 60000 \
		    > "$HWORK/xa.out" 2>&1 &
		HXA=$!
		leg_started "$HXA"
		env DISPLAY="$HDISP" "$XCLIENT" -t end_xkeep -d 60000 \
		    > "$HWORK/xb.out" 2>&1 &
		HXB=$!
		leg_started "$HXB"
		wait_log '^FOCUS_IN' "$HWORK/xa.out" 50 || true
		wait_log '^FOCUS_IN' "$HWORK/xb.out" 50 || true
	fi
	wait_log '^MAPPED' "$HWORK/wl.out" 50 || true
	wait_log '^MAPPED' "$HWORK/hung.out" 50 || true
	_t0=$(date +%s)
	kill "$HWM" 2>/dev/null || true
	wait_log 'windows asked to close' "$HWORK/wm.log" 50 || true
	sleep 1
	_xb_up=0
	[ -n "$HXB" ] && kill -0 "$HXB" 2>/dev/null && _xb_up=1
	wait "$HWM" 2>/dev/null || true
	_took=$(( $(date +%s) - _t0 ))
	LEG_PIDS=$(echo " $LEG_PIDS " | sed "s/ $HWM / /; s/^ *//; s/ *$//")
	_lines() {
		grep -E '^(CLOSED|DONE)$' "$1" 2>/dev/null | tr '\n' ' '
	}
	# Asked in turns: a window that comes late has its own line.
	_asked=$(sed -n 's/.*stop: \([0-9]*\) windows asked to close/\1/p' \
	    "$HWORK/wm.log" | awk '{ n += $1 } END { print n + 0 }')
	if [ "$(_lines "$HWORK/wl.out")" = "CLOSED DONE " ] &&
	    [ "$_asked" -eq 3 ]; then
		pass "SIGTERM: a host window closed, its program out on its own"
	else
		echo "    $_asked asked, wl: $(_lines "$HWORK/wl.out")"
		fail "SIGTERM: a host window closed, its program out on its own"
	fi
	if [ "$(_lines "$HWORK/hung.out")" = "CLOSED " ] &&
	    [ "$_took" -ge 4 ] && [ "$_took" -lt 19 ] &&
	    grep -q 'stop: 1 closed, 0 killed' "$HWORK/wm.log"; then
		pass "SIGTERM: a hung client holds the close wait, then SIGHUP"
	else
		echo "    took ${_took} s, hung: $(_lines "$HWORK/hung.out")"
		fail "SIGTERM: a hung client holds the close wait, then SIGHUP"
	fi
	if [ "$(_lines "$HWORK/xa.out")" = "CLOSED DONE " ]; then
		pass "SIGTERM: an X window that takes WM_DELETE_WINDOW closed"
	else
		sed 's/^/    /' "$HWORK/xa.out" | tail -4
		fail "SIGTERM: an X window that takes WM_DELETE_WINDOW closed"
	fi
	if [ "$_xb_up" -eq 1 ] && ! grep -q '^CLOSED' "$HWORK/xb.out"; then
		pass "SIGTERM: an X window that takes none is not killed for it"
	else
		sed 's/^/    /' "$HWORK/xb.out" | tail -4
		fail "SIGTERM: an X window that takes none is not killed for it"
	fi
	leg_stop $HXA $HXB
	rm -rf "$HWORK"
fi

# ── Test 11i: X windows mapped at once, each managed ──
#
# Xwayland pairs an X window with its wl_surface through two sockets:
# the X11 WL_SURFACE_SERIAL message and the Wayland commit.  With
# windows mapped together the xwm reads a serial after the commit that
# carried the buffer; a window that draws once never commits again, and
# wlroots, which maps on a commit, never mapped it.  Two clients at once,
# then six; every one takes WM_DELETE_WINDOW (-D), so the end's count of
# windows asked is the count of windows managed, and each says CLOSED.

echo ""
echo "--- test 11i: X windows mapped at once, each managed ---"

if [ ! -x "$XCLIENT" ] || ! command -v Xwayland > /dev/null 2>&1; then
	skip_note "need Xwayland and x11_test_client" 2
else
	MWORK=$(mktemp -d /tmp/swmxmap.XXXXXX)
	leg_dir "$MWORK"
	leg_conf "$MWORK"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$MWORK" \
	"$SWM_WL" -f "$MWORK/swm.conf" > "$MWORK/wm.log" 2>&1 &
	MWM=$!
	leg_started "$MWM"
	MDISP=""
	wait_log 'XWayland ready on :' "$MWORK/wm.log" 100 &&
	    MDISP=$(sed -n 's/.*XWayland ready on \(:[0-9]*\).*/\1/p' \
	    "$MWORK/wm.log" | head -1)
	MXP=""
	# _xmap <first> <last>: clients first..last, started together.
	_xmap() {
		_n=$1
		while [ "$_n" -le "$2" ]; do
			env DISPLAY="$MDISP" "$XCLIENT" -D -t "xmap$_n" \
			    -d 60000 > "$MWORK/x$_n.out" 2>&1 &
			MXP="$MXP $!"
			leg_started "$!"
			_n=$((_n + 1))
		done
		_n=$1
		while [ "$_n" -le "$2" ]; do
			wait_log '^FOCUS_IN' "$MWORK/x$_n.out" 50 || true
			_n=$((_n + 1))
		done
	}
	if [ -n "$MDISP" ]; then
		_xmap 1 2
		_xmap 3 8
	fi
	kill "$MWM" 2>/dev/null || true
	wait "$MWM" 2>/dev/null || true
	LEG_PIDS=$(echo " $LEG_PIDS " | sed "s/ $MWM / /; s/^ *//; s/ *$//")
	_asked=$(sed -n 's/.*stop: \([0-9]*\) windows asked to close/\1/p' \
	    "$MWORK/wm.log" | awk '{ n += $1 } END { print n + 0 }')
	# _closed <first> <last>: how many of first..last said CLOSED.
	_closed() {
		_c=0
		_n=$1
		while [ "$_n" -le "$2" ]; do
			grep -q '^CLOSED' "$MWORK/x$_n.out" && _c=$((_c + 1))
			_n=$((_n + 1))
		done
		echo "$_c"
	}
	if [ "$(_closed 1 2)" -eq 2 ]; then
		pass "two X windows mapped at once, each managed"
	else
		echo "    $(_closed 1 2) of 2 closed, $_asked asked"
		fail "two X windows mapped at once, each managed"
	fi
	if [ "$(_closed 3 8)" -eq 6 ] && [ "$_asked" -eq 8 ]; then
		pass "six X windows mapped at once, each managed"
	else
		echo "    $(_closed 3 8) of 6 closed, $_asked asked"
		fail "six X windows mapped at once, each managed"
	fi
	leg_stop $MXP
	rm -rf "$MWORK"
fi

# ── Test 11j: Chromium has SIGHUP at the end, no close ──
#
# Chromium's browser takes each window's close as the user's close of
# that window and drops it from its session: only the last is restored.
# The end sends SIGHUP to it alone instead (wl_close.c wl_close_hup),
# its quit, which saves every window.  Two programs named chromium: an
# X11 client that takes WM_DELETE_WINDOW, and a Wayland client.
# Neither says CLOSED; each ends on SIGHUP (status 129).

echo ""
echo "--- test 11j: SIGTERM: Chromium has SIGHUP, no close ---"

if [ ! -x "$XCLIENT" ] || ! command -v Xwayland > /dev/null 2>&1; then
	skip_note "need Xwayland and x11_test_client" 2
else
	CWORK=$(mktemp -d /tmp/swmchr.XXXXXX)
	leg_dir "$CWORK"
	leg_conf "$CWORK"
	mkdir "$CWORK/x" "$CWORK/w"
	cp "$XCLIENT" "$CWORK/x/chromium"
	cp "$TEST_CLIENT" "$CWORK/w/chromium"
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$CWORK" \
	"$SWM_WL" -f "$CWORK/swm.conf" > "$CWORK/wm.log" 2>&1 &
	CWM=$!
	leg_started "$CWM"
	CDISP=""
	wait_log 'XWayland ready on :' "$CWORK/wm.log" 100 &&
	    CDISP=$(sed -n 's/.*XWayland ready on \(:[0-9]*\).*/\1/p' \
	    "$CWORK/wm.log" | head -1)
	CSOCK=$(wl_socket "$CWORK/wm.log" "$CWORK" 50 "$CWM") || CSOCK=""
	CX=""
	CW=""
	if [ -n "$CDISP" ] && [ -n "$CSOCK" ]; then
		env DISPLAY="$CDISP" "$CWORK/x/chromium" -D -t chr_x \
		    -d 60000 > "$CWORK/x.out" 2>&1 &
		CX=$!
		leg_started "$CX"
		env -u DISPLAY WAYLAND_DISPLAY="$CSOCK" \
		    XDG_RUNTIME_DIR="$CWORK" \
		    "$CWORK/w/chromium" -t chr_w -d 60000 > "$CWORK/w.out" 2>&1 &
		CW=$!
		leg_started "$CW"
		wait_log '^FOCUS_IN' "$CWORK/x.out" 50 || true
		wait_log '^MAPPED' "$CWORK/w.out" 50 || true
	fi
	kill "$CWM" 2>/dev/null || true
	wait_log 'windows asked to close' "$CWORK/wm.log" 50 || true
	_xst=0
	_wst=0
	[ -n "$CX" ] && { wait "$CX" 2>/dev/null || _xst=$?; }
	[ -n "$CW" ] && { wait "$CW" 2>/dev/null || _wst=$?; }
	wait "$CWM" 2>/dev/null || true
	LEG_PIDS=$(echo " $LEG_PIDS " | sed "s/ $CWM / /; s/ $CX / /; \
	    s/ $CW / /; s/^ *//; s/ *$//")
	if [ "$_xst" -eq 129 ] && ! grep -q '^CLOSED' "$CWORK/x.out"; then
		pass "SIGTERM: Chromium's X11 windows: SIGHUP, no close"
	else
		echo "    status $_xst"
		sed 's/^/    /' "$CWORK/x.out" | tail -4
		fail "SIGTERM: Chromium's X11 windows: SIGHUP, no close"
	fi
	if [ "$_wst" -eq 129 ] && ! grep -q '^CLOSED' "$CWORK/w.out"; then
		pass "SIGTERM: Chromium's Wayland window: SIGHUP, no close"
	else
		echo "    status $_wst"
		sed 's/^/    /' "$CWORK/w.out" | tail -4
		fail "SIGTERM: Chromium's Wayland window: SIGHUP, no close"
	fi
	rm -rf "$CWORK"
fi

# ── Test 12: manual regions (region = screen[N]:WxH+X+Y) ────────────
#
# Fresh compositor instance: one output carved into two side-by-side
# regions.  A client tiles into region 1 and must be confined to the
# left half; the empty right region stays black.  The bar is enabled
# here: each region must draw its own bar (spectrwm bar-per-region),
# verified as rendered text pixels in each region's top strip.

echo ""
echo "--- test 12: manual region split ---"

if [ -z "$GRIM" ]; then
	skip_note "no pixel capture available" 2
else
	RWORK=$(mktemp -d /tmp/swmreg.XXXXXX)
	cat > "$RWORK/swm.conf" <<EOF
bar_enabled		= 1
bar_font		= Terminus (TTF):pixelsize=22:antialias=false
session_default		= host
wayland_output_width	= 2560
wayland_output_height	= 1600
region			= screen[1]:1280x1600+0+0
region			= screen[1]:1280x1600+1280+0
EOF
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$RWORK" \
	"$SWM_WL" -f "$RWORK/swm.conf" > "$RWORK/wm.log" 2>&1 &
	RWM=$!

	_i=0
	RSOCK=""
	while [ $_i -lt 50 ]; do
		RSOCK=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' \
		    "$RWORK/wm.log" | head -1)
		[ -n "$RSOCK" ] && [ -S "$RWORK/$RSOCK" ] && break
		RSOCK=""
		sleep 0.1
		_i=$((_i + 1))
	done

	if [ -z "$RSOCK" ]; then
		fail "region-split compositor did not start"
	else
		env -u DISPLAY \
		WAYLAND_DISPLAY="$RSOCK" \
		XDG_RUNTIME_DIR="$RWORK" \
		"$TEST_CLIENT" -t region_test -d 20000 \
		    > /dev/null 2>&1 &
		RCLIENT=$!
		sleep 2

		env -u DISPLAY \
		WAYLAND_DISPLAY="$RSOCK" \
		XDG_RUNTIME_DIR="$RWORK" \
		"$GRIM" -t ppm "$RWORK/shot.ppm" 2>>"$RWORK/wm.log" || true
		env -u DISPLAY \
		WAYLAND_DISPLAY="$RSOCK" \
		XDG_RUNTIME_DIR="$RWORK" \
		"$GRIM" -t png "$SHOTS/e2e_13_region_split.png" \
		    2>>"$RWORK/wm.log" || true

		_left=ok
		_right=ok
		"$PPM_REGION" "$RWORK/shot.ppm" 100 100 1180 1500 \
		    > "$RWORK/l.txt" 2>&1 || _left=bad
		"$PPM_REGION" "$RWORK/shot.ppm" 1380 100 2400 1500 1 \
		    > "$RWORK/r.txt" 2>&1 && _right=bad

		if [ "$_left" = ok ] && [ "$_right" = ok ]; then
			pass "client confined to its region"
		else
			cat "$RWORK/l.txt" "$RWORK/r.txt" 2>/dev/null || true
			fail "region split wrong (left=$_left right=$_right)"
		fi

		# Bar per region: both top strips carry rendered bar
		# text (sparse lit pixels on the black bar background).
		_lbar=ok
		_rbar=ok
		"$PPM_REGION" "$RWORK/shot.ppm" 2 2 1278 24 0.05 40 \
		    > "$RWORK/lb.txt" 2>&1 || _lbar=bad
		"$PPM_REGION" "$RWORK/shot.ppm" 1282 2 2558 24 0.05 40 \
		    > "$RWORK/rb.txt" 2>&1 || _rbar=bad

		if [ "$_lbar" = ok ] && [ "$_rbar" = ok ]; then
			pass "bar rendered on each region"
		else
			cat "$RWORK/lb.txt" "$RWORK/rb.txt" 2>/dev/null || true
			fail "bar missing (left=$_lbar right=$_rbar)"
		fi

		kill "$RCLIENT" 2>/dev/null || true
		wait "$RCLIENT" 2>/dev/null || true
	fi

	kill "$RWM" 2>/dev/null || true
	_i=0
	while [ $_i -lt 50 ]; do
		kill -0 "$RWM" 2>/dev/null || break
		sleep 0.1
		_i=$((_i + 1))
	done
	wait "$RWM" 2>/dev/null || true
	rm -rf "$RWORK"
fi

# ── Test 13: transient stacking ─────────────────────────────────────
#
# A transient rides its main window's group: focusing an unrelated
# window must cover the dialog together with its main.  Fresh
# instance, max layout, two clients with distinct fill colors — the
# dialog's color must vanish from the frame when the unrelated
# window has focus, and return when its group is refocused.

echo ""
echo "--- test 13: transient stacking ---"

if [ -z "$GRIM" ] || [ -z "$WTYPE" ]; then
	skip_note "need grim + wtype" 3
else
	TWORK=$(mktemp -d /tmp/swmtrans.XXXXXX)
	cat > "$TWORK/swm.conf" <<EOF
bar_enabled		= 0
session_default		= host
wayland_output_width	= 1280
wayland_output_height	= 800
bind[cycle_layout]	= MOD+space
bind[focus_prev]	= MOD+k
bind[fullscreen_toggle]	= MOD+e
EOF
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$TWORK" \
	"$SWM_WL" -f "$TWORK/swm.conf" > "$TWORK/wm.log" 2>&1 &
	TWM=$!

	_i=0
	TSOCK=""
	while [ $_i -lt 50 ]; do
		TSOCK=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' \
		    "$TWORK/wm.log" | head -1)
		[ -n "$TSOCK" ] && [ -S "$TWORK/$TSOCK" ] && break
		TSOCK=""
		sleep 0.1
		_i=$((_i + 1))
	done

	if [ -z "$TSOCK" ]; then
		fail "transient-test compositor did not start"
		TCA=""
		TCB=""
	else
		# Client A: orange main + orange 160x120 dialog.
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$TEST_CLIENT" -C -t par -c cc4400 -d 30000 \
		    > /dev/null 2>&1 &
		TCA=$!
		sleep 2

		# Client B: green, unrelated, focused on map.
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$TEST_CLIENT" -t other -c 00cc44 -d 30000 \
		    > /dev/null 2>&1 &
		TCB=$!
		sleep 2

		# vertical -> horizontal -> max: B fills the region.
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$WTYPE" -M alt -P space -p space -m alt \
		    2>>"$TWORK/wtype.err"
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$WTYPE" -M alt -P space -p space -m alt \
		    2>>"$TWORK/wtype.err"
		sleep 2

		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$GRIM" -t ppm "$TWORK/shot.ppm" 2>>"$TWORK/wm.log" \
		    || true
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$GRIM" -t png "$SHOTS/e2e_14_transient_behind.png" \
		    2>>"$TWORK/wm.log" || true

		# B (green) on top, orange group — dialog included —
		# fully covered.
		_green=ok
		_orange=ok
		"$PPM_REGION" -c 00cc44 "$TWORK/shot.ppm" 20 20 1260 780 \
		    > "$TWORK/g.txt" 2>&1 || _green=bad
		"$PPM_REGION" -c cc4400 "$TWORK/shot.ppm" 20 20 1260 780 \
		    0.5 > "$TWORK/o.txt" 2>&1 && _orange=bad

		if [ "$_green" = ok ] && [ "$_orange" = ok ]; then
			pass "transient covered by unrelated window"
		else
			cat "$TWORK/g.txt" "$TWORK/o.txt" 2>/dev/null || true
			fail "transient still visible (green=$_green orange=$_orange)"
		fi

		# Refocus the dialog's group: orange returns on top.
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$WTYPE" -M alt -P k -p k -m alt 2>>"$TWORK/wtype.err"
		sleep 2

		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$GRIM" -t ppm "$TWORK/shot.ppm" 2>>"$TWORK/wm.log" \
		    || true
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$GRIM" -t png "$SHOTS/e2e_15_transient_refocus.png" \
		    2>>"$TWORK/wm.log" || true

		_orange2=ok
		"$PPM_REGION" -c cc4400 "$TWORK/shot.ppm" 20 20 1260 780 \
		    > "$TWORK/o2.txt" 2>&1 || _orange2=bad

		if [ "$_orange2" = ok ]; then
			pass "refocused group raises above unrelated window"
		else
			cat "$TWORK/o2.txt" 2>/dev/null || true
			fail "group did not raise on refocus"
		fi

		# Fullscreen reparents the window's scene tree out of
		# tile_tree; the restack chain must survive fullscreen
		# plus focus changes without tripping wlroots's
		# same-parent assert.
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$WTYPE" -M alt -P e -p e -m alt 2>>"$TWORK/wtype.err"
		sleep 1
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$WTYPE" -M alt -P k -p k -m alt 2>>"$TWORK/wtype.err"
		sleep 1
		env -u DISPLAY WAYLAND_DISPLAY="$TSOCK" \
		    XDG_RUNTIME_DIR="$TWORK" \
		    "$WTYPE" -M alt -P e -p e -m alt 2>>"$TWORK/wtype.err"
		sleep 1

		if kill -0 "$TWM" 2>/dev/null; then
			pass "restack survives fullscreen toggles"
		else
			fail "compositor died during fullscreen restack"
		fi

		kill "$TCA" "$TCB" 2>/dev/null || true
		wait "$TCA" "$TCB" 2>/dev/null || true
	fi

	kill "$TWM" 2>/dev/null || true
	_i=0
	while [ $_i -lt 50 ]; do
		kill -0 "$TWM" 2>/dev/null || break
		sleep 0.1
		_i=$((_i + 1))
	done
	wait "$TWM" 2>/dev/null || true
	rm -rf "$TWORK"
fi

# ── Test 14: wl_testapp instrument ──────────────────────────────────
#
# The scriptable test app: checkerboard with corner markers proves
# exact size/position on screen, keystroke echo proves input routing,
# the transient command proves dialog handling, and the fullscreen
# command proves client state requests are honored.

echo ""
echo "--- test 14: wl_testapp instrument ---"

if [ -z "$GRIM" ] || [ -z "$WTYPE" ] || [ ! -x "$TESTAPP" ]; then
	skip_note "need grim + wtype + wl_testapp" 6
else
	AWORK=$(mktemp -d /tmp/swmtapp.XXXXXX)
	cat > "$AWORK/swm.conf" <<EOF
bar_enabled		= 0
session_default		= host
wayland_output_width	= 1280
wayland_output_height	= 800
EOF
	WLR_BACKENDS=headless \
	WLR_RENDERER="${WLR_RENDERER:-pixman}" \
	XDG_RUNTIME_DIR="$AWORK" \
	"$SWM_WL" -f "$AWORK/swm.conf" > "$AWORK/wm.log" 2>&1 &
	AWM=$!

	_i=0
	ASOCK=""
	while [ $_i -lt 50 ]; do
		ASOCK=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' \
		    "$AWORK/wm.log" | head -1)
		[ -n "$ASOCK" ] && [ -S "$AWORK/$ASOCK" ] && break
		ASOCK=""
		sleep 0.1
		_i=$((_i + 1))
	done

	TAPP=""
	if [ -z "$ASOCK" ]; then
		fail "testapp compositor did not start"
	else
		mkfifo "$AWORK/cmd"
		exec 8<>"$AWORK/cmd"
		env -u DISPLAY WAYLAND_DISPLAY="$ASOCK" \
		    XDG_RUNTIME_DIR="$AWORK" \
		    "$TESTAPP" -t instrument -c 336699 \
		    < "$AWORK/cmd" > "$AWORK/app.log" 2>&1 &
		TAPP=$!
		sleep 2

		if grep -q 'MAPPED' "$AWORK/app.log" &&
		    grep -q 'CONFIGURED 1278x798' "$AWORK/app.log"; then
			pass "testapp mapped and tiled at reported size"
		else
			sed 's/^/    /' "$AWORK/app.log" | head -6
			fail "testapp did not map/tile"
		fi

		# Corner markers at the reported geometry: window at
		# (1,1) size 1278x798 -> markers land at fixed spots.
		env -u DISPLAY WAYLAND_DISPLAY="$ASOCK" \
		    XDG_RUNTIME_DIR="$AWORK" \
		    "$GRIM" -t ppm "$AWORK/shot.ppm" 2>>"$AWORK/wm.log" \
		    || true
		env -u DISPLAY WAYLAND_DISPLAY="$ASOCK" \
		    XDG_RUNTIME_DIR="$AWORK" \
		    "$GRIM" -t png "$SHOTS/e2e_16_testapp.png" \
		    2>>"$AWORK/wm.log" || true
		_c=ok
		"$PPM_REGION" -c ff0000 "$AWORK/shot.ppm" 3 3 20 20 90 \
		    > "$AWORK/c1.txt" 2>&1 || _c=bad
		"$PPM_REGION" -c 00ff00 "$AWORK/shot.ppm" 1259 3 1276 20 90 \
		    > "$AWORK/c2.txt" 2>&1 || _c=bad
		"$PPM_REGION" -c 0000ff "$AWORK/shot.ppm" 3 779 20 796 90 \
		    > "$AWORK/c3.txt" 2>&1 || _c=bad
		"$PPM_REGION" -c ffffff "$AWORK/shot.ppm" 1259 779 1276 796 \
		    90 > "$AWORK/c4.txt" 2>&1 || _c=bad
		if [ "$_c" = ok ]; then
			pass "corner markers at exact reported geometry"
		else
			cat "$AWORK"/c?.txt 2>/dev/null | sed 's/^/    /'
			fail "corner markers misplaced — size/position wrong"
		fi

		# Keystroke echo: inject a plain key, expect the keysym.
		env -u DISPLAY WAYLAND_DISPLAY="$ASOCK" \
		    XDG_RUNTIME_DIR="$AWORK" \
		    "$WTYPE" -P a -p a 2>>"$AWORK/wtype.err"
		sleep 1
		if grep -q 'KEY press a' "$AWORK/app.log"; then
			pass "keystroke echoed with keysym"
		else
			fail "keystroke did not reach the app"
		fi

		# Transient command: dialog at requested size, its own
		# red corner marker lands near the parent's center.
		echo "transient 300x200 stripes" >&8
		sleep 2
		if grep -q 'TRANSIENT_MAPPED 300x200' "$AWORK/app.log"; then
			pass "transient command mapped at requested size"
		else
			fail "transient did not map"
		fi
		env -u DISPLAY WAYLAND_DISPLAY="$ASOCK" \
		    XDG_RUNTIME_DIR="$AWORK" \
		    "$GRIM" -t ppm "$AWORK/shot.ppm" 2>>"$AWORK/wm.log" \
		    || true
		if "$PPM_REGION" -c ff0000 "$AWORK/shot.ppm" 300 200 980 600 \
		    0.05 5 > "$AWORK/d.txt" 2>&1; then
			pass "transient renders centered on parent"
		else
			cat "$AWORK/d.txt" 2>/dev/null | sed 's/^/    /'
			fail "transient marker not found near center"
		fi

		# Fullscreen request honored (spectrwm _NET_WM_STATE).
		echo "fullscreen 1" >&8
		sleep 1
		if grep -q 'CONFIGURED 1280x800 fullscreen' "$AWORK/app.log"; then
			pass "client fullscreen request honored"
		else
			grep CONFIGURED "$AWORK/app.log" | tail -2 | \
			    sed 's/^/    /'
			fail "fullscreen request ignored"
		fi

		echo "quit" >&8
		sleep 1
		exec 8>&-
	fi

	[ -n "$TAPP" ] && kill "$TAPP" 2>/dev/null || true
	kill "$AWM" 2>/dev/null || true
	_i=0
	while [ $_i -lt 50 ]; do
		kill -0 "$AWM" 2>/dev/null || break
		sleep 0.1
		_i=$((_i + 1))
	done
	wait "$AWM" 2>/dev/null || true
	rm -rf "$AWORK"
fi

# ── focus_mode in a workspace switch, as spectrwm's ─────────────────
#
# Two windows on ws 1 with the pointer on the master, two on ws 2 with
# the pointer moved to the stack, back to ws 1.  spectrwm, run on this
# scenario (built from its source, in an Xvfb), keeps the master focused
# under default, hands the stack the focus under follow, and under manual
# never let the pointer focus the master at all, so the stack, the last
# window opened, holds it.  Then a motion on the stack: default and
# follow focus it, manual does not.  Two asserts a mode.
echo ""
echo "--- test 9q: focus_mode in a workspace switch, as spectrwm's ---"

if [ -z "$WLRCTL" ] || [ -z "$WTYPE" ]; then
	skip_note "need wlrctl and wtype" 6
else
	fenv() {
		env -u DISPLAY WAYLAND_DISPLAY="$FSOCK" XDG_RUNTIME_DIR="$FWORK" \
		    "$@" 2>> "$FWORK/wm.log"
	}
	# fwin <name>: a test client of that name, mapped before this returns.
	fwin() {
		leg_spawn "$FWORK" "$FSOCK" "$TEST_CLIENT" -t "$1" -d 60000 \
		    > "$FWORK/$1.log" &
		leg_started "$!"
		wait_log '^MAPPED' "$FWORK/$1.log" 50 || true
	}
	flast() { grep -E '^FOCUS_(IN|OUT)' "$FWORK/$1.log" | tail -1; }
	# fptr <x> <y>: the pointer there, from the corner (moves are relative).
	fptr() {
		fenv "$WLRCTL" pointer move -9000 -9000
		fenv "$WLRCTL" pointer move "$1" "$2"
	}
	# fsettle: the focus events of a step have been written, or none come.
	fsettle() { sleep 0.5; }
	for _mode in default follow manual; do
		FWORK=$(mktemp -d /tmp/swmfocus.XXXXXX)
		leg_dir "$FWORK"
		leg_conf "$FWORK"
		printf 'focus_mode\t\t= %s\n' "$_mode" >> "$FWORK/swm.conf"
		WLR_BACKENDS=headless \
		WLR_RENDERER="${WLR_RENDERER:-pixman}" \
		XDG_RUNTIME_DIR="$FWORK" \
		"$SWM_WL" -f "$FWORK/swm.conf" > "$FWORK/wm.log" 2>&1 &
		FWM=$!
		leg_started "$FWM"
		FSOCK=$(wl_socket "$FWORK/wm.log" "$FWORK" 100) || true
		if [ -z "$FSOCK" ]; then
			tail -5 "$FWORK/wm.log" | sed 's/^/    /'
			fail "$_mode: back on ws 1, the focus is where spectrwm's is"
			fail "$_mode: a motion on the stack does what spectrwm's does"
			continue
		fi
		fwin m1; fwin s1
		fptr 300 400; fsettle
		fenv "$WTYPE" -M alt -k 2 -m alt
		wait_log 'workspace 2 shown' "$FWORK/wm.log" 50 || true
		fwin m2; fwin s2
		fptr 1000 400; fsettle
		_n=$(lines_matching "$FWORK/wm.log" 'workspace 1 shown')
		fenv "$WTYPE" -M alt -k 1 -m alt
		wait_lines_above "$FWORK/wm.log" 'workspace 1 shown' "$_n" 50 || true
		fsettle
		case "$_mode" in
		default)	_want="FOCUS_IN FOCUS_OUT" ;;	# m1 s1
		follow|manual)	_want="FOCUS_OUT FOCUS_IN" ;;
		esac
		if [ "$(flast m1) $(flast s1)" = "$_want" ]; then
			pass "$_mode: back on ws 1, the focus is where spectrwm's is"
		else
			echo "    m1: $(flast m1), s1: $(flast s1), want $_want" \
			    | sed 's/^/    /'
			fail "$_mode: back on ws 1, the focus is where spectrwm's is"
		fi
		fenv "$WLRCTL" pointer move 2 0; fsettle
		if [ "$(flast m1) $(flast s1)" = "FOCUS_OUT FOCUS_IN" ]; then
			pass "$_mode: a motion on the stack does what spectrwm's does"
		else
			echo "    m1: $(flast m1), s1: $(flast s1)" | sed 's/^/    /'
			fail "$_mode: a motion on the stack does what spectrwm's does"
		fi
		leg_stop $LEG_PIDS
	done
fi

# ── Summary ─────────────────────────────────────────────────────────

echo ""
if [ -n "$GRIM" ]; then
	echo "screenshots (review these):"
	ls "$SHOTS"/e2e_*.png 2>/dev/null | sed 's/^/  /'
	echo ""
fi
tally_done
