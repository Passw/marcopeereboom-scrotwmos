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

# make volume on a fake rootfs: the volume carries the rootfs (read back
# by the host once, before any guest ran, the one time that is allowed)
# and is the user's, 0600; its locale, machine-id and resolver are its
# own, its XFS label the one asked for, and a rootfs that plants a link
# or a fifo where they go does not send root anywhere; a volume that
# exists is made, untouched, and one removed is made again whole; a
# mount and a file a killed make left are cleared by the next; a link at
# the name is replaced, not followed; a bad locale or label, a rootfs
# that is not one, the host's root, a missing directory, a directory at
# the name and a size below XFS's minimum are refused with nothing left
# beside the name.  Root for the mounts: under passwordless sudo, and an
# announced skip without.
#
# usage: sh test_volume.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MK="$ROOT/mk/volume.mk"

. "$ROOT/regress/tally.sh"
PLAN=24

for _t in mkfs.xfs fallocate mountpoint; do
	command -v "$_t" > /dev/null 2>&1 || skip "$_t not installed"
done
if ! sudo -n true 2> /dev/null; then
	skip_note "no passwordless sudo; make volume mounts" 24
	tally_done
fi
unset MAKEFLAGS MFLAGS MAKELEVEL

WORK=$(mktemp -d "${TMPDIR:-/tmp}/volume.XXXXXX")
MNT=""
# The volume unmounted and its mount point gone.
mnt_done() {
	sudo -n umount "$MNT" 2> /dev/null || true
	rmdir "$MNT" 2> /dev/null || true
	MNT=""
}
cleanup() {
	trap : INT TERM HUP
	[ -n "$MNT" ] && mnt_done
	for _m in "$WORK"/*.mnt; do
		mountpoint -q "$_m" 2> /dev/null && sudo -n umount "$_m"
	done
	sudo -n rm -rf "$WORK" 2> /dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

mkdir -p "$WORK/rootfs/etc" "$WORK/rootfs/bin" "$WORK/bare"
printf 'NAME="Fake"\nID=fake\n' > "$WORK/rootfs/etc/os-release"
# A locale and a resolver of its own, so a volume that carries the
# asked-for ones proves make wrote them over what the rootfs had.
printf 'LANG=zz_ZZ.UTF-8\n' > "$WORK/rootfs/etc/locale.conf"
printf 'nameserver 192.168.1.1\n' > "$WORK/rootfs/etc/resolv.conf"
printf '#!/bin/sh\n' > "$WORK/rootfs/bin/sh"
chmod 0755 "$WORK/rootfs/bin/sh"

# make volume <rootfs> <volume> [VAR=value ...]; the log in $WORK/log.
mkvol() {
	_r=$1 _v=$2
	shift 2
	make -s -f "$MK" volume ROOTFS="$_r" VOLUME="$_v" VOLUME_SIZE=512M \
	    "$@" > "$WORK/log" 2>&1
}
# Nothing of make's is left beside the volume's name.
clean() {	# clean <volume>
	[ ! -e "$1.tmp" ] && [ ! -e "$1.mnt" ]
}
# Refused for the reason given, the volume not made, nothing left.
refused() {	# refused <reason> <volume>
	grep -q "$1" "$WORK/log" && [ ! -e "$2" ] && [ ! -L "$2" ] && clean "$2"
}
# The volume mounted read-only at MNT.
ro() {
	MNT=$(mktemp -d "${TMPDIR:-/tmp}/volume-mnt.XXXXXX")
	sudo -n mount -o ro,loop "$1" "$MNT" 2> "$WORK/mount.log"
}
etc() {	# etc <file>: a file of the mounted volume's etc
	sudo -n cat "$MNT/etc/$1" 2> /dev/null
}

echo "--- test_volume ---"

VOL="$WORK/vol.img"
if mkvol "$WORK/rootfs" "$VOL" && \
    [ "$(stat -c %U "$VOL")" = "$(id -un)" ] && \
    [ "$(stat -c %a "$VOL")" = "600" ] && clean "$VOL"; then
	if ro "$VOL" && [ "$(etc os-release)" = \
	    "$(cat "$WORK/rootfs/etc/os-release")" ] && \
	    [ "$(sudo -n stat -c %a "$MNT/bin/sh")" = "755" ]; then
		pass "the volume carries the rootfs, is the user's 0600, nothing left beside it"
	else
		sed 's/^/    /' "$WORK/mount.log"
		fail "the volume does not carry the rootfs"
	fi
	if [ "$(etc locale.conf)" = "LANG=C.UTF-8" ] && \
	    [ "$(etc resolv.conf)" = "nameserver 1.1.1.1" ]; then
		pass "with no VOLUME_LANG or GUEST_DNS: C.UTF-8 and a public resolver, not the rootfs's"
	else
		etc locale.conf | sed 's/^/    /'
		etc resolv.conf | sed 's/^/    /'
		fail "the default locale or resolver is wrong"
	fi
	mnt_done
else
	sed 's/^/    /' "$WORK/log"
	ls -lA "$WORK" | sed 's/^/    /'
	fail "make volume could not make a volume from a rootfs"
	fail "no volume to read the defaults from"
fi

VOL3="$WORK/vol-lang.img"
if mkvol "$WORK/rootfs" "$VOL3" VOLUME_LANG=xx_YY.UTF-8 GUEST_DNS=9.9.9.9 &&
    ro "$VOL3" && [ "$(etc locale.conf)" = "LANG=xx_YY.UTF-8" ] &&
    [ "$(etc resolv.conf)" = "nameserver 9.9.9.9" ]; then
	pass "the volume carries the locale and the resolver it was told to"
else
	sed 's/^/    /' "$WORK/log"
	fail "the volume does not carry the locale or the resolver"
fi
mnt_done

VOL4="$WORK/vol-badlang.img"
if mkvol "$WORK/rootfs" "$VOL4" VOLUME_LANG='en_US.UTF-8; touch /x'; then
	fail "make volume took a locale that is not a locale name"
elif refused 'not a locale name' "$VOL4"; then
	pass "a locale that is not a locale name is refused, before anything is made"
else
	sed 's/^/    /' "$WORK/log"
	fail "a bad locale was refused for the wrong reason"
fi

VOL9="$WORK/vol-label.img"
if mkvol "$WORK/rootfs" "$VOL9" VOLUME_LABEL=swm-work &&
    [ "$(sudo -n xfs_admin -l "$VOL9" 2> /dev/null)" = 'label = "swm-work"' ]
then
	pass "the volume carries the XFS label it was told to"
else
	sed 's/^/    /' "$WORK/log"
	fail "the volume does not carry its label"
fi
VOL10="$WORK/vol-badlabel.img"
if mkvol "$WORK/rootfs" "$VOL10" VOLUME_LABEL='a;b'; then
	fail "make volume took a label that is not one"
elif refused 'not an XFS label' "$VOL10"; then
	pass "a label that is not an XFS label is refused, before anything is made"
else
	sed 's/^/    /' "$WORK/log"
	fail "a bad label was refused for the wrong reason"
fi

VOL8="$WORK/vol-longlang.img"
_long=$(awk 'BEGIN { s = ""; while (length(s) < 65) s = s "a"; print s }')
if mkvol "$WORK/rootfs" "$VOL8" VOLUME_LANG="$_long"; then
	fail "make volume took a locale name longer than the guest will read"
elif refused 'not a locale name' "$VOL8"; then
	pass "a locale name too long for the reader is refused before anything is made"
else
	sed 's/^/    /' "$WORK/log"
	fail "the long locale name was refused for the wrong reason, or left something"
fi

# The number the gate uses is the reader's: conf_value() refuses a
# longer value rather than shortening it, so a guest would boot with no
# LANG at all.
_wr=$(sed -n 's/^VOLUME_LOCALE_MAX = \([0-9][0-9]*\)$/\1/p' "$MK" | head -1)
_rd=$(sed -n 's/^#define[ \t]*CONF_LOCALE_MAX[ \t]*\([0-9][0-9]*\).*$/\1/p' \
    "$ROOT/kernel/osrelease.h" | head -1)
if [ -n "$_wr" ] && [ -n "$_rd" ] && [ "$_wr" = "$_rd" ]; then
	pass "make volume's locale limit is the guest reader's ($_wr)"
else
	echo "    mk/volume.mk says '$_wr', kernel/osrelease.h says '$_rd'"
	fail "the writer's locale limit and the reader's disagree"
fi

# A rootfs that points its locale at somewhere else does not send root
# there: the name is unlinked and made O_EXCL.
VOL5="$WORK/vol-link.img"
CANARY="$WORK/canary"
rm -f "$WORK/rootfs/etc/locale.conf"
ln -s "$CANARY" "$WORK/rootfs/etc/locale.conf"
if mkvol "$WORK/rootfs" "$VOL5" VOLUME_LANG=xx_YY.UTF-8 && ro "$VOL5" &&
    [ ! -e "$CANARY" ] && [ ! -L "$CANARY" ] &&
    [ "$(etc locale.conf)" = "LANG=xx_YY.UTF-8" ]; then
	pass "a locale the rootfs pointed elsewhere does not escape the volume"
else
	sed 's/^/    /' "$WORK/log"
	ls -la "$CANARY" 2>&1 | sed 's/^/    /'
	fail "root wrote through the rootfs's link, or the volume has no locale"
fi
mnt_done

# A fifo where the locale goes does not stop make for hours: a redirect
# onto a fifo with no reader blocks forever, as root, with the volume
# mounted.  Bounded, because a suite that asserts against a hang must
# not be the thing that hangs.
VOL6="$WORK/vol-fifo.img"
rm -f "$WORK/rootfs/etc/locale.conf"
mkfifo "$WORK/rootfs/etc/locale.conf"
if timeout 120 make -s -f "$MK" volume ROOTFS="$WORK/rootfs" VOLUME="$VOL6" \
    VOLUME_SIZE=512M VOLUME_LANG=xx_YY.UTF-8 > "$WORK/log" 2>&1 &&
    ro "$VOL6" && [ "$(etc locale.conf)" = "LANG=xx_YY.UTF-8" ]; then
	pass "a fifo where the locale goes is replaced, not written through"
else
	sed 's/^/    /' "$WORK/log"
	fail "the fifo hung make, or was not replaced by a plain locale file"
fi
mnt_done
rm -f "$WORK/rootfs/etc/locale.conf"
printf 'LANG=zz_ZZ.UTF-8\n' > "$WORK/rootfs/etc/locale.conf"

# Each volume is its own machine: a machine-id in the rootfs would make
# every guest built from it the same one.
VOLM="$WORK/vol-mid.img"
printf 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n' > "$WORK/rootfs/etc/machine-id"
_mid=""
if mkvol "$WORK/rootfs" "$VOLM" && ro "$VOLM"; then
	_mid=$(etc machine-id)
fi
mnt_done
if [ -n "$_mid" ] && [ "$_mid" != "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" ] &&
    [ "${#_mid}" -eq 32 ] && [ -z "$(printf '%s' "$_mid" | tr -d '0-9a-f')" ]; then
	pass "the volume gets a machine-id of its own, not the rootfs's"
else
	echo "    rootfs said aaaa..., volume says '$_mid'"
	fail "the volume carries the rootfs's machine-id, or none"
fi
VOLM2="$WORK/vol-mid2.img"
if mkvol "$WORK/rootfs" "$VOLM2" && ro "$VOLM2" &&
    [ -n "$_mid" ] && [ "$(etc machine-id)" != "$_mid" ]; then
	pass "two volumes are two machines"
else
	fail "two volumes share one machine-id"
fi
mnt_done
rm -f "$WORK/rootfs/etc/machine-id"

# A rootfs whose etc is a link is refused.  The os-release prerequisite
# cannot catch it: it follows the same link, to the host's own file
# when etc points at /etc.
mkdir -p "$WORK/linketc/real"
printf 'NAME="Fake"\nID=fake\n' > "$WORK/linketc/real/os-release"
ln -s real "$WORK/linketc/etc"
VOL7="$WORK/vol-linketc.img"
if mkvol "$WORK/linketc" "$VOL7"; then
	fail "a rootfs whose etc is a link made a volume"
elif refused "etc is not a directory" "$VOL7"; then
	pass "a rootfs whose etc is a link is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/log"
	fail "the etc-is-a-link guard did not fire"
fi

# ── make ───────────────────────────────────────────────────────────

# A volume that exists is made: a guest may be living on it.  A changed
# rootfs or locale remakes nothing.
_before=$(sha256sum "$VOL" | cut -d' ' -f1)
touch "$WORK/rootfs/etc/os-release" "$WORK/rootfs"
if mkvol "$WORK/rootfs" "$VOL" VOLUME_LANG=rb_RB.UTF-8 &&
    [ ! -s "$WORK/log" ] &&
    [ "$(sha256sum "$VOL" | cut -d' ' -f1)" = "$_before" ] && clean "$VOL"; then
	pass "a volume that exists is made: a newer rootfs or a new locale leaves it untouched"
else
	sed 's/^/    /' "$WORK/log"
	fail "make touched an existing volume"
fi

# Removed, it is made again whole, with what is asked now.
rm -f "$VOL"
if mkvol "$WORK/rootfs" "$VOL" VOLUME_LANG=rb_RB.UTF-8 && ro "$VOL" &&
    [ "$(etc locale.conf)" = "LANG=rb_RB.UTF-8" ] &&
    [ "$(stat -c %U "$VOL")" = "$(id -un)" ]; then
	pass "a volume removed is made again, with the new locale, still the user's"
else
	sed 's/^/    /' "$WORK/log"
	fail "the volume was not made again"
fi
mnt_done

# What a make killed halfway leaves: a half-made file and the volume's
# mount point with something mounted on it.  The next make clears both
# and makes the volume.
VOLK="$WORK/vol-kill.img"
mkdir "$VOLK.mnt"
fallocate -l 512M "$VOLK.stale" && mkfs.xfs -q "$VOLK.stale" &&
    sudo -n mount -o loop "$VOLK.stale" "$VOLK.mnt" &&
    sudo -n touch "$VOLK.tmp"
if mountpoint -q "$VOLK.mnt" && mkvol "$WORK/rootfs" "$VOLK" &&
    ro "$VOLK" && [ "$(etc os-release)" = \
    "$(cat "$WORK/rootfs/etc/os-release")" ] && clean "$VOLK"; then
	pass "a mount and a file a killed make left are cleared, and the volume made"
else
	sed 's/^/    /' "$WORK/log"
	fail "make did not clear what a killed make left"
fi
mnt_done
rm -f "$VOLK.stale"

# A link at the name, dangling, is replaced by the volume and never
# followed: nothing is made where it points.
ln -s "$WORK/nowhere" "$WORK/link.img"
if mkvol "$WORK/rootfs" "$WORK/link.img" && [ -f "$WORK/link.img" ] &&
    [ ! -L "$WORK/link.img" ] && [ ! -e "$WORK/nowhere" ]; then
	pass "a link at the volume's name is replaced, not followed"
else
	sed 's/^/    /' "$WORK/log"
	fail "the link at the name was followed"
fi

# ── the refusals ───────────────────────────────────────────────────

mkdir "$WORK/adir.img"
if mkvol "$WORK/rootfs" "$WORK/adir.img"; then
	fail "a directory at the name was filled"
elif grep -q 'is a directory, not a volume' "$WORK/log" &&
    [ -z "$(ls -A "$WORK/adir.img")" ] && clean "$WORK/adir.img"; then
	pass "a directory at the name is refused, nothing made"
else
	sed 's/^/    /' "$WORK/log"
	fail "the directory at the name was refused wrong, or filled"
fi

if mkvol "$WORK/nowhere" "$WORK/v2.img"; then
	fail "a missing rootfs made a volume"
elif refused 'no etc/os-release, not a rootfs' "$WORK/v2.img"; then
	pass "a missing rootfs is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/log"
	fail "the missing rootfs was refused for the wrong reason, or left something"
fi
if mkvol "$WORK/bare" "$WORK/v3.img"; then
	fail "a directory with no os-release made a volume"
elif refused 'no etc/os-release, not a rootfs' "$WORK/v3.img"; then
	pass "a directory that is not a rootfs is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/log"
	fail "the bare directory was refused for the wrong reason, or left something"
fi
if mkvol / "$WORK/v4.img"; then
	fail "the host's root was copied into a volume"
elif refused "the host's root is not a rootfs to copy" "$WORK/v4.img"; then
	pass "the host's root is refused as a rootfs, nothing left behind"
else
	sed 's/^/    /' "$WORK/log"
	fail "the host's root was refused for the wrong reason, or left something"
fi
ln -s / "$WORK/slash"
if mkvol "$WORK/slash" "$WORK/v5.img"; then
	fail "the host's root, by a link, was copied into a volume"
elif refused "the host's root is not a rootfs to copy" "$WORK/v5.img"; then
	pass "the host's root by a link is refused too"
else
	sed 's/^/    /' "$WORK/log"
	fail "the link to the host's root was refused for the wrong reason, or left something"
fi
rm -f "$WORK/slash"
if mkvol "$WORK/rootfs" "$WORK/nodir/v6.img"; then
	fail "a volume was made in a directory that does not exist"
elif refused "$WORK/nodir: not a directory" "$WORK/nodir/v6.img" &&
    [ ! -e "$WORK/nodir" ]; then
	pass "a missing output directory is refused, and not made"
else
	sed 's/^/    /' "$WORK/log"
	fail "the missing output directory was refused for the wrong reason, or made"
fi
if make -s -f "$MK" volume ROOTFS="$WORK/rootfs" VOLUME="$WORK/v7.img" \
    VOLUME_SIZE=8M > "$WORK/log" 2>&1; then
	fail "an 8M volume was made; XFS cannot be that small"
elif refused 'mkfs.xfs refused' "$WORK/v7.img"; then
	pass "a size below XFS's minimum is refused, nothing left behind"
else
	sed 's/^/    /' "$WORK/log"
	ls -A "$WORK" | sed 's/^/    /'
	fail "the small volume was refused for the wrong reason, or left something"
fi

tally_done
