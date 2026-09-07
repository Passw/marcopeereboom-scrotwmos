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
# mkvolume — the disk a VM session roots on, made once.
#
# A guest's disk is a file the launcher opens for it and the VMM
# presents as virtio-blk; the guest makes it its root.  This makes
# one: a file of the size asked, an XFS on it, the rootfs directory
# copied in whole — a Void userland from mkrootfs, or anything with
# an /etc/os-release the agent will name — and the file handed to
# the user whose compositor opens it.  Populated here, before any
# guest ran, and never mounted by the host after: a volume a guest
# has written is the guest's, and a host that mounts it parses a
# filesystem an untrusted writer shaped.  So an existing volume is
# refused — a volume is made once, never re-populated — and one is
# left behind only whole: the work happens on a name mktemp made
# beside the output, and the rename is the last step.
#
# Root works in directories the caller owns, and a name the caller can
# swap for a link between a check and its use is a name root must not
# trust: so the rootfs and the output directory are each opened once,
# judged on the open descriptor, and used through it — the copy a pipe
# between two working directories a builtin cd pinned, the link into
# place through "..", which the kernel walks from the inode.  Under sudo the output
# directory must be the caller's own.  A rootfs is a directory with an
# etc/os-release in it and not the host's root.
#
# Operator tooling, like mkrootfs: run as root, where the rootfs is,
# and it writes one file.  dom0 never runs it; the appliance never
# carries it.
#
# usage: sudo mkvolume.sh <rootfs-dir> <volume> <size>
#
# size as fallocate(1) takes it: 4G, 512M; XFS wants 300M at least.
# SUDO_UID and SUDO_GID, when sudo set them, own the volume.

set -eu
LC_ALL=C
export LC_ALL

USAGE="usage: $0 <rootfs-dir> <volume> <size>"
ROOTFS="${1:?$USAGE}"
VOL="${2:?$USAGE}"
SIZE="${3:?$USAGE}"

die() {
	echo "mkvolume: $*" >&2
	exit 1
}

[ "$(id -u)" -eq 0 ] || die "needs root: the volume is mounted once to fill it"
[ -d "$ROOTFS" ] || die "$ROOTFS: not a directory"
_dir=$(dirname "$VOL")
_base=$(basename "$VOL")
[ -d "$_dir" ] || die "$_dir: not a directory"
for _t in fallocate mkfs.xfs; do
	command -v "$_t" > /dev/null 2>&1 || die "$_t not installed"
done

#
# The locale the guest's programs will run with.  A VM takes no
# session_env — that key reaches a session's daemon, and a VM's daemon
# is the VMM on this side of the boundary — so the guest reads
# /etc/locale.conf from its own volume and this is where the volume
# gets one.  The host's LANG is the default, so a guest on this
# desktop reads the way the desktop does; VOLUME_LANG overrides it,
# and sudo drops it unless it is passed with env(1).
#
# Judged here, with the other arguments: it is known before anything
# is allocated, and a name that is not a locale name should not cost
# a fallocate, an mkfs and a full copy to reject.
#
LOCALE="${VOLUME_LANG:-${LANG:-C.UTF-8}}"
case "$LOCALE" in
*[!A-Za-z0-9._@-]*)
	die "not a locale name: $LOCALE" ;;
esac

# Both directories are pinned by an open descriptor and judged on that
# descriptor, never on the name again: root works in directories the
# caller owns, and a name the caller can swap for a symlink between a
# check and its use is a name root must not trust.  Descriptors opened
# by exec are close-on-exec under ksh, so no external command can be
# handed /proc/self/fd/N; only shell builtins read through them (test,
# cd), and external commands work on a working directory the builtin
# cd pinned, by relative names, or through "..", which the kernel walks
# from a directory's inode.  The copy is a pipe between two such
# directories, so not one path in this tool is resolved by name after
# its directory has been judged.

# The rootfs: opened, judged, and entered by the copy's subshell.
exec 7< "$ROOTFS" || die "cannot open $ROOTFS"
_rootfd=/proc/self/fd/7
[ -d "$_rootfd" ] || die "$ROOTFS: not a directory"
[ ! "$_rootfd" -ef / ] || die "the host's root is not a rootfs to copy"
[ -f "$_rootfd/etc/os-release" ] || die "$ROOTFS: no etc/os-release, not a rootfs"

# The output directory: opened, entered, and under sudo it must be the
# invoking user's own — root never places a file where the caller could
# not.  From here every path is relative to it.
exec 8< "$_dir" || die "cannot open $_dir"
cd /proc/self/fd/8 || die "cannot enter $_dir"
if [ -n "${SUDO_UID:-}" ] && [ "$(stat -c %u .)" != "$SUDO_UID" ]; then
	die "$_dir: not owned by the invoking user; a volume goes in the user's own directory"
fi
[ ! -e "$_base" ] && [ ! -L "$_base" ] ||
    die "$VOL exists: a volume is made once, never re-populated"

# Said once both are pinned and before the volume is built: an
# operator's progress line, and the point past which no name the
# caller changes can move the rootfs read or the volume's placement.
echo "mkvolume: building $VOL from $ROOTFS ($SIZE)" >&2

# ── the volume, in a directory of ours until it is whole ───────────
WORK=$(mktemp -d .mkvolume.XXXXXX) || die "cannot make a directory beside $VOL"
MOUNTED=""
cleanup() {
	# Back to the pinned output directory by the builtin, then relative.
	cd /proc/self/fd/8 || return
	if [ -n "$MOUNTED" ] && ! umount "$WORK/mnt"; then
		echo "mkvolume: $_dir/$WORK/mnt is still mounted; left for you" >&2
		return
	fi
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
cd "$WORK" || die "cannot enter the work directory"

fallocate -l "$SIZE" vol || die "$SIZE: fallocate refused it"
mkfs.xfs -q vol || die "mkfs.xfs refused a volume of $SIZE"

# The one host mount a volume ever gets: before any guest wrote it.
mkdir mnt
mount -t xfs -o loop,nodev,nosuid,noexec vol mnt ||
    die "cannot mount the new volume"
MOUNTED=1
# Filled by a pipe between two working directories a builtin cd pinned:
# the producer's is the rootfs (its own descriptor 7, inherited by the
# fork), the consumer's the mount, relative to here.  No path in the
# copy is a name.  Both ends are judged — the consumer's status is the
# pipeline's, the producer writes its own beside the mount — since a
# producer that dies mid-stream can leave the consumer content.  xattrs
# ride along, so file capabilities survive as they do under cp -a.
{ ( cd "$_rootfd" && tar -cf - --xattrs --xattrs-include='*' . ) &&
    echo 0 > tarrc || echo 1 > tarrc; } |
    ( cd mnt && tar -xpf - --xattrs --xattrs-include='*' ) ||
    die "cannot copy $ROOTFS into the volume"
[ "$(cat tarrc 2> /dev/null)" = "0" ] || die "cannot read all of $ROOTFS"

#
# The volume's locale, written whatever the rootfs carried, so it is
# the one asked for rather than whatever the rootfs was built with.
#
# The tarball just extracted here came from a rootfs we do not
# control, and it decides what "etc" and "locale.conf" are.  A plain
# redirect follows a link the rootfs planted and lets root write
# outside the volume — and the gate above does not catch it, because
# "test -f $ROOTFS/etc/os-release" follows the same link and passes
# on the host's own file when etc points at /etc.
#
# Judged by name rather than through a descriptor, which is the one
# place in this tool that is sound: this mount is ours, nothing else
# has it, and what is under it was written by our own tar a moment
# ago — there is no second party to swap a name between the check and
# the use.  The link itself is unlinked rather than followed, which
# is what rm(1) does and what a redirect does not.
#
[ ! -L mnt/etc ] && [ -d mnt/etc ] ||
    die "the rootfs's etc is not a directory"
[ ! -L mnt/etc/locale.conf ] || rm -f mnt/etc/locale.conf ||
    die "cannot replace the volume's locale"
printf 'LANG=%s\n' "$LOCALE" > mnt/etc/locale.conf ||
    die "cannot write the volume's locale"
echo "mkvolume: locale $LOCALE" >&2

umount mnt || die "cannot unmount the volume"
MOUNTED=""

# The user's, to open read-write from an unprivileged compositor.
if [ -n "${SUDO_UID:-}" ] && [ -n "${SUDO_GID:-}" ]; then
	chown "$SUDO_UID:$SUDO_GID" vol
fi
chmod 0600 vol
# link(2) into the parent through "..": walked from this directory's
# inode to the directory we opened and judged, whatever the caller has
# made its name point at since; atomic, EEXIST on anything at the name.
ln vol ../"$_base" || die "$VOL: cannot place the volume; is something there now?"
echo "mkvolume: $VOL ($SIZE) from $ROOTFS"
