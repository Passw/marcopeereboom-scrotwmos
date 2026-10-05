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
# mk-install-media.sh -- the install media: an MBR disk image with one ESP.
# Its \EFI\BOOT\BOOTX64.EFI is swminstall, the media's loader: it paints the
# green screen, then verifies and starts \installer.signed -- the installer
# kernel (the host kernel with the live installer compiled in as its
# initramfs, make kernel-installer), signed with the installer key.  No GRUB:
# it boots on metal from the stick.
#
# The live installer: a glibc Void userland with only what swmtool forks
# (sfdisk, blockdev, blkdiscard, udevadm, mkfs.vfat, mkfs.xfs, cryptsetup,
# xbps), what brings the system up (udev, an address by DHCP, a shell), and
# what to look into it with from that shell (vim, binutils, less, ps, lspci,
# strace; scp to take the logs off the machine),
# swmtool built with the release key (the TEST key, unless RELEASE_KEY
# names the key directory: then the media does not say TEST on its
# screen), the release directory (make release) with byol's tree, and
# media-init as /init.
#
# This writes the image FILE only; it never touches a block device.  The
# stick is burned by a separate, deliberate dd.
#
# usage: sudo -E sh scripts/appliance/mk-install-media.sh
#   env: OUT      the image   (default build/install-media.img)
#        RELEASE  the release directory (default build/release)
#        MIRROR   the Void mirror the live system comes from
#                 (default https://repo-fastly.voidlinux.org/current)
#        RELEASE_KEY    test (the default), or the key directory
#                       (lib/libkeys/release.mk) the release was made with
#        INSTALLER_SEC  with a key directory: the secret half of its
#                       installer.pub, which signs the installer kernel

set -eu
umask 022
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
OUT="${OUT:-$BUILD/install-media.img}"
RELEASE="${RELEASE:-$BUILD/release}"
MIRROR="${MIRROR:-https://repo-fastly.voidlinux.org/current}"
MEDIA="$BUILD/media"
LIVE="$MEDIA/live"
CACHE=/var/cache/xbps
# The keys everything here is built with, and signed with: the TEST keys
# (mkkeys -i, the test signer), or the key directory's (swmtool release
# sign, INSTALLER_SEC).  The media names it (key=, the directory's own
# name), and media-init says TEST for the TEST keys.
RELEASE_KEY="${RELEASE_KEY:-test}"
INSTALLER_SEC="${INSTALLER_SEC:-}"

die() { echo "mk-install-media: $*" >&2; exit 1; }
[ "$(id -u)" -eq 0 ] || die "run as root (sudo -E)"
USR="${SUDO_USER:-}"
[ -n "$USR" ] && [ "$USR" != root ] || die "run through sudo, as the user"
# As the user, with the test signer's forging switches cleared: a stray
# export must not reach the media, whatever sudoers keeps.
asuser() { sudo -H -u "$USR" env -u LD_PRELOAD -u SWM_IMAGE_ARCH \
    -u SWM_IMAGE_HANDOFF -u MKKEYS_OTHERKEY "$@"; }
for _f in swmstub.efi dom0.signed keymap scrotwmd \
    byol/scripts/kernel-verify.sh; do
	[ -s "$RELEASE/$_f" ] ||
	    die "no $RELEASE/$_f (make RELEASE_KEY=$RELEASE_KEY release)"
done
if [ "$RELEASE_KEY" = test ]; then
	MEDIA_KEY=test
else
	[ -s "$RELEASE_KEY/installer.pub" ] && [ -s "$INSTALLER_SEC" ] ||
	    die "RELEASE_KEY=$RELEASE_KEY: its installer.pub, and INSTALLER_SEC"
	MEDIA_KEY=$(basename "$RELEASE_KEY")
	# key=test is the TEST media's alone (media-init's proof hook).
	[ "$MEDIA_KEY" != test ] ||
	    die "RELEASE_KEY=$RELEASE_KEY: a key directory named test"
fi

LOOP= MNT= SIGNED=
cleanup() {
	[ -z "$SIGNED" ] || rm -rf "$SIGNED"
	if [ -n "$MNT" ]; then
		umount "$MNT" 2>/dev/null || true
		rmdir "$MNT" || true
	fi
	[ -z "$LOOP" ] || losetup -d "$LOOP" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

echo "mk-install-media: swminstall, with the $MEDIA_KEY keys"
asuser make -C "$REPO" BUILDDIR="$BUILD" RELEASE_KEY="$RELEASE_KEY" stub \
    >/dev/null
if [ "$RELEASE_KEY" = test ]; then
	asuser make -C "$REPO/regress" BUILDDIR="$BUILD" \
	    "$BUILD/regress/mkkeys" >/dev/null
fi

echo "mk-install-media: swmtool, with the $MEDIA_KEY release key"
asuser make -C "$REPO/installer" BUILDDIR="$BUILD" \
    RELEASE_KEY="$RELEASE_KEY" \
    PROG="$MEDIA/swmtool" >/dev/null

echo "mk-install-media: the live system, from $MIRROR"
rm -rf "$LIVE"
install -d "$LIVE/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$LIVE/var/db/xbps/keys/"
XBPS_ARCH=x86_64 xbps-install -S -y -r "$LIVE" -R "$MIRROR" -c "$CACHE" \
    base-files glibc libxcrypt bash coreutils sed grep util-linux kbd \
    ncurses dosfstools xfsprogs cryptsetup xbps eudev iproute2 dhcpcd \
    ca-certificates tzdata \
    vim binutils openssh less file procps-ng pciutils usbutils iputils \
    psmisc lsof strace >/dev/null
XBPS_ARCH=x86_64 xbps-reconfigure -r "$LIVE" -a > "$MEDIA/reconfigure.log" 2>&1 ||
    die "xbps-reconfigure failed ($MEDIA/reconfigure.log)"
# What swmtool and media-init run, and the mirror's TLS roots: all there, or
# the media fails on metal only, after the erase.
for _t in sh setsid chvt stty sed tee dmesg udevd udevadm ip dhcpcd sfdisk \
    blockdev blkdiscard mkfs.vfat mkfs.xfs cryptsetup xbps-install \
    xbps-reconfigure chroot vim scp ssh strings readelf less lspci; do
	[ -x "$LIVE/usr/bin/$_t" ] || [ -x "$LIVE/usr/sbin/$_t" ] ||
	    die "the live system has no $_t"
done
[ -s "$LIVE/etc/ssl/certs/ca-certificates.crt" ] ||
    die "the live system has no CA bundle (the mirror is https)"

echo "mk-install-media: swmtool, the release, media-init"
install -D -m 0755 "$MEDIA/swmtool" "$LIVE/opt/scrotwmos/bin/swmtool"
install -d "$LIVE/opt/scrotwmos/release"
install -m 0644 "$RELEASE/swmstub.efi" "$RELEASE/dom0.signed" \
    "$RELEASE/keymap" "$LIVE/opt/scrotwmos/release/"
install -m 0755 "$RELEASE/scrotwmd" "$LIVE/opt/scrotwmos/release/"
# byol's tree, as swmtool fill byol copies it.
cp -R "$RELEASE/byol" "$LIVE/opt/scrotwmos/release/byol"
install -m 0755 "$REPO/scripts/appliance/media-init" "$LIVE/init"
# poweroff, halt and reboot: the media has no init system to ask.
install -m 0755 "$REPO/scripts/appliance/media-power" \
    "$LIVE/opt/scrotwmos/bin/poweroff"
ln -sf poweroff "$LIVE/opt/scrotwmos/bin/halt"
ln -sf poweroff "$LIVE/opt/scrotwmos/bin/reboot"
install -d "$LIVE/var/cache/xbps" "$LIVE/mnt" "$LIVE/efi"
# Rescue from the stick: the agent where a rescue root keeps it, for the
# fill jail (swmtool session and world), which binds this /opt.
install -d "$LIVE/opt/scrotwmd"
ln -sf ../scrotwmos/release/scrotwmd "$LIVE/opt/scrotwmd/scrotwmd"
: > "$LIVE/etc/resolv.conf"
# What the media is, and its key: by it swmtool plan knows it runs on the
# media, and media-init says TEST on its screen for the TEST keys, and
# NOT A RELEASE for a key directory marked not-a-release (the nightly's).
{
	printf 'key=%s\n' "$MEDIA_KEY"
	[ "$RELEASE_KEY" = test ] || [ ! -e "$RELEASE_KEY/not-a-release" ] ||
	    printf 'release=no\n'
} > "$LIVE/etc/scrotwmos-media"
# The build user's tree: make kernel-installer, as the user, maps it to
# uid 0.
chown -R "$USR" "$LIVE"

echo "mk-install-media: the installer kernel (make kernel-installer)"
asuser make -C "$REPO" BUILDDIR="$BUILD" INSTALLER_ROOT="$LIVE" \
    kernel-installer >/dev/null
# The index is newest first.
_pe=$(awk '$1 == "installer" { print $4; exit }' "$BUILD/kernel/index")
[ -n "$_pe" ] && [ -f "$BUILD/kernel/$_pe" ] || die "no installer kernel"
_pe="$BUILD/kernel/$_pe"
# Signed with the installer key swminstall pins.
SIGNED=$(mktemp -d /var/tmp/swm-media-signed.XXXXXX)
chown "$USR" "$SIGNED"
# Its header as the release's (make release): release/VERSION (a.b.c;
# mkkeys refuses anything else) and the commit's date, read as the
# user (git refuses root in a user's tree).
_ver=$(cat "$REPO/release/VERSION")
_date=$(asuser git -C "$REPO" log -1 --format=%ct) || die "no commit date"
if [ "$RELEASE_KEY" = test ]; then
	asuser SWM_IMAGE_VERSION="$_ver" SWM_IMAGE_DATE="$_date" \
	    "$BUILD/regress/mkkeys" -i "$SIGNED" "$_pe" ||
	    die "mkkeys -i failed"
else
	asuser "$MEDIA/swmtool" release sign -i -s "$INSTALLER_SEC" \
	    -p "$RELEASE_KEY/installer.pub" -v "$_ver" -d "$_date" \
	    -o "$SIGNED/installer.signed" "$_pe" ||
	    die "swmtool release sign failed"
fi

# The ESP: the loader, the signed PE and room; at least 256 MiB.
_mib=$(( $(stat -c %s "$SIGNED/installer.signed") / 1048576 + 64 ))
[ "$_mib" -ge 256 ] || _mib=256
echo "mk-install-media: $OUT (ESP $_mib MiB)"
rm -f "$OUT"
truncate -s "$(( _mib + 2 ))M" "$OUT"
# An MBR, not a GPT: the image is written to a stick of any size, and a
# GPT's backup header must be at the disk's end -- here it would be at the
# image's, and the kernel and the firmware call the table broken.  UEFI
# boots an MBR partition of type 0xef as it boots a GPT ESP.
printf 'label: dos\nstart=1MiB, size=%sMiB, type=ef, bootable\n' "$_mib" |
    sfdisk --quiet "$OUT"
LOOP=$(losetup -f --show -P "$OUT")
_n=0
while [ ! -b "${LOOP}p1" ] && [ "$_n" -lt 50 ]; do
	sleep 0.1
	_n=$(( _n + 1 ))
done
mkfs.vfat -F 32 -n SWMINSTALL "${LOOP}p1" >/dev/null
MNT=$(mktemp -d /var/tmp/swm-media.XXXXXX)
mount "${LOOP}p1" "$MNT"
install -d "$MNT/EFI/BOOT"
cp "$BUILD/swmstub/swminstall.efi" "$MNT/EFI/BOOT/BOOTX64.EFI"
# Read as the user (the directory is the user's): root follows no link of it.
asuser cat "$SIGNED/installer.signed" > "$MNT/installer.signed"
sync
umount "$MNT"
rmdir "$MNT"
MNT=
losetup -d "$LOOP"
LOOP=
chown "$USR" "$OUT"
# Its digest beside it, by its own name: sha256sum -c in its directory
# checks a copy fetched elsewhere.
(cd "$(dirname "$OUT")" && sha256sum "$(basename "$OUT")") > "$OUT.sha256" ||
    die "sha256sum failed"
chown "$USR" "$OUT.sha256"
echo "mk-install-media: done -> $OUT ($(du -h "$_pe" | cut -f1) installer kernel)"
