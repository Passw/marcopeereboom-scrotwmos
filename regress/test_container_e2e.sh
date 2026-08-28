#!/bin/sh
#
# Container e2e: the REAL deployment path.  swm-wl runs under sudo
# (privsep monitor + unprivileged compositor), the session daemon
# runs inside a container (namespaces, pivot_root, read-only /home),
# and real applications — gvim, foot, firefox, chromium — are spawned
# through keybind → bus → scrotwmd fork, then verified by capturing
# the rendered output with grim.
#
# Requires: passwordless sudo, a rootfs (ROOTFS env, default
# /home/user/scrotwmos-root), grim, wtype, and the applications in
# the rootfs.  Skips cleanly when anything is missing — but when it
# runs, it exercises what `make check` cannot: the privsep launch,
# the container mount/env policy, and GPU-node renderer selection.
#
# Usage: sh test_container_e2e.sh <swm-wl> <scrotwmd> <wl_test_client>
#

set -u

SWM_WL="${1:?usage: $0 <swm-wl> <scrotwmd> <wl_test_client>}"
SCROTWMD="${2:?usage: $0 <swm-wl> <scrotwmd> <wl_test_client>}"
TEST_CLIENT="${3:?usage: $0 <swm-wl> <scrotwmd> <wl_test_client>}"
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"

PASS=0
FAIL=0
TOTAL=0
WM_PID=""

SHOTS="$(cd "$(dirname "$0")" && pwd)/screenshots"
WORKDIR=$(mktemp -d /tmp/swmct.XXXXXX)
LOG="$WORKDIR/wm.log"

cleanup() {
	if [ -n "$WM_PID" ]; then
		sudo -n kill "$WM_PID" 2>/dev/null || true
		_i=0
		while [ $_i -lt 50 ]; do
			sudo -n kill -0 "$WM_PID" 2>/dev/null || break
			sleep 0.1
			_i=$((_i + 1))
		done
	fi
	# On the skip path nothing ran as root; never prompt for a
	# password from a trap handler.
	rm -rf "$WORKDIR" 2>/dev/null || sudo -n rm -rf "$WORKDIR" || true
	# Remove the cgroup root the run created; a leftover root-owned
	# dir would turn later unprivileged rmdir probes into EACCES.
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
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
	tail -30 "$LOG" 2>/dev/null || true
	printf "  --- end log ---\n"
}

# ── Prerequisites — skip cleanly, this is a privileged test ────────

skip() {
	echo "SKIP: $1"
	exit 0
}

sudo -n true 2>/dev/null || skip "no passwordless sudo"
[ -d "$ROOTFS/usr/bin" ] || skip "no rootfs at $ROOTFS"
GRIM="$(command -v grim 2>/dev/null || true)"
WTYPE="$(command -v wtype 2>/dev/null || true)"
PPM_REGION="$(dirname "$TEST_CLIENT")/ppm_region"
# Absolute: this path is exec'd INSIDE the container, where the
# suite's cwd means nothing.
TESTAPP_BIN="$(cd "$(dirname "$TEST_CLIENT")" && pwd)/wl_testapp"
[ -n "$GRIM" ] || skip "grim not installed"
[ -n "$WTYPE" ] || skip "wtype not installed"
[ -x "$PPM_REGION" ] || skip "ppm_region not built"
[ -x "$TESTAPP_BIN" ] || skip "wl_testapp not built"
[ -x "$ROOTFS/usr/bin/gvim" ] || skip "gvim not in rootfs"
[ -x "$ROOTFS/usr/bin/foot" ] || skip "foot not in rootfs"

SWM_WL="$(cd "$(dirname "$SWM_WL")" && pwd)/$(basename "$SWM_WL")"
SCROTWMD="$(cd "$(dirname "$SCROTWMD")" && pwd)/$(basename "$SCROTWMD")"

mkdir -p "$SHOTS"
rm -f "$SHOTS"/ct_*.png

# ── Config mirroring the real deployment ────────────────────────────
#
# Read-only /home is the deployment's isolation policy; browsers get
# ephemeral profiles in the container tmpfs (a read-only \$HOME means
# host profile locks and unwritable config dirs otherwise).  chromium
# additionally needs its wayland ozone backend selected — there is no
# X server inside a session.

cat > "$WORKDIR/swm.conf" <<EOF
bar_font		= Terminus (TTF):pixelsize=22:antialias=false
wayland_output_width	= 2560
wayland_output_height	= 1600
session_isolation[test]	= container
session_rootfs[test]	= $ROOTFS
session_daemon[test]	= $SCROTWMD
session_net[test]	= host
session_gpu[test]	= 1
session_mount[test]	= /home/user /home/user ro
session_env[test]	= HOME=/home/user
session_env[test]	= USER=marco
session_env[test]	= SHELL=/bin/loksh
session_env[test]	= TERM=xterm-256color
session_env[test]	= LANG=en_US.UTF-8
session_env[test]	= XKB_DEFAULT_LAYOUT=us
session_env[test]	= XDG_RUNTIME_DIR=/tmp
session_env[test]	= MOZ_ENABLE_WAYLAND=1
program[term]		= foot
program[gvspawn]	= gvim -f --clean
bind[gvspawn]		= MOD+Shift+g
program[ffspawn]	= sh -c 'p=\$(mktemp -d); exec firefox --no-remote --profile "\$p" about:blank'
bind[ffspawn]		= MOD+Shift+b
program[crspawn]	= env XDG_CONFIG_HOME=/tmp/cfg XDG_CACHE_HOME=/tmp/cache chromium --ozone-platform=wayland
bind[crspawn]		= MOD+Shift+c
program[rotest]		= sh -c 'touch /home/user/.swmct-ro-canary 2>/dev/null && echo MOUNT-POLICY-RW || echo MOUNT-POLICY-RO; touch /tmp/.swmct-tmp-canary && echo TMP-RW'
bind[rotest]		= MOD+Shift+m
program[tapp]		= $TESTAPP_BIN -t tapp -c 336699 -e 'transient 300x200 stripes'
bind[tapp]		= MOD+Shift+a
bind[ws_5]		= MOD+5
EOF

unset LD_PRELOAD

echo "=== Container E2E Tests ==="
echo ""
echo "compositor: $SWM_WL"
echo "scrotwmd:   $SCROTWMD"
echo "rootfs:     $ROOTFS"
echo "shots:      $SHOTS"
echo ""

sudo env WLR_BACKENDS=headless WLR_RENDERER=pixman \
    XDG_RUNTIME_DIR="$WORKDIR" \
    "$SWM_WL" -f "$WORKDIR/swm.conf" > "$LOG" 2>&1 &

_i=0
while [ $_i -lt 100 ]; do
	WM_PID=$(pgrep -f "swm-wl -f $WORKDIR/swm.conf" | head -1)
	grep -q 'session test: launched' "$LOG" 2>/dev/null && \
	    [ -n "$WM_PID" ] && break
	sleep 0.1
	_i=$((_i + 1))
done

WL_SOCKET=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)

key() {
	_k="$1"
	shift
	_press=""
	_release=""
	for _m in "$@"; do
		_press="$_press -M $_m"
		_release="-m $_m $_release"
	done
	# shellcheck disable=SC2086 — deliberate word splitting.
	sudo env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$WL_SOCKET" \
	    "$WTYPE" $_press -P "$_k" -p "$_k" $_release 2>/dev/null
}

capture_ppm() {
	sudo env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$WL_SOCKET" \
	    "$GRIM" -t ppm "$WORKDIR/shot.ppm" 2>>"$LOG" || true
	sudo chmod 644 "$WORKDIR/shot.ppm" 2>/dev/null || true
}

capture_png() {
	sudo env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$WL_SOCKET" \
	    "$GRIM" -t png "$SHOTS/$1.png" 2>>"$LOG" || true
	sudo chown "$(id -un)" "$SHOTS/$1.png" 2>/dev/null || true
}

shot() {
	_name="$1"
	shift
	if [ $# -lt 4 ]; then
		capture_png "$_name"
		echo "  shot: $_name.png"
		return 0
	fi
	_ok=0
	_tries=0
	while [ "$_tries" -lt 15 ]; do
		capture_ppm
		if "$PPM_REGION" "$WORKDIR/shot.ppm" "$@" \
		    > "$WORKDIR/shot.txt" 2>&1; then
			_ok=1
			break
		fi
		_tries=$((_tries + 1))
		sleep 1
	done
	capture_png "$_name"
	if [ "$_ok" -eq 1 ]; then
		pass "$_name renders"
	else
		cat "$WORKDIR/shot.txt" 2>/dev/null || true
		fail "$_name region ($1,$2)-($3,$4) not as expected"
	fi
}

nmapped() {
	_c=$(grep -cE 'surface [0-9]+ mapped [0-9]+x' "$LOG" 2>/dev/null || true)
	[ -n "$_c" ] || _c=0
	echo "$_c"
}

# wait_mapped <count> <timeout-tenths>
wait_mapped() {
	_i=0
	while [ $_i -lt "$2" ]; do
		[ "$(nmapped)" -ge "$1" ] && return 0
		sleep 0.1
		_i=$((_i + 1))
	done
	return 1
}

# ── Test 1: privsep + container session launches ────────────────────

echo "--- test 1: container session launches (privsep) ---"

if grep -q 'session test: launched' "$LOG"; then
	pass "container session launched"
else
	fail "container session did not launch"
	echo "RESULTS: $PASS/$TOTAL"
	exit 1
fi

if grep -q 'driver=privsep' "$LOG"; then
	pass "privsep driver used"
else
	fail "expected privsep driver"
fi

# ── Test 2: gvim in the container renders ───────────────────────────

echo ""
echo "--- test 2: gvim renders in container ---"

key g alt shift
if wait_mapped 1 300; then
	pass "gvim mapped"
	# Fullscreen tile below the bar; gvim's edit area is white.
	shot ct_01_gvim 200 200 2300 1400
else
	fail "gvim did not map"
fi

# ── Test 3: foot spawns and renders, then closes ────────────────────

echo ""
echo "--- test 3: foot renders in container ---"

key Return alt shift
if wait_mapped 2 300; then
	pass "foot mapped"
	# gvim master left, foot right half.  Prompt in foot's top
	# rows, 1-30% band (text on black; region was gvim-white
	# before foot mapped, black before foot drew).
	shot ct_02_foot 1290 35 1950 85 1 30
else
	fail "foot did not map"
fi

key x alt
sleep 2

# ── Test 4: firefox with an ephemeral profile ───────────────────────

echo ""
echo "--- test 4: firefox renders in container ---"

if [ ! -x "$ROOTFS/usr/bin/firefox" ]; then
	echo "  SKIP: firefox not in rootfs"
else
	key b alt shift
	# Firefox cold start in a container takes tens of seconds.
	if wait_mapped 3 600; then
		pass "firefox mapped"
		shot ct_03_firefox 1350 200 2500 1400
	else
		fail "firefox did not map within 60s"
	fi
fi

# ── Test 5: chromium with wayland ozone + writable profile ─────────

echo ""
echo "--- test 5: chromium renders in container ---"

if [ ! -x "$ROOTFS/usr/bin/chromium" ]; then
	echo "  SKIP: chromium not in rootfs"
else
	key c alt shift
	if wait_mapped 4 600; then
		pass "chromium mapped"
		# Bottom-right quarter after it stacks under firefox.
		shot ct_04_chromium 1350 900 2500 1500
	else
		fail "chromium did not map within 60s"
	fi
fi

# ── Test 5b: wl_testapp inside the container ────────────────────────
#
# The scriptable instrument, host-built, executed from the read-only
# /home mount inside the container.  Its corner markers must survive
# the whole session pixel path (render → scrotwmd frame readback →
# bus SHM → host scene), its keystroke echo proves host wtype →
# compositor → bus KEY → session forwarding end to end, and the -e
# startup command maps a transient through the bus with no command
# channel into the container.  Runs on an empty workspace so the
# geometry is the full region.

echo ""
echo "--- test 5b: wl_testapp in container session ---"

key 5 alt
sleep 1
key a alt shift
_i=0
while [ $_i -lt 300 ]; do
	grep -q 'TRANSIENT_MAPPED 300x200' "$LOG" 2>/dev/null && break
	sleep 0.1
	_i=$((_i + 1))
done
if grep -q 'TRANSIENT_MAPPED 300x200' "$LOG"; then
	pass "testapp + startup transient mapped in container"
else
	fail "testapp/transient did not map"
	cp "$LOG" "$SHOTS/ct_testapp_fail.log" 2>/dev/null || true
fi

# Keystroke echo through the bus: plain key, no bind collision.
key z
sleep 1
if grep -q 'KEY press z' "$LOG"; then
	pass "keystroke forwarded through bus to container app"
else
	fail "keystroke did not reach container app"
fi

# Corner markers through the frame path.  Full-region tile below the
# bar: window near (1, 30) size ~2558x1569; probe boxes are generous
# to absorb font-derived bar height.  The dialog (300x200, centered)
# puts its own red TL marker near the region center.
sleep 1
capture_ppm
capture_png ct_05_testapp
_m=ok
"$PPM_REGION" -c ff0000 "$WORKDIR/shot.ppm" 2 28 30 62 25 \
    > "$WORKDIR/m1.txt" 2>&1 || _m=bad
"$PPM_REGION" -c ffffff "$WORKDIR/shot.ppm" 2528 1556 2558 1598 25 \
    > "$WORKDIR/m2.txt" 2>&1 || _m=bad
if [ "$_m" = ok ]; then
	pass "corner markers survive the session frame path"
else
	cat "$WORKDIR"/m?.txt 2>/dev/null | sed 's/^/    /'
	fail "markers wrong through frame path"
fi

_d=ok
"$PPM_REGION" -c ff0000 "$WORKDIR/shot.ppm" 1000 600 1600 1000 0.1 5 \
    > "$WORKDIR/m3.txt" 2>&1 || _d=bad
if [ "$_d" = ok ]; then
	pass "container transient rendered centered"
else
	cat "$WORKDIR/m3.txt" 2>/dev/null | sed 's/^/    /'
	fail "container transient marker not found"
fi

# ── Test 6: mount policy — ro means ro ──────────────────────────────
#
# The config mounts /home/user read-only.  A session-spawned write
# there must FAIL, and /tmp (container tmpfs) must be writable.  The
# SWM_MOUNT_*/SESSION_MOUNT_* constants have swapped values; copying
# the flag untranslated silently inverted every mount's policy.

echo ""
echo "--- test 6: mount policy (ro is ro, tmp is rw) ---"

key m alt shift
_i=0
while [ $_i -lt 50 ]; do
	grep -qE 'MOUNT-POLICY-(RO|RW)' "$LOG" 2>/dev/null && break
	sleep 0.1
	_i=$((_i + 1))
done

if grep -q 'MOUNT-POLICY-RO' "$LOG"; then
	pass "read-only mount enforced"
elif grep -q 'MOUNT-POLICY-RW' "$LOG"; then
	fail "ro mount is WRITABLE (mount policy inverted)"
	rm -f /home/user/.swmct-ro-canary
else
	fail "mount policy probe did not run"
fi

if grep -q 'TMP-RW' "$LOG"; then
	pass "container /tmp writable"
else
	fail "container /tmp not writable"
fi

# ── Test 7: frame path alive end to end ─────────────────────────────

echo ""
echo "--- test 7: frame path ---"

if grep -q 'first frame' "$LOG"; then
	pass "first frame logged (readback path alive)"
else
	fail "no first-frame log — frame path silent"
fi

# The session's headless output must be resized to the compositor's
# real screen size by OUTPUT_SIZE at session launch — before any
# surface exists — so clients never see the built-in default screen.
if grep -q 'headless output resized to 2560x1600' "$LOG"; then
	pass "session output matches compositor screen (2560x1600)"
else
	grep 'headless output' "$LOG" | head -3 | sed 's/^/    /'
	fail "session output never took the compositor's screen size"
fi

# ── Test 8: shutdown ────────────────────────────────────────────────────────

echo ""
echo "--- test 8: shutdown ---"

sudo kill "$WM_PID" 2>/dev/null || true
_i=0
_exited=0
while [ $_i -lt 80 ]; do
	if ! sudo -n kill -0 "$WM_PID" 2>/dev/null; then
		_exited=1
		break
	fi
	sleep 0.1
	_i=$((_i + 1))
done
WM_PID=""

if [ "$_exited" -eq 1 ]; then
	pass "compositor exited cleanly"
else
	fail "compositor did not exit"
fi

# Nothing referencing this run's unique workdir may survive shutdown —
# monitors, compositors, session daemons, spawned apps, all of it.
# TERM'd app trees may take a moment to die; poll bounded.
_i=0
_left=$(pgrep -f "$WORKDIR" 2>/dev/null || true)
while [ -n "$_left" ] && [ $_i -lt 50 ]; do
	sleep 0.1
	_i=$((_i + 1))
	_left=$(pgrep -f "$WORKDIR" 2>/dev/null || true)
done
if [ -z "$_left" ]; then
	pass "no leftover processes"
else
	fail "leftover processes: $(echo "$_left" | tr '\n' ' ')"
	ps -o pid,user,args -p "$(echo "$_left" | tr '\n' ',')" \
	    2>/dev/null | sed 's/^/    /'
fi

echo ""
echo "screenshots (review these):"
ls "$SHOTS"/ct_*.png 2>/dev/null | sed 's/^/  /'
echo ""
echo "--- $PASS/$TOTAL passed ---"
[ "$FAIL" -gt 0 ] && exit 1
exit 0
