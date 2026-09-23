#!/bin/sh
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
# LUKS2 interop proof (reproducible; needs root + cryptsetup, i.e. a test
# machine or a real install/rescue environment -- NOT a live desktop).
#
# The installer/rescue LUKS2-format a session image with cryptsetup, volume key
# = keys_data_key, at the pinned 16 MiB offset (DMCRYPT_LUKS2_OFFSET_SECTORS).
# The daemonless dom0 then opens that image WITHOUT cryptsetup, mapping the data
# area past the header with the same volume key (dmcrypt.c, ioctl-only).  This
# script proves the two agree: cryptsetup writes a pattern through its own LUKS2
# mapping; dmcrypt_luks_probe opens the image the dom0 way and confirms the
# pattern is there with the right key and is NOT recovered with a wrong key.
#
# Usage: run from the repo root (build/ must be built).  Honors $BUILDDIR.

set -eu

OFFSET_SECTORS=32768			# DMCRYPT_LUKS2_OFFSET_SECTORS (16 MiB)
PAT_BYTE_OCTAL='\134'			# 0x5c == PAT_BYTE in dmcrypt_luks_probe.c
IMG_MIB=48				# header (16 MiB) + a little data
MAPNAME="swm-luks-interop-$$"

BUILDDIR=${BUILDDIR:-build}
PROBE="$BUILDDIR/regress/dmcrypt_luks_probe"
DERIVE="$BUILDDIR/regress/keys_data_key_file"
SESSION_ID=${SESSION_ID:-work}		# the per-session id fed to keys_data_key

fail() { echo "FAIL: $*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || fail "must run as root (loop + device-mapper + cryptsetup)"
command -v cryptsetup >/dev/null 2>&1 || fail "cryptsetup not found (install/rescue tooling)"
[ -x "$PROBE" ] || fail "$PROBE not built (make -C regress $BUILDDIR/regress/dmcrypt_luks_probe)"
[ -x "$DERIVE" ] || fail "$DERIVE not built (make -C regress $BUILDDIR/regress/keys_data_key_file)"

WORK=$(mktemp -d /tmp/swm-luks-interop.XXXXXX)
IMG="$WORK/session.img"
VKEY="$WORK/volkey"		# 64 raw bytes = the volume key = keys_data_key
WKEY="$WORK/wrongkey"
PASS="$WORK/pass"		# a keyslot passphrase (unused by the dom0 path)
MASTER="$WORK/master"		# a 32-byte world master (keys.wrap yields this)
WMASTER="$WORK/wrong_master"	# a different world's master (e.g. a decoy)

cleanup() {
	cryptsetup close "$MAPNAME" 2>/dev/null || true
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

# The PRODUCTION derivation: a 32-byte world master (what keys.wrap yields on
# unlock), then the volume key = keys_data_key(master, SESSION_ID) -- the exact
# 64 bytes the installer feeds cryptsetup and the compositor derives at launch.
# The wrong key is a DIFFERENT world's derived key (a decoy master), so this
# also proves a decoy cannot open another world's image.
dd if=/dev/urandom of="$MASTER" bs=32 count=1 status=none
dd if=/dev/urandom of="$WMASTER" bs=32 count=1 status=none
"$DERIVE" "$MASTER" "$SESSION_ID" "$VKEY" || fail "keys_data_key derivation failed"
"$DERIVE" "$WMASTER" "$SESSION_ID" "$WKEY" || fail "wrong-master derivation failed"
head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n' >"$PASS"

dd if=/dev/zero of="$IMG" bs=1M count="$IMG_MIB" status=none

echo "=== luksFormat (type luks2, aes-xts-plain64, 512-bit, offset $OFFSET_SECTORS) ==="
# --volume-key-file pins the master key to our known 64 bytes; --offset places
# the data area exactly where the dom0 maps it.  This is the installer recipe.
cryptsetup luksFormat --type luks2 \
	--cipher aes-xts-plain64 --key-size 512 \
	--pbkdf pbkdf2 --pbkdf-force-iterations 1000 \
	--sector-size 4096 \
	--volume-key-file "$VKEY" \
	--offset "$OFFSET_SECTORS" \
	--batch-mode "$IMG" --key-file "$PASS"

echo "=== cryptsetup open + write a known pattern through ITS mapping ==="
cryptsetup open --type luks2 "$IMG" "$MAPNAME" --key-file "$PASS"
# 4096 bytes of 0x5c at offset 0 of the plaintext data area.
printf "$PAT_BYTE_OCTAL%.0s" $(seq 1 4096) >"$WORK/pat"
dd if="$WORK/pat" of="/dev/mapper/$MAPNAME" bs=4096 count=1 conv=fsync status=none
cryptsetup close "$MAPNAME"

echo "=== dom0 ioctl-only open with the VOLUME KEY must read the pattern ==="
"$PROBE" "$IMG" "$VKEY" match || fail "ioctl-only open did not recover cryptsetup's plaintext"

echo "=== dom0 open with ANOTHER WORLD's key (decoy master) must NOT read it ==="
"$PROBE" "$IMG" "$WKEY" garbage || fail "a different world's key recovered the plaintext"

echo
echo "PASS: master -> keys_data_key -> LUKS2 volume key -> dom0 ioctl-only open,"
echo "      and a different world's derived key cannot open the image"
