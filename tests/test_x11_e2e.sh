#!/bin/sh
# swm-x11 e2e: Xvfb + real XCB clients + rendered-pixel verification.
# Mirrors the wayland tour's transient-stacking test: a dialog rides
# its main window's group — focusing an unrelated window covers (or
# unmaps, in max layout) the dialog together with its main, and
# refocusing the group brings both back.
#
# usage: test_x11_e2e.sh <swm-x11> <x11_test_client> <ppm_region>

set -u

SWM_X11="$1"
CLIENT="$2"
PPM="$3"

PASS=0
FAIL=0
TOTAL=0

pass() { PASS=$((PASS + 1)); TOTAL=$((TOTAL + 1)); printf "  PASS: %s\n" "$1"; }
fail() { FAIL=$((FAIL + 1)); TOTAL=$((TOTAL + 1)); printf "  FAIL: %s\n" "$1"; }

for tool in Xvfb xdotool import; do
	command -v "$tool" >/dev/null 2>&1 || {
		echo "SKIP: $tool not available"; exit 0; }
done

WORK=$(mktemp -d /tmp/swmx11.XXXXXX)
SHOTS="$(cd "$(dirname "$0")" && pwd)/screenshots"
mkdir -p "$SHOTS"
XVFB_PID=""
WM_PID=""
CA=""
CB=""

cleanup() {
	[ -n "$CA" ] && kill "$CA" 2>/dev/null
	[ -n "$CB" ] && kill "$CB" 2>/dev/null
	[ -n "$WM_PID" ] && kill "$WM_PID" 2>/dev/null
	[ -n "$XVFB_PID" ] && kill "$XVFB_PID" 2>/dev/null
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

echo "=== swm-x11 e2e tests ==="

# ── Xvfb on a free display ──────────────────────────────────────────
Xvfb -displayfd 3 -screen 0 1280x800x24 3>"$WORK/displaynum" \
    > "$WORK/xvfb.log" 2>&1 &
XVFB_PID=$!
_i=0
DPY=""
while [ $_i -lt 50 ]; do
	DPY=$(head -1 "$WORK/displaynum" 2>/dev/null || true)
	[ -n "$DPY" ] && break
	sleep 0.1
	_i=$((_i + 1))
done
if [ -z "$DPY" ]; then
	fail "Xvfb did not start"
	echo "--- $PASS/$TOTAL passed ---"
	exit 1
fi
DPY=":$DPY"
pass "Xvfb up on $DPY"

# ── swm-x11 ─────────────────────────────────────────────────────────
cat > "$WORK/swm.conf" <<EOF
bar_enabled		= 0
bind[cycle_layout]	= MOD+space
bind[focus_prev]	= MOD+k
EOF

env -u WAYLAND_DISPLAY -u LD_PRELOAD DISPLAY="$DPY" \
    "$SWM_X11" -c "$WORK/swm.conf" > "$WORK/wm.log" 2>&1 &
WM_PID=$!
sleep 2

if kill -0 "$WM_PID" 2>/dev/null; then
	pass "swm-x11 running"
else
	fail "swm-x11 died at startup"
	sed 's/^/    /' "$WORK/wm.log" | head -10
	echo "--- $PASS/$TOTAL passed ---"
	exit 1
fi

key() {
	env -u WAYLAND_DISPLAY DISPLAY="$DPY" xdotool key "$1" \
	    2>>"$WORK/xdotool.err"
	sleep 1
}

snap() {
	env -u WAYLAND_DISPLAY DISPLAY="$DPY" import -depth 8 -window root \
	    "$WORK/shot.ppm" 2>>"$WORK/import.err"
	env -u WAYLAND_DISPLAY DISPLAY="$DPY" import -depth 8 -window root \
	    "$SHOTS/$1.png" 2>>"$WORK/import.err"
}

# ── clients: A (orange, with transient dialog), then B (green) ──────
env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$CLIENT" -C -c cc4400 -t par -d 60000 > "$WORK/ca.log" 2>&1 &
CA=$!
sleep 2
env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$CLIENT" -c 00cc44 -t other -d 60000 > "$WORK/cb.log" 2>&1 &
CB=$!
sleep 2

if grep -q MAPPED "$WORK/ca.log" && grep -q DIALOG_MAPPED "$WORK/ca.log" \
    && grep -q MAPPED "$WORK/cb.log"; then
	pass "clients and dialog mapped"
else
	fail "clients did not map (a: $(head -c 60 "$WORK/ca.log"), b: $(head -c 60 "$WORK/cb.log"))"
fi

# Vertical layout: A left half (orange), B right half (green).
snap x11_01_tiled
_l=ok; _r=ok
"$PPM" -c cc4400 "$WORK/shot.ppm" 20 20 620 780 30 > "$WORK/l.txt" 2>&1 || _l=bad
"$PPM" -c 00cc44 "$WORK/shot.ppm" 660 20 1260 780 30 > "$WORK/r.txt" 2>&1 || _r=bad
if [ "$_l" = ok ] && [ "$_r" = ok ]; then
	pass "vertical tiling renders both clients"
else
	cat "$WORK/l.txt" "$WORK/r.txt" 2>/dev/null | sed 's/^/    /'
	fail "tiling wrong (left=$_l right=$_r)"
fi

# ── transient rides its main's group ────────────────────────────────
# vertical -> horizontal -> max; B (focused last) holds the region.
key alt+space
key alt+space
sleep 1
snap x11_02_transient_behind
_g=ok; _o=ok
"$PPM" -c 00cc44 "$WORK/shot.ppm" 20 20 1260 780 > "$WORK/g.txt" 2>&1 || _g=bad
"$PPM" -c cc4400 "$WORK/shot.ppm" 20 20 1260 780 0.5 > "$WORK/o.txt" 2>&1 && _o=bad
if [ "$_g" = ok ] && [ "$_o" = ok ]; then
	pass "unrelated focused window covers dialog and its main"
else
	cat "$WORK/g.txt" "$WORK/o.txt" 2>/dev/null | sed 's/^/    /'
	fail "transient group visible under unrelated focus (green=$_g orange=$_o)"
fi

# Refocus the dialog's group: orange returns, green gone.
key alt+k
sleep 1
snap x11_03_transient_refocus
_o2=ok; _g2=ok
"$PPM" -c cc4400 "$WORK/shot.ppm" 20 20 1260 780 > "$WORK/o2.txt" 2>&1 || _o2=bad
"$PPM" -c 00cc44 "$WORK/shot.ppm" 20 20 1260 780 0.5 > "$WORK/g2.txt" 2>&1 && _g2=bad
if [ "$_o2" = ok ] && [ "$_g2" = ok ]; then
	pass "refocused group returns with its dialog"
else
	cat "$WORK/o2.txt" "$WORK/g2.txt" 2>/dev/null | sed 's/^/    /'
	fail "group did not return on refocus (orange=$_o2 green=$_g2)"
fi

# ── clean shutdown ──────────────────────────────────────────────────
kill "$CA" "$CB" 2>/dev/null
wait "$CA" "$CB" 2>/dev/null
CA=""; CB=""

kill -TERM "$WM_PID" 2>/dev/null
_i=0
_exited=0
while [ $_i -lt 50 ]; do
	if ! kill -0 "$WM_PID" 2>/dev/null; then
		_exited=1
		break
	fi
	sleep 0.1
	_i=$((_i + 1))
done
if [ "$_exited" -eq 1 ]; then
	wait "$WM_PID" 2>/dev/null
	_st=$?
	if [ "$_st" -le 128 ]; then
		pass "swm-x11 exited cleanly (status $_st)"
	else
		fail "swm-x11 died on signal $((_st - 128))"
	fi
	WM_PID=""
else
	fail "swm-x11 did not exit on SIGTERM"
fi

echo ""
echo "screenshots (review these):"
ls "$SHOTS"/x11_*.png 2>/dev/null | sed 's/^/  /'
echo ""
echo "--- $PASS/$TOTAL passed ---"
[ "$FAIL" -gt 0 ] && exit 1
exit 0
