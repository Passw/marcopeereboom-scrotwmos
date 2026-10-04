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
# test_dom0_autorun.sh -- the dom0 compositor runs its autorun, and hands
# its children no SWM_STARTED.
#
# Autorun waits for XWayland, so an X client in it finds its display.  The
# dom0 build links no XWayland, and it waited for one that never came: its
# autorun never ran.  And swm-wl once wrote SWM_STARTED into its own
# environment, which every child inherited.  The fully-static musl dom0
# swm-wl is run headless, as an ordinary process, from an empty
# environment, and its autorun writes its own environment to a file.
#
# usage: test_dom0_autorun.sh

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
. "$ROOT/regress/musl_dom0.sh"
PLAN=2

[ -x "$MUSL_DOM0_WL" ] ||
    skip "no musl dom0 swm-wl (sudo sh scripts/appliance/mk-musl-swmwl.sh)"

WORK=$(mktemp -d /tmp/d0auto.XXXXXX)
[ -n "$WORK" ] && [ -d "$WORK" ] || exit 1
chmod 700 "$WORK"
WM_PID=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	if [ -n "$WM_PID" ]; then
		kill "$WM_PID" 2> /dev/null
		sleep 0.5
		kill -9 "$WM_PID" 2> /dev/null
		wait "$WM_PID" 2> /dev/null
	fi
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# autorun splits its command on spaces, as spectrwm does: no quoting, so
# the redirection lives in a script of its own.
printf 'env > %s/child.env\n' "$WORK" > "$WORK/dump.sh"
cat > "$WORK/c.conf" <<EOF
bar_enabled		= 0
session_default		= host
autorun			= ws[1]:/bin/sh $WORK/dump.sh
EOF
env -i PATH=/usr/bin:/bin HOME="$WORK" WLR_BACKENDS=headless \
    WLR_RENDERER=pixman XDG_RUNTIME_DIR="$WORK" \
    "$MUSL_DOM0_WL" -f "$WORK/c.conf" > "$WORK/wm.log" 2>&1 &
WM_PID=$!
_i=0
while [ $_i -lt 100 ] && [ ! -s "$WORK/child.env" ]; do
	kill -0 "$WM_PID" 2> /dev/null || break
	sleep 0.1
	_i=$((_i + 1))
done

if [ -s "$WORK/child.env" ]; then
	pass "the dom0 compositor runs its autorun with no XWayland"
else
	tail -4 "$WORK/wm.log" | sed 's/^/    /'
	fail "the dom0 compositor never ran its autorun"
fi
if [ -s "$WORK/child.env" ] && ! grep -q '^SWM_STARTED=' "$WORK/child.env" &&
    grep -q '^WAYLAND_DISPLAY=' "$WORK/child.env"; then
	pass "its child has WAYLAND_DISPLAY and no SWM_STARTED"
else
	grep -E '^(SWM_|WAYLAND_)' "$WORK/child.env" 2> /dev/null |
	    sed 's/^/    /'
	fail "its child inherits SWM_STARTED, or no WAYLAND_DISPLAY"
fi

tally_done
