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
# usage: test_dom0_globals.sh <wl_globals>

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
. "$ROOT/regress/musl_dom0.sh"
PLAN=4
GLOBALS="${1:?usage: test_dom0_globals.sh <wl_globals>}"

[ -x "$MUSL_DOM0_WL" ] ||
    skip "no musl dom0 swm-wl (make musl-dom0)"
[ -x "$GLOBALS" ] || skip "no wl_globals (make -C regress)"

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

printf 'bar_enabled = 0\nsession_default = host\n' > "$WORK/c.conf"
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

tally_done
