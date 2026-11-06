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
# test_gpu_group.sh -- a container session with its own uid
# keeps its render node's group (lib/libsession/session.c, gpu_node_gid),
# so it can open the node: on the dom0 that is _gpu, which PID 1 gives
# the display GPU's node (root:_gpu 0660); here it is the host's own.
# Launched by test_launch_app, as root, its uid the sudo caller's.  And
# with no render node at all, the container starts.
#
# usage: sh regress/test_gpu_group.sh <test_launch_app> <rootfs>
#

LAUNCH=$1
ROOT=$2

# A box with no render node (a VM's std VGA) starts a container all the
# same, its /dev/dri empty: the host's hidden under a tmpfs in a mount
# namespace of the test's own.
if [ -d "$ROOT/bin" ] && [ -d /dev/dri ] && command -v unshare > /dev/null
then
	dir=$(mktemp -d) || exit 1
	: > "$dir/wl"
	out=$(sudo -n env XDG_RUNTIME_DIR="$dir" WAYLAND_DISPLAY=wl \
	    unshare -m sh -c 'mount --make-rprivate / &&
	    mount -t tmpfs none /dev/dri && exec "$@"' sh "$LAUNCH" \
	    --rootfs "$ROOT" /bin/sh -c 'echo "nodes $(ls /dev/dri | wc -l)"' \
	    2>&1)
	rm -rf "$dir"
	if ! printf '%s\n' "$out" | grep -qx "nodes 0"; then
		printf '%s\n' "$out" | sed 's/^/    /' | tail -6
		echo "FAIL: a gpu container with no render node does not start"
		exit 1
	fi
	echo "PASS: a gpu container with no render node starts, none in it"
fi

node=$(ls /dev/dri/renderD* 2>/dev/null | head -1)
if [ -z "$node" ] || [ ! -d "$ROOT/bin" ]; then
	echo "SKIP: no render node, or no rootfs at $ROOT"
	exit 0
fi
gid=$(stat -c %g "$node")
mode=$(stat -c %a "$node")
case $mode in
*6?|*7?) ;;
*)	echo "SKIP: $node is mode $mode: no group may open it"
	exit 0 ;;
esac
dir=$(mktemp -d) || exit 1
trap 'rm -rf "$dir"' EXIT
: > "$dir/wl"
out=$(sudo -n env XDG_RUNTIME_DIR="$dir" WAYLAND_DISPLAY=wl "$LAUNCH" \
    --rootfs "$ROOT" /bin/sh -c 'grep "^Groups:" /proc/self/status' 2>&1)
if printf '%s\n' "$out" | grep -Eq "^Groups:.*[[:space:]]$gid([[:space:]]|\$)"; then
	echo "PASS: a gpu container keeps its render node's group ($gid)"
	exit 0
fi
printf '%s\n' "$out" | sed 's/^/    /' | tail -6
echo "FAIL: a gpu container lacks its render node's group ($gid)"
exit 1
