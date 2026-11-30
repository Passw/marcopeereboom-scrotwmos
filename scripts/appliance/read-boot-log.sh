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
# read-boot-log.sh -- copy the boot logs (boot_log = 1) off a test stick or
# image.  Opens its ESP read-only, recovers the swmdata disk key with a world's
# credential the stub's way (keys_open_disk), opens swmdata read-only, and
# copies the regular files in /swmdata/log (no link, no directory: any world
# holding the disk key can plant one) to <outdir>.  swmdata, the home and
# the kernel store mount ro,nosymfollow,nodev,nosuid,noexec, each over a
# copy-on-write snapshot so its log is replayed and the disk is never
# written (ov_mount); a point is read as it was taken.  Everything is
# opened read-only and torn down on exit; the key file is shredded.
#
# usage: SWM_WPASS=<password> sudo --preserve-env=SWM_WPASS \
#            sh read-boot-log.sh <disk-or-image> <user> [outdir]
#   The password is in the environment, never on sudo's argv (ps shows it).
#   e.g. SWM_WPASS=banana12 sudo --preserve-env=SWM_WPASS \
#            sh scripts/appliance/read-boot-log.sh /dev/sdb marco
#   env: READ_HOME=1  also open the world's home -- the image the slot's own
#        sealed config names (keys_open_disk -c), its name random --
#        read-only with the home key, and list the home into
#        <outdir>/home.ls: what the session wrote there; the home's
#        points (keys_open_disk -p) into <outdir>/points.list, the newest
#        opened read-only under the home key and listed into
#        <outdir>/point.ls.
#   env: READ_KERNELS=1  also open the world's kernel store -- the image
#        its master names (keys_open_disk -k) -- read-only with its key,
#        and copy its kernel/index to <outdir>/kernels.index, its
#        index.sig to <outdir>/kernels.index.sig and its listing to
#        <outdir>/kernels.ls.
#   env: BUILDDIR  where regress/keys_open_disk is (default <repo>/build)
set -eu
umask 077

DISK=${1:?disk or image}; USER_=${2:?username}
OUTDIR=${3:-/var/tmp/swmiso/shots/boot-logs}
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
TOOL="$BUILD/regress/keys_open_disk"

[ "$(id -u)" -eq 0 ] || { echo "read-boot-log: run as root" >&2; exit 1; }
[ -x "$TOOL" ] || { echo "read-boot-log: no $TOOL (make -C regress)" >&2; exit 1; }
[ -n "${SWM_WPASS:-}" ] || { echo "read-boot-log: SWM_WPASS not set" >&2; exit 1; }
# Checked before any key is unsealed.
case ${READ_HOME:-} in
""|1) ;;
*)	echo "read-boot-log: READ_HOME is 1 or unset" >&2
	exit 1 ;; esac
case ${READ_KERNELS:-} in
""|1) ;;
*)	echo "read-boot-log: READ_KERNELS is 1 or unset" >&2
	exit 1 ;; esac

W=$(mktemp -d /var/tmp/swm-bootlog.XXXXXX)
MAP="swm-bootlog-$$"
HMAP="swm-bootlog-home-$$"
KMAP="swm-bootlog-kern-$$"
PMAP="swm-bootlog-point-$$"
LOOP=""
# A mapping closed, waiting out udev's probe of it: a close while udev
# still holds it says busy, and the image under it would stay open.
close_map() {
	_i=0
	while [ -e "/dev/mapper/$1" ] && [ $_i -lt 20 ]; do
		udevadm settle 2>/dev/null
		cryptsetup close "$1" 2>/dev/null && return 0
		sleep 0.5
		_i=$((_i + 1))
	done
	[ ! -e "/dev/mapper/$1" ] ||
	    echo "read-boot-log: $1 stays open" >&2
}
cleanup() {
	umount "$W/kern" 2>/dev/null || true
	ov_close "$KMAP"
	cryptsetup close "$KMAP" 2>/dev/null || true
	umount "$W/point" 2>/dev/null || true
	cryptsetup close "$PMAP" 2>/dev/null || true
	umount "$W/home" 2>/dev/null || true
	ov_close "$HMAP"
	close_map "$HMAP"
	umount "$W/swm" 2>/dev/null || true
	ov_close "$MAP"
	close_map "$MAP"
	umount "$W/esp" 2>/dev/null || true
	[ -n "$LOOP" ] && losetup -d "$LOOP" 2>/dev/null || true
	[ ! -f "$W/cow.loops" ] || while read -r _l; do
		losetup -d "$_l" 2>/dev/null || true
	done < "$W/cow.loops"
	command -v shred >/dev/null 2>&1 &&
	    shred -u "$W/disk.key" "$W/home.key" "$W/kern.key" \
	    2>/dev/null || true
	rm -rf "$W"
}
# A map's XFS mounted with its log replayed and the disk never written:
# a copy-on-write snapshot over the read-only map, the replay's writes in
# a sparse file in W, gone at exit.  A file system a boot left with its
# log not yet written back reads as the next boot sees it; mounted
# norecovery it shows the older metadata, an image or a file not there
# yet ("Structure needs cleaning").
ov_mount() {
	truncate -s 1G "$W/$1.cow" || return 1
	_l=$(losetup -f --show "$W/$1.cow") || return 1
	echo "$_l" >> "$W/cow.loops"
	dmsetup create "$1-ov" --table "0 $(blockdev --getsz \
	    "/dev/mapper/$1") snapshot /dev/mapper/$1 $_l N 8" || return 1
	mount -o ro,nouuid,nosymfollow,nodev,nosuid,noexec "/dev/mapper/$1-ov" \
	    "$2"
}
ov_close() {
	[ ! -e "/dev/mapper/$1-ov" ] || dmsetup remove "$1-ov" 2>/dev/null || true
}
trap cleanup EXIT INT TERM HUP
mkdir -p "$W/esp" "$W/swm" "$W/home" "$W/kern" "$W/point"

# swmdata by its GPT name, not its number: partition 2 on the stick, 3 on a
# disk the installer laid down with swap.  The ESP is partition 1 on both.
if [ -b "$DISK" ]; then
	_dev=$DISK
else
	LOOP=$(losetup -f --show -P -r "$DISK")
	_dev=$LOOP
fi
# The GPT entry read off the device itself (blkid -p), not udev's database,
# which a partition just attached may not be in yet: the ESP by its number,
# 1 (lsblk lists the partitions as they attached, not by number), swmdata
# by its name; each waited for.
_n=0
while :; do
	P1= P2=
	for _p in $(lsblk -lnpo NAME "$_dev" | tail -n +2); do
		[ "$(blkid -p -o value -s PART_ENTRY_NUMBER "$_p" 2>/dev/null)" = \
		    1 ] && P1=$_p
		[ "$(blkid -p -o value -s PART_ENTRY_NAME "$_p" 2>/dev/null)" = \
		    swmdata ] && P2=$_p
	done
	[ -n "$P1" ] &&
	    [ -b "$P1" ] && [ -n "$P2" ] && [ -b "$P2" ] && break
	[ "$_n" -lt 50 ] ||
	    { echo "read-boot-log: no ESP or no swmdata partition on $DISK" >&2
	    exit 1; }
	sleep 0.1
	_n=$(( _n + 1 ))
done

mount -o ro "$P1" "$W/esp"
"$TOOL" "$W/esp" "$USER_" "$W/disk.key" ${READ_HOME:+"$W/home.key"}
[ -z "${READ_KERNELS:-}" ] ||
    "$TOOL" -k "$W/esp" "$USER_" "$W/kern.key" "$W/kern.name"
# The home's name is random: the slot's own config names it, and only a
# name as the installer makes them (32 hex) is taken.  The world's own
# session's home (session_default), not a session added to the world.
HOME_IMG=
if [ -n "${READ_HOME:-}" ]; then
	"$TOOL" -c "$W/esp" "$USER_" "$W/dom0.conf"
	_s=$(sed -n 's/^session_default[[:space:]]*=[[:space:]]*\([a-z0-9]*\)$/\1/p' \
	    "$W/dom0.conf")
	_re="^session_home\[$_s\][[:space:]]*=[[:space:]]*"
	_re="$_re/swmdata/images/\([0-9a-f]\{32\}\)\$"
	HOME_IMG=$(sed -n "s|$_re|\1|p" "$W/dom0.conf")
	[ -n "$HOME_IMG" ] ||
	    { echo "read-boot-log: $USER_'s config names no home" >&2; exit 1; }
fi
cryptsetup open --readonly --type luks2 --volume-key-file "$W/disk.key" \
    "$P2" "$MAP"
shred -u "$W/disk.key" 2>/dev/null || rm -f "$W/disk.key"
ov_mount "$MAP" "$W/swm"
mkdir -p "$OUTDIR"
chown "${SUDO_USER:-root}" "$OUTDIR" 2>/dev/null || true
# The image store's times (one time for all): the store's own and each image's
# access and modify, in seconds, no link followed.  The names are random, and
# every world holding the disk key sees them.
(cd "$W/swm/images" && stat -c '%X %Y %n' . *) > "$OUTDIR/images.times"
chown "${SUDO_USER:-root}" "$OUTDIR/images.times" 2>/dev/null || true
chmod 0644 "$OUTDIR/images.times"
if [ -d "$W/swm/log" ] && [ -n "$(ls -A "$W/swm/log")" ]; then
	# Regular files only: every world holds the disk key and can plant a
	# link here, and the chmod below would follow a copied one.
	for _f in "$W/swm/log"/*; do
		[ -f "$_f" ] && [ ! -L "$_f" ] || continue
		cp "$_f" "$OUTDIR"/
	done
	chown -R "${SUDO_USER:-root}" "$OUTDIR" 2>/dev/null || true
	chmod 0644 "$OUTDIR"/* 2>/dev/null || true
	echo "read-boot-log: copied to $OUTDIR:"
	ls -la "$W/swm/log"
else
	echo "read-boot-log: no boot logs on swmdata (no boot of this world's dom0 yet)"
fi
if [ -n "${READ_HOME:-}" ]; then
	cryptsetup open --readonly --type luks2 --volume-key-file "$W/home.key" \
	    "$W/swm/images/$HOME_IMG" "$HMAP"
	# The session's points, in its directory tt/<hex>: a line each,
	# newest first, "<hour> <path>"; each opened under the home key as
	# the home is, read-only, its log not replayed: the newest listed
	# (point.ls), and each one's travel.log, the time travel leg's
	# file, kept as travel.<hour> ("none" when it has none).
	"$TOOL" -p "$W/esp" "$USER_" "$W/swm/images" "$_s" \
	    > "$OUTDIR/points.list"
	_first=1
	while read -r _hour _pt; do
		[ -n "$_pt" ] || continue
		cryptsetup open --readonly --type luks2 \
		    --volume-key-file "$W/home.key" "$W/swm/images/$_pt" "$PMAP"
		mount -o ro,norecovery,nouuid,nosymfollow,nodev,nosuid,noexec \
		    "/dev/mapper/$PMAP" "$W/point"
		if [ "$_first" = 1 ]; then
			(cd "$W/point" && find . -maxdepth 4 \
			    -printf '%U %G %m %p\n' | sort) > "$OUTDIR/point.ls"
			_first=0
		fi
		if [ -f "$W/point/travel.log" ] && [ ! -L "$W/point/travel.log" ]
		then
			cp "$W/point/travel.log" "$OUTDIR/travel.$_hour"
		else
			echo none > "$OUTDIR/travel.$_hour"
		fi
		chown "${SUDO_USER:-root}" "$OUTDIR/travel.$_hour" 2>/dev/null ||
		    true
		chmod 0644 "$OUTDIR/travel.$_hour"
		umount "$W/point"
		cryptsetup close "$PMAP"
	done < "$OUTDIR/points.list"
	shred -u "$W/home.key" 2>/dev/null || rm -f "$W/home.key"
	ov_mount "$HMAP" "$W/home"
	# Four levels down, owner and mode by number: enough to see what the
	# session wrote (an application's profile lives in ~/.config/...).
	(cd "$W/home" && find . -maxdepth 4 -printf '%U %G %m %p\n' |
	    sort) > "$OUTDIR/home.ls"
	# The stick's probes (MOD+Shift+F9, F10, F11, F8, F7, F2), when they
	# ran: mounts, the network, the internet, the share, its chmod and
	# chgrp, a hot-plug disk.
	# Their mtimes kept: the caller tells this boot's from an earlier
	# one's.
	for _p in mnt.probe net.probe web.probe share.probe cg.probe \
	    hot.probe travel.log; do
		[ -f "$W/home/$_p" ] && [ ! -L "$W/home/$_p" ] || continue
		cp -p "$W/home/$_p" "$OUTDIR/$_p"
	done
	chown "${SUDO_USER:-root}" "$OUTDIR/points.list" "$OUTDIR/point.ls" \
	    2>/dev/null || true
	chmod 0644 "$OUTDIR/points.list" "$OUTDIR/point.ls" 2>/dev/null || true
	chown "${SUDO_USER:-root}" "$OUTDIR/home.ls" "$OUTDIR/mnt.probe" \
	    "$OUTDIR/net.probe" "$OUTDIR/web.probe" "$OUTDIR/share.probe" \
	    "$OUTDIR/cg.probe" "$OUTDIR/hot.probe" "$OUTDIR/travel.log" \
	    2>/dev/null || true
	chmod 0644 "$OUTDIR/home.ls" "$OUTDIR/mnt.probe" "$OUTDIR/net.probe" \
	    "$OUTDIR/web.probe" "$OUTDIR/share.probe" "$OUTDIR/cg.probe" \
	    "$OUTDIR/hot.probe" "$OUTDIR/travel.log" 2>/dev/null || true
	echo "read-boot-log: the home ($HOME_IMG) listed in $OUTDIR/home.ls"
fi
if [ -n "${READ_KERNELS:-}" ]; then
	_k=$(cat "$W/kern.name")
	case $_k in
	*[!0-9a-f]* | "") echo "read-boot-log: no kernel store name" >&2
		exit 1 ;;
	esac
	cryptsetup open --readonly --type luks2 --volume-key-file \
	    "$W/kern.key" "$W/swm/images/$_k" "$KMAP"
	shred -u "$W/kern.key" 2>/dev/null || rm -f "$W/kern.key"
	ov_mount "$KMAP" "$W/kern"
	cp "$W/kern/kernel/index" "$OUTDIR/kernels.index"
	cp "$W/kern/kernel/index.sig" "$OUTDIR/kernels.index.sig"
	(cd "$W/kern" && find . -printf '%U %G %m %s %p\n' | sort) > \
	    "$OUTDIR/kernels.ls"
	chown "${SUDO_USER:-root}" "$OUTDIR/kernels.index" \
	    "$OUTDIR/kernels.index.sig" "$OUTDIR/kernels.ls" 2>/dev/null || true
	chmod 0644 "$OUTDIR/kernels.index" "$OUTDIR/kernels.index.sig" \
	    "$OUTDIR/kernels.ls"
	echo "read-boot-log: the kernel store ($_k) in $OUTDIR/kernels.index"
fi
