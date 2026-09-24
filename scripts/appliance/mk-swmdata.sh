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
# mk-swmdata.sh -- make a world's /swmdata data disk (a labelled XFS image).
#
# A world's persistent user data lives on its own swmdata disk (A and B share
# one; rescue and decoy each get their own).  The dom0 mounts it rw at /srv/work
# and the container binds it to /home/work.  This makes an empty XFS image with
# a label so it can be found by label (and identified in the guest).
#
# Layer 1: with MK_SWMDATA_KEY=<file> (the 64-byte shared disk key,
# e.g. mkkeys SWM_DISK_OUT) the disk is FDE instead: LUKS2 whose VOLUME key is
# that key, laid EXACTLY as the dom0 monitor opens it ioctl-only (aes-xts-plain64,
# 512-bit, data at 32768 sectors, 4096-byte sector), with the label on the LUKS2
# header (the XFS inside is ciphertext until opened) and a plain XFS inside.
# MK_SWMDATA_POPULATE=<dir> copies a tree onto the new filesystem (e.g. images/).
# The FDE and populate paths need root (cryptsetup, mount).
#
# out may be a block device (a partition), written in place; size is then
# the device's.
#
# usage: sh scripts/appliance/mk-swmdata.sh <label> [out.img] [size]
#   e.g. sh scripts/appliance/mk-swmdata.sh swmdata-ab ~/swmdata-ab.img 512M
#        sudo MK_SWMDATA_KEY=disk.key MK_SWMDATA_POPULATE=tree \
#            sh scripts/appliance/mk-swmdata.sh swmdata out.img 3G
set -eu
umask 077	# the keyslot passphrase spill below stays 0600

LABEL=${1:?usage: mk-swmdata.sh <label> [out.img] [size]}
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
# An empty home (system account, empty passwd field) would put OUT at / and
# reformat a root-level image -- refuse rather than write to the filesystem root.
[ -n "$_home" ] || { echo "mk-swmdata: cannot resolve home for ${SUDO_USER:-$USER}; pass out.img" >&2; exit 1; }
OUT=${2:-$_home/$LABEL.img}
SIZE=${3:-512M}

command -v mkfs.xfs >/dev/null 2>&1 || { echo "mk-swmdata: need mkfs.xfs" >&2; exit 1; }
# XFS labels are max 12 bytes.
[ "${#LABEL}" -le 12 ] || { echo "mk-swmdata: label '$LABEL' > 12 bytes (XFS limit)" >&2; exit 1; }

# A swmdata disk holds a world's PERSISTENT user data -- never silently
# reformat an existing one.  MK_SWMDATA_REBUILD=1 lifts the refusal so
# re-creation stays scriptable but is always deliberate (mirrors mkvolume).
[ -e "$OUT" ] && [ -z "${MK_SWMDATA_REBUILD:-}" ] && \
    { echo "mk-swmdata: $OUT exists; set MK_SWMDATA_REBUILD=1 to reformat (DESTROYS its data)" >&2; exit 1; }

KEYF=${MK_SWMDATA_KEY:-}
POP=${MK_SWMDATA_POPULATE:-}
if [ -n "$KEYF$POP" ]; then
	[ "$(id -u)" -eq 0 ] || { echo "mk-swmdata: FDE/populate needs root" >&2; exit 1; }
fi
if [ -n "$KEYF" ]; then
	command -v cryptsetup >/dev/null 2>&1 || { echo "mk-swmdata: need cryptsetup" >&2; exit 1; }
	[ "$(wc -c < "$KEYF")" = 64 ] || { echo "mk-swmdata: $KEYF must be 64 bytes" >&2; exit 1; }
fi
[ -z "$POP" ] || [ -d "$POP" ] || { echo "mk-swmdata: no dir $POP" >&2; exit 1; }

WORK=$(mktemp -d /var/tmp/mk-swmdata.XXXXXX)
MAP="swm-mkdata-$$"
MNT="$WORK/mnt"; mkdir -p "$MNT"
cleanup() {
	umount "$MNT" 2>/dev/null || true
	[ -z "$KEYF" ] || cryptsetup close "$MAP" 2>/dev/null || true
	command -v shred >/dev/null 2>&1 && shred -u "$WORK/pass" 2>/dev/null || true
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM HUP

# OUT may be a block device (a partition of an image being assembled): it is
# written in place, sized by the device, and never removed.  The -e refusal
# above already demands MK_SWMDATA_REBUILD for it.
if [ ! -b "$OUT" ]; then
	rm -f "$OUT"
	truncate -s "$SIZE" "$OUT"
fi
if [ -n "$KEYF" ]; then
	# Keyslot 0 takes a random throwaway passphrase only so cryptsetup can
	# open the disk here; the dom0 opens it with the volume key directly.
	head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$WORK/pass"
	cryptsetup luksFormat --type luks2 --label "$LABEL" \
		--cipher aes-xts-plain64 --key-size 512 --sector-size 4096 \
		--pbkdf pbkdf2 --pbkdf-force-iterations 1000 \
		--volume-key-file "$KEYF" --offset 32768 \
		--batch-mode "$OUT" --key-file "$WORK/pass"
	cryptsetup open --type luks2 "$OUT" "$MAP" --key-file "$WORK/pass"
	shred -u "$WORK/pass" 2>/dev/null || rm -f "$WORK/pass"
	DEV="/dev/mapper/$MAP"
else
	DEV="$OUT"
fi
# mkfs.xfs on a regular file needs no root or loop device.
mkfs.xfs -q -L "$LABEL" "$DEV" >/dev/null
if [ -n "$POP" ]; then
	mount "$DEV" "$MNT"
	# Thin images stay thin: their holes are not written out.
	cp -a --sparse=always "$POP"/. "$MNT"/
	sync
	umount "$MNT"
fi
[ -z "$KEYF" ] || cryptsetup close "$MAP"
[ -b "$OUT" ] || { [ -n "${SUDO_USER:-}" ] && chown "$SUDO_USER" "$OUT" 2>/dev/null; } || true
echo "mk-swmdata: $OUT ($SIZE, ${KEYF:+LUKS2 FDE + }XFS, label=$LABEL)"
