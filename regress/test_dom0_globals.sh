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
#
# test_dom0_globals.sh -- the dom0 compositor's renderer pair and its
# globals (doc/design-dom0-gpu.md).
#
# The fully-static musl dom0 swm-wl is run headless, as an ordinary
# process, from an empty environment.  Headless has no DRM device, so the
# pair takes pixman and says why in its fixed words.  Its registry offers
# wl_shm with the two formats the dom0 fixes, and neither linux-dmabuf
# nor export-dmabuf: the dom0 imports only buffers it makes, and its
# output buffers, every session's pixels, are never handed out (its
# screencopy can copy only into a client's shared memory).
#
# Two fake sessions (buf_session) say bus minors 5 and 6.  Each gets
# BUF_FORMATS with n 0 at the screen's size: pixman imports no dma-buf.
# The minor 6 one sends four buffers anyway; dom0 refuses them, and at
# the third says its frames are copied for good and raises the alert
# (#02040001), once, and the session lives on.
# On pixman every one is refused at the mode (n 0), before check 0: the
# checks themselves need dom0 on GLES2 on i915, on real hardware.
#
# usage: test_dom0_globals.sh <wl_globals> <buf_session>

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
. "$ROOT/regress/musl_dom0.sh"
PLAN=8
GLOBALS="${1:?usage: test_dom0_globals.sh <wl_globals> <buf_session>}"
BUFS="${2:?usage: test_dom0_globals.sh <wl_globals> <buf_session>}"

[ -x "$MUSL_DOM0_WL" ] ||
    skip "no musl dom0 swm-wl (make musl-dom0)"
[ -x "$GLOBALS" ] || skip "no wl_globals (make -C regress)"
[ -x "$BUFS" ] || skip "no buf_session (make -C regress)"
BUFS=$(cd "$(dirname "$BUFS")" && pwd)/$(basename "$BUFS")

WORK=$(mktemp -d /tmp/d0glob.XXXXXX)
[ -n "$WORK" ] && [ -d "$WORK" ] || exit 1
chmod 700 "$WORK"
WM_PID=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup.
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

ln -s "$BUFS" "$WORK/buf5" && ln -s "$BUFS" "$WORK/buf6" || exit 1
cat > "$WORK/c.conf" <<EOF2
bar_enabled = 0
session_default = host
session_isolation[buf5] = none
session_daemon[buf5] = $WORK/buf5
session_isolation[buf6] = none
session_daemon[buf6] = $WORK/buf6
EOF2
env -i PATH=/usr/bin:/bin HOME="$WORK" WLR_BACKENDS=headless \
    XDG_RUNTIME_DIR="$WORK" \
    "$MUSL_DOM0_WL" -f "$WORK/c.conf" > "$WORK/wm.log" 2>&1 &
WM_PID=$!
SOCK=""
_i=0
while [ $_i -lt 100 ] && [ -z "$SOCK" ]; do
	kill -0 "$WM_PID" 2> /dev/null || break
	for _s in "$WORK"/wayland-*; do
		[ -S "$_s" ] && SOCK=${_s##*/}
	done
	[ -n "$SOCK" ] || sleep 0.1
	_i=$((_i + 1))
done
[ -n "$SOCK" ] || { tail -5 "$WORK/wm.log" | sed 's/^/    /';
    fail "the dom0 compositor served no socket"; tally_done; }

if grep -qF "dom0: renderer pixman (no DRM device)" "$WORK/wm.log"; then
	pass "the pair took pixman, headless: no DRM device"
else
	grep 'dom0:' "$WORK/wm.log" | sed 's/^/    /'
	fail "the pair did not say pixman (no DRM device)"
fi

env -i XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" timeout 10 \
    "$GLOBALS" > "$WORK/globals" 2> "$WORK/globals.err" ||
    : > "$WORK/globals"
grep -q '^wl_compositor$' "$WORK/globals" &&
    pass "the registry lists (wl_compositor among them)" ||
    { sed 's/^/    /' "$WORK/globals.err"; fail "no registry read"; }

# ARGB8888 (0) and XRGB8888 (1) are wl_shm's own codes; no other.
if [ "$(grep '^wl_shm.format' "$WORK/globals" | sort | tr '\n' ' ')" = \
    "wl_shm.format 0x00000000 wl_shm.format 0x00000001 " ]; then
	pass "wl_shm offers ARGB8888 and XRGB8888 alone"
else
	grep '^wl_shm' "$WORK/globals" | sed 's/^/    /'
	fail "wl_shm's formats are not the dom0's two"
fi

if [ ! -s "$WORK/globals" ]; then
	fail "no registry was read: nothing to check for dma-buf globals"
elif grep -qE '^(zwp_linux_dmabuf_v1|zwlr_export_dmabuf_manager_v1)$' \
    "$WORK/globals"; then
	grep -E 'dmabuf' "$WORK/globals" | sed 's/^/    /'
	fail "the dom0 offers a dma-buf global"
else
	pass "no linux-dmabuf or export-dmabuf"
fi

# The sessions' BUF_FORMATS, the refusals: give them a moment.
_i=0
while [ $_i -lt 50 ] && [ "$(grep -c 'session buf6: a buffer refused' \
    "$WORK/wm.log")" -lt 4 ]; do
	sleep 0.1
	_i=$((_i + 1))
done
SIZE=$(sed -n 's/.*minor 5: BUF_FORMATS epoch 1 n 0 \([0-9]*x[0-9]*\)$/\1/p' \
    "$WORK/wm.log" | head -1)
if [ -n "$SIZE" ] && [ "$SIZE" != 0x0 ]; then
	pass "a minor 5 session: BUF_FORMATS epoch 1, n 0, at $SIZE"
else
	grep 'buf_session\|session buf' "$WORK/wm.log" | sed 's/^/    /'
	fail "a minor 5 session got no BUF_FORMATS n 0"
fi
grep -q "minor 6: BUF_FORMATS epoch 1 n 0 $SIZE$" "$WORK/wm.log" &&
    pass "a minor 6 session, dom0 on pixman: n 0 too" ||
    fail "a minor 6 session got no BUF_FORMATS n 0 at $SIZE"
if [ "$(grep -c 'session buf6: a buffer refused: its frames are copied' \
    "$WORK/wm.log")" = 4 ] &&
    grep -q 'session buf6: 3 buffers refused; its frames are copied from now on' \
    "$WORK/wm.log" &&
    [ "$(grep -c 'alert #02040001' "$WORK/wm.log")" = 1 ]; then
	pass "four buffers refused, the third says so, one alert"
else
	grep 'session buf6\|alert' "$WORK/wm.log" | sed 's/^/    /'
	fail "the refusals, the third's line or the one alert are wrong"
fi
if ! grep -q "session buf5: launched" "$WORK/wm.log" ||
    ! grep -q "session buf6: launched" "$WORK/wm.log" ||
    grep -q "session buf[56]: .*gone" "$WORK/wm.log"; then
	grep 'session buf[56]' "$WORK/wm.log" | sed 's/^/    /'
	fail "a session did not start, or a refusing dom0 ended it"
else
	pass "both sessions live on"
fi

tally_done
