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

# swm-x11 e2e: Xvfb + real XCB clients + rendered-pixel verification.
# Mirrors the wayland tour's transient-stacking test: a dialog rides
# its main window's group — focusing an unrelated window covers (or
# unmaps, in max layout) the dialog together with its main, and
# refocusing the group brings both back.
#
# usage: test_x11_e2e.sh <swm-x11> <x11_test_client> <ppm_region>

set -u

# The live spectrwm session preloads libswmhack into everything;
# it corrupts WM tests through _SWM_WS injection.
unset LD_PRELOAD

SWM_X11="$1"
CLIENT="$2"
PPM="$3"

PLAN=17
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

for tool in Xvfb xdotool import; do
	command -v "$tool" >/dev/null 2>&1 || skip "$tool not available"
done

WORK=$(mktemp -d /tmp/swmx11.XXXXXX)
SHOTS="$(cd "$(dirname "$0")" && pwd)/screenshots"
mkdir -p "$SHOTS"
XVFB_PID=""
WM_PID=""
CA=""
CB=""

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	[ -n "$CA" ] && kill "$CA" 2>/dev/null
	[ -n "$CB" ] && kill "$CB" 2>/dev/null
	[ -n "$WM_PID" ] && kill "$WM_PID" 2>/dev/null
	if [ -n "$XVFB_PID" ]; then
		kill "$XVFB_PID" 2>/dev/null
		sleep 0.3
		kill -9 "$XVFB_PID" 2>/dev/null
	fi
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

echo "=== swm-x11 e2e tests ==="

# ── Xvfb on a free display ──────────────────────────────────────────
if ! xvfb_start 1280x800x24 "$WORK"; then
	fail "Xvfb did not start"
	tally_done
fi
pass "Xvfb up on $DPY"

# ── swm-x11 ─────────────────────────────────────────────────────────
# An autorun program says what it was given: libswmhack first in its
# LD_PRELOAD, its workspace, and no pid.
cat > "$WORK/env.sh" <<'EOF'
#!/bin/sh
printf '%s|%s|%s|%s\n' "${LD_PRELOAD:-}" "${_SWM_WS:-}" "${_SWM_PID:-}" "$$" \
    > "${0%/*}/env.txt"
EOF
chmod 755 "$WORK/env.sh"
cat > "$WORK/swm.conf" <<EOF
bar_enabled		= 0
bind[cycle_layout]	= MOD+space
bind[focus_prev]	= MOD+k
program[late]		= $CLIENT -W 3000 -c 8844ff -t late -d 60000
bind[late]		= MOD+l
autorun			= ws[3]:$CLIENT -W 2000 -c 44ccaa -t auto -d 600000
autorun			= ws[4]:$WORK/env.sh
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
	tally_done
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

# ── transient keeps exclusive focus against client focus juggling ───
#
# GTK/Firefox set input focus back onto the main window around their
# dialogs.  The WM must revert to the transient (with a current
# timestamp — the client's SetInputFocus carries a newer time than
# the WM's last event).  Keys must land on the dialog.

kill "$CA" "$CB" 2>/dev/null
wait "$CA" "$CB" 2>/dev/null
CA=""; CB=""

env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$CLIENT" -C -S -t stealer -c 8844cc -d 60000 > "$WORK/cs.log" 2>&1 &
CA=$!
sleep 2

env -u WAYLAND_DISPLAY DISPLAY="$DPY" xdotool key z 2>>"$WORK/xdotool.err"
sleep 1
if grep -q 'KEY dialog' "$WORK/cs.log" && \
    ! grep -q 'KEY main' "$WORK/cs.log"; then
	pass "transient keeps focus against client focus steal"
else
	grep -E 'FOCUS|KEY|STOLE' "$WORK/cs.log" | tail -6 | sed 's/^/    /'
	fail "focus steal onto main was not reverted"
fi

# ── Globally Active client (the Firefox input model) ────────────────
#
# input hint False + WM_TAKE_FOCUS: the WM never sets focus on the
# client directly — it sends WM_TAKE_FOCUS and the client responds
# with its own SetInputFocus.  Combined with the steal, this
# exercises focus_win_input_now's take-focus path end to end.

kill "$CA" 2>/dev/null
wait "$CA" 2>/dev/null
CA=""

env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$CLIENT" -C -G -S -t ga -c cc8844 -d 60000 > "$WORK/cg.log" 2>&1 &
CA=$!
sleep 2

env -u WAYLAND_DISPLAY DISPLAY="$DPY" xdotool key z 2>>"$WORK/xdotool.err"
sleep 1
if grep -q 'KEY dialog' "$WORK/cg.log" && \
    ! grep -q 'KEY main' "$WORK/cg.log"; then
	pass "globally active client keeps dialog focus through steal"
else
	grep -E 'FOCUS|KEY|STOLE|TAKE' "$WORK/cg.log" | tail -8 | \
	    sed 's/^/    /'
	fail "globally active steal reached the main"
fi

# ── late WM_TRANSIENT_FOR still earns the redirect ──────────────────
#
# GTK sometimes sets the transient hint only after mapping.  The
# redirect must be established when the hint resolves, or focus magic
# on the main lands on the main.  Combined with the focus steal.

kill "$CA" 2>/dev/null
wait "$CA" 2>/dev/null
CA=""

env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$CLIENT" -C -L -S -t late -c 44cc88 -d 60000 > "$WORK/cl.log" 2>&1 &
CA=$!
sleep 2

env -u WAYLAND_DISPLAY DISPLAY="$DPY" xdotool key z 2>>"$WORK/xdotool.err"
sleep 1
if grep -q 'KEY dialog' "$WORK/cl.log" && \
    ! grep -q 'KEY main' "$WORK/cl.log"; then
	pass "late transient hint still keeps dialog focus"
else
	grep -E 'FOCUS|KEY|STOLE|LATE' "$WORK/cl.log" | tail -6 | \
	    sed 's/^/    /'
	fail "late transient lost exclusive focus"
fi

# ── a strut: the tiled window gives the band up, and takes it back ──
#
# A window that reserves the top 100 rows (_NET_WM_STRUT_PARTIAL) maps:
# the usable area changes, so the screen is laid out again and nothing
# is tiled in the band (the root's black shows; below it a window).  It
# goes: laid out again, the tiled window has the band.
kill "$CA" 2>/dev/null
wait "$CA" 2>/dev/null
env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$CLIENT" -c cc4400 -t tiled -d 60000 > "$WORK/ct.log" 2>&1 &
CA=$!
sleep 2
env -u WAYLAND_DISPLAY DISPLAY="$DPY" \
    "$CLIENT" -U 100 -c 2244cc -t strut -d 60000 > "$WORK/cu.log" 2>&1 &
CB=$!
sleep 2
snap x11_10_strut
_b=ok; _t=ok
"$PPM" -c 000000 "$WORK/shot.ppm" 20 10 1260 90 > "$WORK/b.txt" 2>&1 || _b=bad
"$PPM" -c 000000 "$WORK/shot.ppm" 20 150 1260 780 0.5 > "$WORK/t.txt" 2>&1 && _t=bad
if [ "$_b" = ok ] && [ "$_t" = ok ]; then
	pass "a strut's map lays out again: nothing tiled in the band"
else
	cat "$WORK/b.txt" "$WORK/t.txt" 2>/dev/null | sed 's/^/    /'
	fail "the strut's band is not given up (band=$_b below=$_t)"
fi
kill "$CB" 2>/dev/null
wait "$CB" 2>/dev/null
CB=""
sleep 2
snap x11_11_strut_gone
_b=ok
"$PPM" -c cc4400 "$WORK/shot.ppm" 1100 10 1260 90 > "$WORK/b.txt" 2>&1 || _b=bad
if [ "$_b" = ok ]; then
	pass "the strut gone: laid out again, the band the tiled window's"
else
	sed 's/^/    /' "$WORK/b.txt"
	fail "the band is not taken back after the strut window goes"
fi

# ── a slow program opens where it was started (libswmhack) ──────────
#
# Started from ws 1 by a binding, it takes 3 s to its first window; the
# user is on ws 2 by then.  swm-x11 preloads libswmhack into it, which
# stamps _SWM_WS (1) on the window: it opens on ws 1, not on ws 2.
key alt+l
key alt+2
sleep 4
snap x11_12_late_ws2
_n=ok
"$PPM" -c 8844ff "$WORK/shot.ppm" 20 20 1260 780 0.1 > "$WORK/n.txt" 2>&1 && _n=bad
if [ "$_n" = ok ]; then
	pass "a slow program does not open on the workspace switched to"
else
	sed 's/^/    /' "$WORK/n.txt"
	fail "the slow program opened on ws 2, not where it was started"
fi
key alt+1
snap x11_13_late_ws1
_y=ok
"$PPM" -c 8844ff "$WORK/shot.ppm" 20 20 1260 780 0.3 > "$WORK/y.txt" 2>&1 || _y=bad
if [ "$_y" = ok ]; then
	pass "the slow program opened on the workspace it was started from"
else
	sed 's/^/    /' "$WORK/y.txt"
	fail "the slow program is not on ws 1"
fi

# ── autorun: on its workspace, with what spawn() gives ──────────────
#
# autorun ws[3] (2 s to its window) ran at the start, on ws 1: it is on
# ws 3, never on ws 1.  The ws[4] script was given libswmhack first in
# LD_PRELOAD and _SWM_WS 3 (ws 4, from 0), and no _SWM_PID: the window
# is placed by the property, never by a pid.
_a=ok
"$PPM" -c 44ccaa "$WORK/shot.ppm" 20 20 1260 780 0.1 > "$WORK/a.txt" 2>&1 && _a=bad
key alt+3
snap x11_14_autorun_ws3
"$PPM" -c 44ccaa "$WORK/shot.ppm" 20 20 1260 780 0.3 > "$WORK/a3.txt" 2>&1 || _a=bad
if [ "$_a" = ok ]; then
	pass "an autorun program opens on its workspace, slow or not"
else
	cat "$WORK/a.txt" "$WORK/a3.txt" 2>/dev/null | sed 's/^/    /'
	fail "the autorun program is not on ws 3 alone"
fi
key alt+1
_lib=$(cd "$(dirname "$SWM_X11")/../../lib/libswmhack" && pwd)/libswmhack.so
IFS='|' read -r _pre _ws _pid _self < "$WORK/env.txt" 2>/dev/null || true
if [ "${_pre%%:*}" = "$_lib" ] && [ "$_ws" = 3 ] && [ -z "$_pid" ]; then
	pass "autorun's environment: libswmhack, its workspace, no pid"
else
	echo "    got: LD_PRELOAD=$_pre _SWM_WS=$_ws _SWM_PID=$_pid pid=$_self"
	fail "autorun's environment is not spawn()'s"
fi
if [ -r "$_lib" ] && ! grep -q 'libswmhack' "$WORK/wm.log"; then
	pass "the library is where swm-x11 was built to find it"
else
	grep -i swmhack "$WORK/wm.log" | sed 's/^/    /'
	fail "swm-x11 did not find libswmhack"
fi

# ── clean shutdown ──────────────────────────────────────────────────
kill "$CA" 2>/dev/null
wait "$CA" 2>/dev/null
CA=""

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
	if [ "$_st" -eq 0 ]; then
		pass "swm-x11 exited cleanly"
	elif [ "$_st" -le 128 ]; then
		fail "swm-x11 exited with status $_st"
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
tally_done
