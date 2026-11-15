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
# copied in whole — a Void userland from make rootfs, or anything with
# an /etc/os-release the agent will name — and the file handed to
# the user whose compositor opens it.  Populated here, before any
# guest ran, and never mounted by the host after: a volume a guest
# has written is the guest's, and a host that mounts it parses a
# filesystem an untrusted writer shaped.  So an existing volume is
# refused — a volume is made once, never re-populated — and one is
# left behind only whole: the work happens on a name mktemp made
# beside the output, and the rename is the last step.
#
# MKVOLUME_REBUILD lifts the refusal, not the invariant: this tool is
# the recipe a VM is installed from, and a recipe must run again and
# land the same volume.  The rebuild builds a fresh volume whole in the
# work directory exactly as always — the file at the name is never
# opened, never mounted, never read — and the last step replaces it
# atomically instead of refusing.  So the operator's reproducible
# install clobbers by intent, while the default still stops an accident
# from re-populating a volume a guest is living on.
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
# Operator tooling, like make rootfs: run as root, where the rootfs is,
# and it writes one file.  dom0 never runs it; the appliance never
# carries it.
#
# usage: sudo mkvolume.sh <rootfs-dir> <volume> <size>
#
# size as fallocate(1) takes it: 4G, 512M; XFS wants 300M at least.
# SUDO_UID and SUDO_GID, when sudo set them, own the volume.
# MKVOLUME_REBUILD, set, replaces an existing volume atomically instead
# of refusing it; sudo drops it unless it is passed with env(1).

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
# gets one.  C.UTF-8 is the default: the operator's own language,
# region and encoding are not a property of the guest, and a volume
# built on this desktop should read the same as one built anywhere.
# VOLUME_LANG asks for something else, and sudo drops it unless it is
# passed with env(1).
#
# Judged here, with the other arguments: it is known before anything
# is allocated, and a name that is not a locale name should not cost
# a fallocate, an mkfs and a full copy to reject.  Both halves of the
# rule are the reader's: the charset is value_char() and the length is
# LOCALE_MAX, both in kernel/osrelease.h, and conf_value() refuses a
# longer value rather than shortening it — so a name this gate let
# through would build a volume the guest then boots with no LANG at
# all.  regress/test_mkvolume.sh asserts the two numbers still agree.
#
REBUILD="${MKVOLUME_REBUILD:-}"
LOCALE_MAX=64
LOCALE="${VOLUME_LANG:-C.UTF-8}"
case "$LOCALE" in
*[!A-Za-z0-9._@-]*)
	die "not a locale name: $LOCALE" ;;
esac
[ "${#LOCALE}" -le "$LOCALE_MAX" ] ||
    die "not a locale name: $LOCALE"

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
# Made once, unless the operator asked to build the recipe again.  On a
# rebuild anything at the name may be replaced except a directory, which
# a file cannot be renamed over: the fresh volume is still built whole
# below and the name is judged only at the final atomic rename, never
# opened here.  A symlink is not followed — a real directory is -d and
# not -L, a link to one is both, and the rename replaces the link.
if [ -z "$REBUILD" ]; then
	[ ! -e "$_base" ] && [ ! -L "$_base" ] ||
	    die "$VOL exists: a volume is made once, never re-populated (MKVOLUME_REBUILD=1 to replace)"
elif [ -d "$_base" ] && [ ! -L "$_base" ]; then
	die "$VOL is a directory, not a volume to replace"
fi

# Said once both are pinned and before the volume is built: an
# operator's progress line, and the point past which no name the
# caller changes can move the rootfs read or the volume's placement.
echo "mkvolume: building $VOL from $ROOTFS ($SIZE)" >&2

# ── the volume, in a directory of ours until it is whole ───────────
#
# Pinned and judged on the descriptor like the other two, and for the
# same reason: this directory is made inside one the caller owns, and
# write permission on a directory is permission to unlink and rename
# what is in it, whoever owns those.  A caller who replaces our fresh
# 0700 directory with one of their own between the mktemp and the
# first use would have root run every step below — fallocate, mkfs,
# chown — on names they choose.  They cannot make a directory root
# owns, so owner and mode on the descriptor is the whole check.
#
WORK=$(mktemp -d .mkvolume.XXXXXX) || die "cannot make a directory beside $VOL"
exec 9< "$WORK" || die "cannot open the work directory"
MOUNTED=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	# Through the descriptors by the builtin, then relative.
	if [ -n "$MOUNTED" ]; then
		cd /proc/self/fd/9 || return
		if ! umount mnt; then
			echo "mkvolume: $_dir/$WORK/mnt is still mounted; left for you" >&2
			return
		fi
	fi
	cd /proc/self/fd/8 || return
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
cd /proc/self/fd/9 || die "cannot enter the work directory"
[ "$(stat -c '%u %a' .)" = "0 700" ] ||
    die "the work directory is not the one made here"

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
# What the name is does not matter, because the name is never written
# through: rm(1) unlinks whatever is there without following it — a
# link, a fifo, a socket, a device node, a plain file alike — and
# fails only on a directory, which is the one shape that should stop
# the build.  Then noclobber makes the redirect O_EXCL, so it creates
# or it refuses, and there is nothing left for a test of shape to
# decide.  Asking "is it the bad kind?" is how the fifo got in: it
# named symlinks and let every other kind through to a redirect that
# blocks forever on one, as root, with the volume still mounted.
#
[ ! -L mnt/etc ] && [ -d mnt/etc ] ||
    die "the rootfs's etc is not a directory"
rm -f mnt/etc/locale.conf || die "cannot replace the volume's locale"
set -C
printf 'LANG=%s\n' "$LOCALE" > mnt/etc/locale.conf ||
    die "cannot write the volume's locale"
set +C

#
# And an identity of its own.  A machine-id in the rootfs would be
# copied into every volume made from it, so every guest would claim to
# be the same machine — dbus, and anything that keys off it, would see
# one host wearing many faces.  It is a per-installation fact, like the
# locale, so it is made here, where the installation is: sixteen bytes
# of the kernel's randomness, which is what the format is.
#
# /var/lib/dbus/machine-id is a link to this in the rootfs, so writing
# the one name is enough — and it is unlinked first for the reason
# every other write here is.
#
_mid=$(od -An -tx1 -N16 /dev/urandom | tr -d ' \n') ||
    die "cannot read randomness for the volume's machine-id"
[ "${#_mid}" -eq 32 ] || die "short read making the volume's machine-id"
rm -f mnt/etc/machine-id || die "cannot replace the volume's machine-id"
set -C
printf '%s\n' "$_mid" > mnt/etc/machine-id ||
    die "cannot write the volume's machine-id"
set +C
echo "mkvolume: machine-id $_mid" >&2
echo "mkvolume: locale $LOCALE" >&2

#
# A resolver the guest can actually reach.  A VM is a nat guest, and
# net_nat's forward filter drops guest -> every RFC1918 net; the host's
# own resolv.conf names a LAN nameserver, which is therefore unreachable
# from inside the guest.  Write a public resolver, which routes out
# through the NAT like any other public address.  Override with GUEST_DNS.
# Same unlink-first-then-O_EXCL pattern as the writes above: the rootfs's
# resolv.conf may be a symlink it planted.
#
_dns="${GUEST_DNS:-1.1.1.1}"
rm -f mnt/etc/resolv.conf || die "cannot replace the volume's resolv.conf"
set -C
printf 'nameserver %s\n' "$_dns" > mnt/etc/resolv.conf ||
    die "cannot write the volume's resolv.conf"
set +C
echo "mkvolume: dns $_dns" >&2

umount mnt || die "cannot unmount the volume"
MOUNTED=""

# The user's, to open read-write from an unprivileged compositor.
if [ -n "${SUDO_UID:-}" ] && [ -n "${SUDO_GID:-}" ]; then
	chown "$SUDO_UID:$SUDO_GID" vol
fi
chmod 0600 vol
# Into the parent through "..": walked from this directory's inode to
# the directory we opened and judged, whatever the caller has made its
# name point at since.  A fresh build links in, atomic, EEXIST on
# anything at the name.  A rebuild renames over, atomic, replacing
# whatever non-directory is there — the old volume unlinked whole, never
# read.  The rename MUST be mv -fT (--no-target-directory): plain mv -f
# stat's the destination following symlinks, and a caller-planted
# link-to-directory would send the volume INSIDE that directory (root
# writing outside the caller's tree); -T is straight rename(2) — it
# replaces the link itself and refuses a real directory with EISDIR.
if [ -n "$REBUILD" ]; then
	mv -fT vol ../"$_base" || die "$VOL: cannot replace the volume"
else
	ln vol ../"$_base" || die "$VOL: cannot place the volume; is something there now?"
fi
echo "mkvolume: $VOL ($SIZE) from $ROOTFS"
