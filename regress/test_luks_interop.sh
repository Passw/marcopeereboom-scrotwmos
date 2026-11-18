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
# test_luks_interop -- a session image the installer and rescue format
# with cryptsetup opens the dom0's way, with no cryptsetup.  The image is
# LUKS2 at the pinned 16 MiB offset (DMCRYPT_LUKS2_OFFSET_SECTORS), its
# volume key keys_data_key(world master, session id); the dom0 maps the
# data past the header with that key, ioctl only (dmcrypt.c).
#
#   derive     the volume key of a world's master, and of another's
#   format     cryptsetup luksFormat: luks2, aes-xts-plain64, 512 bits,
#              the volume key given, the pinned offset
#   write      a pattern through cryptsetup's own mapping
#   dom0       dmcrypt_luks_probe with the volume key reads the pattern
#   decoy      with another world's key it does not, where the volume
#              key reads it
#
# usage: sh test_luks_interop.sh [builddir]  (root, cryptsetup)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
PROBE="$B/dmcrypt_luks_probe"
DERIVE="$B/keys_data_key_file"

OFFSET_SECTORS=32768		# DMCRYPT_LUKS2_OFFSET_SECTORS (16 MiB)
PAT_BYTE_OCTAL='\134'		# 0x5c, PAT_BYTE in dmcrypt_luks_probe.c
IMG_MIB=48			# the header's 16 MiB and some data
SESSION_ID=work			# the session id keys_data_key takes
MAPNAME="swm-luks-interop-$$"

. "$(dirname "$0")/tally.sh"
PLAN=5

[ "$(id -u)" = 0 ] || skip "not root (loop, device-mapper, cryptsetup)"
command -v cryptsetup > /dev/null 2>&1 || skip "no cryptsetup"

WORK=$(mktemp -d /tmp/swm-luks-interop.XXXXXX) || exit 1
IMG="$WORK/session.img"
cleanup() {
	cryptsetup close "$MAPNAME" 2> /dev/null
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# t <what> <shell test>: one assert.
t() {
	if eval "$2"; then
		pass "$1"
	else
		fail "$1" "$2"
	fi
}

# The 32-byte masters keys.wrap yields on unlock: this world's, and
# another's (a decoy's); each one's volume key, the 64 bytes the
# installer gives cryptsetup and the compositor derives at launch.
dd if=/dev/urandom of="$WORK/master" bs=32 count=1 status=none
dd if=/dev/urandom of="$WORK/other" bs=32 count=1 status=none
t "derive: the volume key of a world's master and of another's" \
    '"$DERIVE" "$WORK/master" "$SESSION_ID" "$WORK/vkey" &&
    "$DERIVE" "$WORK/other" "$SESSION_ID" "$WORK/wkey" &&
    ! cmp -s "$WORK/vkey" "$WORK/wkey"'
head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$WORK/pass"
dd if=/dev/zero of="$IMG" bs=1M count="$IMG_MIB" status=none

# The installer's recipe: the volume key pinned, the data at the offset
# the dom0 maps; a keyslot passphrase the dom0 never uses.
t "format: luks2, aes-xts-plain64, 512 bits, offset $OFFSET_SECTORS" \
    'cryptsetup luksFormat --type luks2 --cipher aes-xts-plain64 \
    --key-size 512 --pbkdf pbkdf2 --pbkdf-force-iterations 1000 \
    --sector-size 4096 --volume-key-file "$WORK/vkey" \
    --offset "$OFFSET_SECTORS" --batch-mode "$IMG" \
    --key-file "$WORK/pass"'

# 4096 bytes of 0x5c at the data's start, through cryptsetup's mapping.
printf "$PAT_BYTE_OCTAL%.0s" $(seq 1 4096) > "$WORK/pat"
t "write: a pattern through cryptsetup's own mapping" \
    'cryptsetup open --type luks2 "$IMG" "$MAPNAME" \
    --key-file "$WORK/pass" &&
    dd if="$WORK/pat" of="/dev/mapper/$MAPNAME" bs=4096 count=1 \
    conv=fsync status=none && cryptsetup close "$MAPNAME"'

t "dom0: the ioctl-only open with the volume key reads it" \
    '"$PROBE" "$IMG" "$WORK/vkey" match'
t "decoy: the volume key reads it, another world's key does not" \
    '"$PROBE" "$IMG" "$WORK/vkey" match &&
    "$PROBE" "$IMG" "$WORK/wkey" garbage'

tally_done
