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

# test_clipboard.sh -- the dom0 compositor's clipboard, with real
# clients (wl_testapp) on a headless swm-wl: one window copies and the
# next pastes what it copied; by default the primary selection and the
# clipboard are one (wayland_clipboard_sync = 1), so a primary copy
# pastes from either; after a reload that sets it to 0 they are apart.
# A session's own compositor (scrotwmd) runs the same code
# (bin/swm-wl/wl_clip.c); test_container_e2e.sh proves it there, and that
# nothing crosses to another session.  No root.
#
# usage: sh test_clipboard.sh <swm-wl> <wl_testapp> <scrotwmd>

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"

PLAN=17
SWM_WL=${1:?usage: test_clipboard.sh <swm-wl> <wl_testapp> <scrotwmd>}
TESTAPP=${2:?usage: test_clipboard.sh <swm-wl> <wl_testapp> <scrotwmd>}
SCROTWMD=${3:?usage: test_clipboard.sh <swm-wl> <wl_testapp> <scrotwmd>}
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
case "$TESTAPP" in /*) ;; *) TESTAPP="$PWD/$TESTAPP" ;; esac
case "$SCROTWMD" in /*) ;; *) SCROTWMD="$PWD/$SCROTWMD" ;; esac
[ -x "$SWM_WL" ] && [ -x "$TESTAPP" ] || skip "swm-wl or wl_testapp not built"
unset LD_PRELOAD

WORK=$(mktemp -d /tmp/swmclip.XXXXXX)
[ -n "$WORK" ] && [ -d "$WORK" ] || exit 1
chmod 700 "$WORK"
WM_PID=""
APPS=""
cleanup() {
	trap : INT TERM HUP
	for _p in $APPS $WM_PID; do
		kill "$_p" 2> /dev/null
		wait "$_p" 2> /dev/null
	done
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

conf() {
	cat > "$WORK/c.conf" <<EOC
modkey			= Mod1
bar_enabled		= 0
session_default		= host
wayland_output_width	= 1280
wayland_output_height	= 800
$1
EOC
}
conf ""
env -i PATH=/usr/bin:/bin HOME="$WORK" WLR_BACKENDS=headless \
    WLR_RENDERER=pixman XDG_RUNTIME_DIR="$WORK" \
    "$SWM_WL" -f "$WORK/c.conf" > "$WORK/wm.log" 2>&1 &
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
	fail "the compositor is up"
	tally_done
fi
pass "the compositor is up"

# app <name> <script>: a wl_testapp running script (-e), its log
# $WORK/<name>.log.  It stays: an owner must live for a paste.
app() {
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$TESTAPP" -t "$1" -a "$1" -e "$2" > "$WORK/$1.log" 2>&1 &
	APPS="$APPS $!"
}

# done_says <name> <pattern> <what>: the app's log comes to say
# pattern (an extended regex) within 5 s.
done_says() {
	if wait_lines_above "$WORK/$1.log" "$2" 0 50; then
		pass "$3"
	else
		sed 's/^/    /' "$WORK/$1.log"
		fail "$3"
	fi
}

# 1. A copies; B, focused next, pastes it.
app a 'focus;copy one-clip'
wait_lines_above "$WORK/a.log" '^OK copy' 0 50
app b 'focus;sync;paste;ppaste'
done_says b '^PASTE one-clip$' "a copy pastes in the next window"
wait_lines_above "$WORK/b.log" '^PPASTE ' 0 50

# 2. The two are one by default: C's primary pastes from both.
app c 'focus;pcopy two-prim'
wait_lines_above "$WORK/c.log" '^OK pcopy' 0 50
app d 'focus;sync;paste;ppaste'
done_says d '^PASTE two-prim$' "a primary copy pastes as the clipboard (sync)"
done_says d '^PPASTE two-prim$' "and as the primary selection"
wait_lines_above "$WORK/d.log" '^PPASTE ' 0 50
done_says b '^PPASTE one-clip$' "a clipboard copy pastes as the primary (sync)"

# 3. wayland_clipboard_sync = 0, reloaded: E's primary stays primary.
conf "wayland_clipboard_sync	= 0"
kill -HUP "$WM_PID"
wait_lines_above "$WORK/wm.log" 'reloading config' 0 50
app e 'focus;pcopy three-prim'
wait_lines_above "$WORK/e.log" '^OK pcopy' 0 50
app f 'focus;sync;paste;ppaste'
done_says f '^PPASTE three-prim$' "apart: the primary copy pastes as the primary"
if wait_lines_above "$WORK/f.log" '^PASTE ' 0 50 &&
    ! grep -q '^PASTE three-prim$' "$WORK/f.log"; then
	pass "apart: the clipboard does not hold the primary copy"
else
	sed 's/^/    /' "$WORK/f.log"
	fail "apart: the clipboard does not hold the primary copy"
fi

kill "$WM_PID" 2> /dev/null
wait "$WM_PID" 2> /dev/null
for _p in $APPS; do
	kill "$_p" 2> /dev/null
	wait "$_p" 2> /dev/null
done
APPS=""

# --- Sessions: each its own compositor (scrotwmd), unprivileged ---------
#
# Two sessions, one on workspace 1 and two on workspace 3; the apps are
# spawned by binding, so they run in the workspace's session, and say
# what they did in the compositor's log, tagged with their title.

WTYPE=$(command -v wtype 2> /dev/null || true)
if [ -z "$WTYPE" ] || [ ! -x "$SCROTWMD" ]; then
	skip_note "wtype or scrotwmd not available" 10
	tally_done
fi

sconf() {
	cat > "$WORK/s.conf" <<EOC
modkey			= Mod1
bar_enabled		= 0
workspace_limit		= 4
session_isolation[one]	= none
session_daemon[one]	= $SCROTWMD
session_isolation[two]	= none
session_daemon[two]	= $SCROTWMD
session_default		= one
workspace_session[3]	= two
program[sa]		= $TESTAPP -t sa -e 'focus;copy s-clip'
bind[sa]		= MOD+Shift+a
program[sb]		= $TESTAPP -t sb -e 'focus;sync;paste;ppaste'
bind[sb]		= MOD+Shift+b
program[sc]		= $TESTAPP -t sc -e 'focus;pcopy s-prim'
bind[sc]		= MOD+Shift+c
program[sd]		= $TESTAPP -t sd -e 'focus;sync;paste;ppaste'
bind[sd]		= MOD+Shift+d
program[se]		= $TESTAPP -t se -e 'focus;sync;paste;ppaste'
bind[se]		= MOD+Shift+e
program[sf]		= $TESTAPP -t sf -e 'focus;pcopy s-apart'
bind[sf]		= MOD+Shift+f
program[sg]		= $TESTAPP -t sg -e 'focus;sync;paste;ppaste'
bind[sg]		= MOD+Shift+g
$1
EOC
}
sconf ""
: > "$WORK/wm.log"
env -i PATH=/usr/bin:/bin HOME="$WORK" WLR_BACKENDS=headless \
    WLR_RENDERER=pixman XDG_RUNTIME_DIR="$WORK" \
    "$SWM_WL" -f "$WORK/s.conf" > "$WORK/wm.log" 2>&1 &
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

# key <keysym> [modifier...]: a chord, through the virtual keyboard.
key() {
	_k="$1"; shift
	_press=""; _release=""
	for _m in "$@"; do
		_press="$_press -M $_m"
		_release="-m $_m $_release"
	done
	# shellcheck disable=SC2086 -- the chord's words.
	env -u DISPLAY WAYLAND_DISPLAY="$SOCK" XDG_RUNTIME_DIR="$WORK" \
	    "$WTYPE" $_press -P "$_k" -p "$_k" $_release 2>> "$WORK/wtype.err"
}

# said <title> <pattern>: the app of that title said pattern, within 5 s.
said() {
	wait_lines_above "$WORK/wm.log" "'-t' '$1' .*\] $2" 0 50
}

# says <title> <pattern> <what>: said, as an assert.
says() {
	if said "$1" "$2"; then
		pass "$3"
	else
		grep -a "'-t' '$1'" "$WORK/wm.log" | sed 's/^/    /'
		fail "$3"
	fi
}

if wait_lines_above "$WORK/wm.log" 'clipboard: primary and clipboard one' \
    1 100; then
	pass "both sessions' compositors are told: one (CLIP_SYNC)"
else
	tail -20 "$WORK/wm.log" | sed 's/^/    /'
	fail "both sessions' compositors are told: one (CLIP_SYNC)"
fi

# Session one: a copy pastes in its next window; a primary copy too.
key a alt shift
said sa 'OK copy$'
key b alt shift
says sb 'PASTE s-clip$' "in a session, a copy pastes in its next window"
key c alt shift
said sc 'OK pcopy$'
key d alt shift
says sd 'PASTE s-prim$' "in a session, a primary copy pastes as the clipboard"

# Session two sees none of it.
key 3 alt
key e alt shift
if wait_lines_above "$WORK/wm.log" "'-t' 'se' .*\] PPASTE " 0 100 &&
    grep -aq "'-t' 'se' .*\] PASTE none$" \
    "$WORK/wm.log" && grep -aq "'-t' 'se' .*\] PPASTE none$" \
    "$WORK/wm.log"; then
	pass "another session pastes nothing of it"
else
	grep -a "'-t' 'se'" "$WORK/wm.log" | sed 's/^/    /'
	fail "another session pastes nothing of it"
fi

# Apart: the reload tells each session, and its primary stays primary.
sconf "wayland_clipboard_sync	= 0"
kill -HUP "$WM_PID"
if wait_lines_above "$WORK/wm.log" \
    'clipboard: primary and clipboard apart' 1 100; then
	pass "the reload tells both sessions: apart (CLIP_SYNC)"
else
	grep -a 'clipboard: ' "$WORK/wm.log" | sed 's/^/    /'
	fail "the reload tells both sessions: apart (CLIP_SYNC)"
fi
key 1 alt
key f alt shift
said sf 'OK pcopy$'
key g alt shift
says sg 'PPASTE s-apart$' "apart, in a session: the primary copy is primary"
if said sg 'PASTE ' &&
    ! grep -aq "'-t' 'sg' .*\] PASTE s-apart$" "$WORK/wm.log"; then
	pass "apart, in a session: the clipboard does not hold it"
else
	grep -a "'-t' 'sg'" "$WORK/wm.log" | sed 's/^/    /'
	fail "apart, in a session: the clipboard does not hold it"
fi

# A clean end: each session's compositor tears its seat down with no
# listener left on it (wlroots asserts otherwise).
kill "$WM_PID" 2> /dev/null
wait "$WM_PID" 2> /dev/null
WM_PID=""
if ! grep -aqE 'Assertion|Aborted|core dumped' "$WORK/wm.log"; then
	pass "the sessions' compositors end clean"
else
	grep -aE 'Assertion|Aborted|core dumped' "$WORK/wm.log" | sed 's/^/    /'
	fail "the sessions' compositors end clean"
fi


# --- X11 in the dom0: wlroots' xwm relays X11 selections ----------------
#
# An X11 client that copies and at once selects: the bridge waits for
# the two to settle, so the xwm never serves a selection from itself (it
# ran out of pipes when the bridge acted at once).  Both paste the last.

X11C="$(dirname "$TESTAPP")/x11_test_client"
if ! command -v Xwayland > /dev/null 2>&1 || [ ! -x "$X11C" ]; then
	skip_note "Xwayland or x11_test_client not available" 2
	tally_done
fi
conf ""
: > "$WORK/wm.log"
env -i PATH=/usr/bin:/bin HOME="$WORK" WLR_BACKENDS=headless \
    WLR_RENDERER=pixman XDG_RUNTIME_DIR="$WORK" \
    "$SWM_WL" -f "$WORK/c.conf" > "$WORK/wm.log" 2>&1 &
WM_PID=$!
XD=""
_i=0
while [ $_i -lt 100 ]; do
	XD=$(sed -n 's/.*XWayland ready on \(:[0-9]*\).*/\1/p' \
	    "$WORK/wm.log" | head -1)
	[ -n "$XD" ] && break
	sleep 0.1
	_i=$((_i + 1))
done
xapp() {
	env -u WAYLAND_DISPLAY DISPLAY="$XD" XDG_RUNTIME_DIR="$WORK" \
	    "$X11C" -t "$1" -d 15000 -e "$2" > "$WORK/$1.log" 2>&1 &
	APPS="$APPS $!"
}
xapp xr 'focus;copy xr-clip;pcopy xr-prim'
wait_lines_above "$WORK/xr.log" '^OK pcopy' 0 50
xapp xq 'focus;paste;ppaste'
wait_lines_above "$WORK/xq.log" '^PPASTE ' 0 100
xapp xs 'focus;paste;ppaste'
if wait_lines_above "$WORK/xs.log" '^PPASTE ' 0 100 &&
    grep -q '^PASTE xr-prim$' "$WORK/xs.log" &&
    grep -q '^PPASTE xr-prim$' "$WORK/xs.log"; then
	pass "X11: a copy then a select at once, both paste the select"
else
	sed 's/^/    /' "$WORK/xq.log" "$WORK/xs.log"
	fail "X11: a copy then a select at once, both paste the select"
fi
if ! grep -aq 'Too many open files' "$WORK/wm.log"; then
	pass "X11: and the compositor ran out of nothing"
else
	grep -a 'Too many open files' "$WORK/wm.log" | head -2 | sed 's/^/    /'
	fail "X11: and the compositor ran out of nothing"
fi

tally_done
