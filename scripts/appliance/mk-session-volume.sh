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
# mk-session-volume.sh -- build the container session's rootfs volume,
# reproducibly, from code.  No hand assembly.
#
#   make rootfs (void, full app suite)  ->  a rootfs directory
#   mkvolume.sh (fallocate + mkfs.xfs + fill + chown)  ->  a sparse XFS volume
#   xfs_admin -L  ->  label it swm-work so the dom0's fstab mounts it by label
#
# The result is the read-only rootfs the container session binds
# (session_rootfs); it lives in the roots' store, /srv/<label>.  The app
# set (foot, gvim, firefox, chromium, tmux + xwayland-satellite) is declared in
# installer/answer.c's answer_essentials and mk/rootfs.mk's
# ROOTFS_VOID_APPS, so a rebuild reproduces it.
#
# usage: sudo sh scripts/appliance/mk-session-volume.sh [<out-volume>] [<size>]
#   env: LABEL  filesystem label (default swm-work)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILD:-$REPO/build}
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
OUT=${1:-$_home/work.img}
SIZE=${2:-4G}
LABEL=${LABEL:-swm-work}

[ "$(id -u)" -eq 0 ] || { echo "mk-session-volume: run as root" >&2; exit 1; }
# The session daemon ships IN the volume: the swm-wl-only dom0 has no
# scrotwmd to bind in.  The static agent needs nothing from the rootfs.
AGENT="$BUILD/agent/scrotwmd"
[ -x "$AGENT" ] || { echo "mk-session-volume: no agent at $AGENT (make agent)" >&2; exit 1; }
readelf -l "$AGENT" | grep -q INTERP &&
    { echo "mk-session-volume: $AGENT is not static" >&2; exit 1; }
command -v xfs_admin >/dev/null 2>&1 || { echo "mk-session-volume: need xfs_admin (xfsprogs)" >&2; exit 1; }

ROOTFS=$(mktemp -d /var/tmp/swm-sessroot.XXXXXX)
cleanup() { rm -rf "$ROOTFS" "$ROOTFS.stamps"; }
trap cleanup EXIT INT TERM

echo "mk-session-volume: building the full-suite rootfs (make rootfs) -> $ROOTFS"
make -C "$REPO" rootfs ROOTFS="$ROOTFS" ROOTFS_STAMPS="$ROOTFS.stamps" \
    ROOTFS_SUDO=

# Pre-create the container's bind-mount TARGET directories: the launcher makes
# nothing in a root (doc/open-questions.html #open-rootfs-store), so a mount's
# dst must be in the tree.  /home/work is the writable home bound from
# /srv/work; /opt/scrotwmd holds the session daemon, installed below (a config
# may still bind its own over it).
# mktemp -d makes the rootfs root 0700; the container runs as its session_uid
# (>=500000) and must TRAVERSE / to reach /usr/bin, so the root must be 0755 or
# every exec is EACCES.  mkvolume copies these perms into the volume.
chmod 0755 "$ROOTFS"

echo "mk-session-volume: pre-creating mountpoints (the launcher makes none)"
#   .old_root  pivot_root(2)'s put_old dir (setup_rootfs);
#   home/work  the bind-mount target for the writable home.  make rootfs
#              already makes them, with /proc /sys /tmp /run /dev /etc.
mkdir -p "$ROOTFS/.old_root" "$ROOTFS/opt/scrotwmd" "$ROOTFS/home/work"

echo "mk-session-volume: installing the session daemon (static agent)"
install -m 0755 "$AGENT" "$ROOTFS/opt/scrotwmd/scrotwmd"

echo "mk-session-volume: packing the rootfs into an XFS volume (mkvolume.sh) -> $OUT"
# mkvolume refuses an existing volume; MKVOLUME_REBUILD lifts that for a rebuild.
rm -f "$OUT"
MKVOLUME_REBUILD=1 sh "$REPO/scripts/mkvolume.sh" "$ROOTFS" "$OUT" "$SIZE"

echo "mk-session-volume: labelling $OUT as $LABEL (the dom0 fstab mounts by label)"
xfs_admin -L "$LABEL" "$OUT"

[ -n "${SUDO_USER:-}" ] && chown "$SUDO_USER" "$OUT" 2>/dev/null || true
echo "mk-session-volume: done -> $OUT ($(du -h "$OUT" | cut -f1), LABEL=$LABEL)"
