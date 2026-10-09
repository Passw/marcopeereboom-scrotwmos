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
# A click in a guest window lands where the pixel is.
#
# A guest (container) app is composited into one frame the host slices
# per window at the window's geometry, and the host sends pointer
# coordinates in that geometry's frame.  A CSD client (firefox, GTK)
# leaves a margin for its shadow, so its window geometry is inset within
# its buffer; the guest must map the host's geometry-local point back to
# the surface's own (buffer) frame, or every click lands that inset too
# high -- on firefox, about a title bar's worth.  A server-side decorated
# window has no inset, which is what hid the bug.
#
# Each case launches one full-screen guest window and drives the real
# path: host cursor -> bus -> guest scrotwmd -> client.  wl_test_client
# -g N insets its window geometry by N and prints the surface-local
# coordinate it receives.  Move the cursor to the visible top-left of its
# painted content, click, and assert the client is told the buffer-local
# point (inset + offset), not the geometry-local one (offset) the bug
# delivered.
#
# usage: sh test_bus_pointer.sh <swm-wl> <scrotwmd> <wl_test_client>

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
SCROTWMD="${2:-$ROOT/build/bin/scrotwmd/scrotwmd}"
TESTCLIENT="${3:-$ROOT/build/regress/wl_test_client}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
# scrotwmd's directory becomes a session_mount source, which the monitor
# takes only absolute and with no "..": resolve both paths for real.
SCROTWMD="$(cd "$(dirname "$SCROTWMD")" && pwd)/$(basename "$SCROTWMD")"
TESTCLIENT="$(cd "$(dirname "$TESTCLIENT")" && pwd)/$(basename "$TESTCLIENT")"
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"

OFF=5			# click this far inside the visible content

. "$ROOT/regress/tally.sh"
PLAN=4

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"
[ -x "$TESTCLIENT" ] || skip "no wl_test_client at $TESTCLIENT"
[ -d "$ROOTFS" ] || skip "no rootfs at $ROOTFS"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
cgroup_guard
GRIM="$(command -v grim 2>/dev/null || true)"
WTYPE="$(command -v wtype 2>/dev/null || true)"
WLRCTL="$(command -v wlrctl 2>/dev/null || true)"
PPMREGION="$ROOT/build/regress/ppm_region"
[ -n "$GRIM" ] && [ -n "$WTYPE" ] && [ -n "$WLRCTL" ] && [ -x "$PPMREGION" ] ||
    skip "grim, wtype, wlrctl or ppm_region not available"

# The roots' store (doc/open-questions.html #open-rootfs-store): a
# container's rootfs is /srv/<label>, root's, and the launcher makes
# nothing in it.  swm-wl runs with ROOTFS bound at /srv/e2e in a mount
# namespace of its own; the tree's mount points are made here once,
# root's, and said.  /srv is made on the host once if absent.
sudo -n mkdir -p -m 0755 /srv
for _d in .old_root opt/scrotwmd opt/regress home/work; do
	[ -d "$ROOTFS/$_d" ] && continue
	echo "setup: making $ROOTFS/$_d (a mount point the launcher no longer" \
	    "makes)"
	sudo -n sh -c 'umask 022 && mkdir -p -m 0755 "$1"' _ "$ROOTFS/$_d"
done

WORK=$(mktemp -d "${TMPDIR:-/tmp}/busptr.XXXXXX")
HOMEDIR="$WORK/home"
mkdir -p "$HOMEDIR"
# The launcher opens a session_mount's src as the session's uid, every
# directory on the way judged (64b5556): mktemp's 0700 stops the walk.
chmod 711 "$WORK"
chmod 777 "$HOMEDIR"
WM_PID=""

kill_wm() {
	[ -n "$WM_PID" ] || return
	sudo -n kill "$WM_PID" 2>/dev/null || true
	_i=0
	while [ $_i -lt 30 ]; do
		sudo -n kill -0 "$WM_PID" 2>/dev/null || break
		sleep 0.1
		_i=$((_i + 1))
	done
	sudo -n kill -9 "$WM_PID" 2>/dev/null || true
	WM_PID=""
	sudo -n rmdir /sys/fs/cgroup/scrotwm/* 2>/dev/null || true
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
}
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	kill_wm
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# probe_case <inset> <color> <tag>: launch one full-screen guest window
# of that geometry inset, click OFF px inside its visible top-left, and
# echo the surface-local coordinate the client received ("sx sy"), or
# "none".  Each case gets a fresh compositor so the window is alone and
# fills the usable area — no tiling split to complicate the geometry.
probe_case() {
	_inset="$1"; _color="$2"; _tag="$3"
	_g=""
	[ "$_inset" -gt 0 ] && _g=" -g $_inset"
	cat > "$WORK/swm.conf" <<EOF
modkey			= Mod4
session_default		= work
bar_enabled		= 1
bar_font		= Terminus:pixelsize=16
wayland_output_width	= 1280
wayland_output_height	= 1024
session_isolation[work]	= container
session_rootfs[work]	= /srv/e2e
session_mount[work]	= $(dirname "$SCROTWMD") /opt/scrotwmd ro
session_mount[work]	= $ROOT/build/regress /opt/regress ro
session_mount[work]	= $HOMEDIR /home/work rw
session_daemon[work]	= /opt/scrotwmd/scrotwmd
session_net[work]	= host
session_gpu[work]	= 0
session_uid[work]	= 500001
session_env[work]	= HOME=/home/work
session_env[work]	= LANG=en_US.UTF-8
workspace_session[1]	= work
program[app]		= /opt/regress/wl_test_client -c $_color -t $_tag$_g -d 120000
bind[app]		= MOD+a
EOF
	sudo unshare -m --propagation private sh -c '
	    mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs /srv &&
	    mkdir /srv/e2e && mount --rbind "$1" /srv/e2e || exit 2
	    exec env WLR_BACKENDS=headless WLR_RENDERER=pixman \
		WLR_HEADLESS_OUTPUTS=1 XDG_RUNTIME_DIR="$2" "$3" -f "$4"' \
	    _ "$ROOTFS" "$WORK" "$SWM_WL" "$WORK/swm.conf" \
	    > "$WORK/wm.log" 2>&1 &
	_i=0
	while [ $_i -lt 200 ]; do
		WM_PID=$(pgrep -f "swm-wl -f $WORK/swm.conf" | head -1)
		[ -n "$WM_PID" ] &&
		    grep -q 'Running on Wayland display' "$WORK/wm.log" \
		    2>/dev/null && break
		sleep 0.1
		_i=$((_i + 1))
	done
	SOCK=$(sed -n 's/.*Running on Wayland display //p' "$WORK/wm.log" |
	    head -1 | tr -d '\n')
	if [ -z "$SOCK" ]; then
		echo "none"
		return
	fi
	_i=0
	while [ $_i -lt 100 ]; do
		grep -q 'session work: launched' "$WORK/wm.log" 2>/dev/null && break
		sleep 0.2
		_i=$((_i + 1))
	done
	env_run() {
		sudo -n env -u DISPLAY XDG_RUNTIME_DIR="$WORK" \
		    WAYLAND_DISPLAY="$SOCK" "$@" 2>> "$WORK/wm.log" || true
	}
	env_run "$WTYPE" -M logo -k a -m logo
	sleep 3
	env_run "$GRIM" -o HEADLESS-1 -t ppm "$WORK/s.ppm"
	sudo -n chown "$(id -un)" "$WORK/s.ppm" 2>/dev/null || true
	set -- $("$PPMREGION" -f -c "$_color" "$WORK/s.ppm")
	_ox="$1"; _oy="$2"
	if [ "$_ox" -lt 0 ]; then
		kill_wm
		echo "none"
		return
	fi
	env_run "$WLRCTL" pointer move -9000 -9000
	sleep 0.3
	env_run "$WLRCTL" pointer move $((_ox + OFF)) $((_oy + OFF))
	sleep 1
	env_run "$WLRCTL" pointer click left
	sleep 1
	_got=$(sed -n "s/.*'$_tag'[^]]*] PTR enter \\([0-9-]* [0-9-]*\\)/\\1/p" \
	    "$WORK/wm.log" | tail -1)
	kill_wm
	[ -n "$_got" ] && echo "$_got" || echo "none"
}

unset LD_PRELOAD

# SSD: no geometry inset, buffer-local == geometry-local.
SSD=$(probe_case 0 33cc55 ssd)
if [ "$SSD" = "$OFF $OFF" ]; then
	pass "a click on a server-side-decorated guest window lands on the pixel"
else
	echo "    got '$SSD', want '$OFF $OFF'"
	fail "SSD guest window click landed off (got '$SSD')"
fi
if [ "$SSD" != "none" ]; then
	pass "the SSD guest window received the pointer"
else
	fail "the SSD guest window received no pointer event"
fi

# CSD: geometry inset by 40, buffer-local == inset + offset.  The bug
# delivered the geometry-local point ("$OFF $OFF") instead.
CSD=$(probe_case 40 cc5533 csd)
WANT=$((40 + OFF))
if [ "$CSD" = "$WANT $WANT" ]; then
	pass "a click on a CSD guest window lands on the pixel, not the inset above"
elif [ "$CSD" = "$OFF $OFF" ]; then
	fail "CSD click is off by the geometry inset (the shadow-margin bug)"
else
	echo "    got '$CSD', want '$WANT $WANT'"
	fail "CSD guest window click landed wrong (got '$CSD')"
fi
if [ "$CSD" != "none" ]; then
	pass "the CSD guest window received the pointer"
else
	fail "the CSD guest window received no pointer event"
fi

tally_done
