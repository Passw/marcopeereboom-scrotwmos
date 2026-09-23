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
# mk-session-image-luks.sh -- build ONE encrypted session image: a LUKS2
# container whose VOLUME KEY is keys_data_key(master, session-name), formatted
# EXACTLY as the dom0 opens it (aes-xts-plain64, key-size 512, --offset 32768,
# 4096-byte sector), with an XFS filesystem inside populated from a rootfs dir.
#
# This is the reproducible provisioning the dom0 consumes ioctl-only at boot
# (lib/libsession/monitor_keys.c + dmcrypt.c); the crypto recipe is the one
# proven by verify-session-image-luks.sh.  Root only (loop + cryptsetup).
#
# usage: sudo sh mk-session-image-luks.sh <master-file> <name> <src-rootfs-dir> <out.img> [size]
#   <master-file>  32 raw bytes: the world master (e.g. mkkeys SWM_MASTER_OUT<n>)
#   <name>         the session name; the id fed to keys_data_key (e.g. "work")
#   <src-rootfs-dir> a populated rootfs directory copied into the image
#   <out.img>      the LUKS2 image file to create
#   [size]         image size (default: source size + 512 MiB slack), e.g. 3G
set -eu
umask 077	# any key/passphrase spill (e.g. the keyslot pass below) stays 0600

MASTERF=${1:?master-file}; NAME=${2:?name}; SRC=${3:?src-rootfs-dir}
OUT=${4:?out.img}; SIZE=${5:-}

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
DERIVE="$BUILD/regress/keys_data_key_file"
OFFSET_SECTORS=32768			# DMCRYPT_LUKS2_OFFSET_SECTORS (16 MiB)
MAP="swm-mkimg-$$"

[ "$(id -u)" -eq 0 ] || { echo "mk-session-image-luks: run as root" >&2; exit 1; }
command -v cryptsetup >/dev/null 2>&1 || { echo "need cryptsetup" >&2; exit 1; }
command -v mkfs.xfs   >/dev/null 2>&1 || { echo "need mkfs.xfs" >&2; exit 1; }
[ -x "$DERIVE" ] || { echo "missing $DERIVE (make -C regress)" >&2; exit 1; }
[ "$(wc -c < "$MASTERF")" = 32 ] || { echo "master-file must be 32 bytes" >&2; exit 1; }
[ -d "$SRC" ] || { echo "src rootfs dir $SRC missing" >&2; exit 1; }

WORK=$(mktemp -d /var/tmp/swm-mkimg.XXXXXX)
VKEY="$WORK/vkey"; PASS="$WORK/pass"; MNT="$WORK/mnt"; mkdir -p "$MNT"
cleanup() {
	umount "$MNT" 2>/dev/null || true
	cryptsetup close "$MAP" 2>/dev/null || true
	# shred the on-disk key material this script had to spill
	command -v shred >/dev/null 2>&1 && shred -u "$VKEY" "$PASS" 2>/dev/null || true
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM HUP

# Volume key = keys_data_key(master, name) -- the exact 64 bytes the dom0 derives.
"$DERIVE" "$MASTERF" "$NAME" "$VKEY"
head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$PASS"	# keyslot pass (unused by dom0)

if [ -z "$SIZE" ]; then
	need_mib=$(du -sm "$SRC" | cut -f1)
	SIZE=$(( need_mib + 512 ))M
fi
echo "mk-session-image-luks: $OUT ($SIZE), volume key = keys_data_key(master,$NAME)"
rm -f "$OUT"
fallocate -l "$SIZE" "$OUT" 2>/dev/null || truncate -s "$SIZE" "$OUT"

# Format EXACTLY as the dom0 opens it: aes-xts-plain64, 512-bit, data at 32768,
# 4096-byte sectors (dmcrypt.c hardcodes sector_size:4096; pin it here rather
# than take a device-dependent cryptsetup default).
cryptsetup luksFormat --type luks2 \
	--cipher aes-xts-plain64 --key-size 512 \
	--pbkdf pbkdf2 --pbkdf-force-iterations 1000 \
	--sector-size 4096 \
	--volume-key-file "$VKEY" \
	--offset "$OFFSET_SECTORS" \
	--batch-mode "$OUT" --key-file "$PASS"
cryptsetup open --type luks2 "$OUT" "$MAP" --key-file "$PASS"

mkfs.xfs -q "/dev/mapper/$MAP"
mount "/dev/mapper/$MAP" "$MNT"
# Copy the rootfs in; preserve perms/owners.  The container traverses / as its
# session uid, so the root must be 0755 (mk-session-volume.sh does the same).
cp -a "$SRC"/. "$MNT"/
chmod 0755 "$MNT"
sync
umount "$MNT"
cryptsetup close "$MAP"
echo "mk-session-image-luks: done -> $OUT"
