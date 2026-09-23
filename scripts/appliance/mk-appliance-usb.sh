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
# mk-appliance-usb.sh -- the multi-world appliance USB image (metal-ready).
#
# A single GPT disk, dd-able to a USB stick and bootable by UEFI:
#   p1  ESP (FAT)  swmstub as BOOTX64.EFI + keys.wrap (a slot per world) + each
#                  world's sealed UKI + each world's sealed copy of the disk key
#   p2  swmdata    LUKS2 FDE under the shared disk key, XFS inside:
#                  images/<world> -- each world's session image, LUKS2 under
#                  keys_data_key(that world's master, <world>)
# Worlds: marco (A), marcob (B), decoy, rescue.  Each has its own master, so
# each opens swmdata but only its own image (a decoy cannot open A's).  A and
# B are separate worlds (XXX one A/B world: one master, the username
# picks the boot slot); rescue is a plain world until its tooling does.
#
# The per-world UKI build (mkkernel) runs as the invoking user (signify keys);
# sealing, the images and assembly run as root.  Run under sudo -E so
# SWM_WPASS* survive.
#
# usage: sudo -E sh scripts/appliance/mk-appliance-usb.sh
#   env: SWM_WPASS1..4  world passwords (marco marcob decoy rescue), never argv
#        OUT     image path   (default: build/appliance-usb-m7.img)
#        ROOTFS  source rootfs image (default: ~/session-work.img)
set -eu
umask 077	# the master/disk-key dumps below stay 0600

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
[ -n "$_home" ] || { echo "mk-appliance-usb: cannot resolve invoking user home" >&2; exit 1; }
OUT=${OUT:-$BUILD/appliance-usb-m7.img}
ROOTFS=${ROOTFS:-$_home/session-work.img}
STUB="$BUILD/swmstub/swmstub.efi"
MKKEYS="$BUILD/regress/mkkeys"

[ "$(id -u)" -eq 0 ] || { echo "mk-appliance-usb: run as root (sudo -E)" >&2; exit 1; }
for t in sfdisk losetup mkfs.vfat cryptsetup; do command -v "$t" >/dev/null 2>&1 || { echo "mk-appliance-usb: need $t" >&2; exit 1; }; done
for f in "$STUB" "$MKKEYS" "$ROOTFS" "$BUILD/regress/keys_data_key_file"; do
	[ -e "$f" ] || { echo "mk-appliance-usb: missing $f" >&2; exit 1; }
done
RUNUSER=${SUDO_USER:-root}
asuser() { if [ "$RUNUSER" != root ]; then sudo -u "$RUNUSER" "$@"; else "$@"; fi; }

# The worlds: user and bar color.  Each password comes from SWM_WPASS<n>
# (n = world order), inherited from the env (never on argv).
WORLDS="marco:#2e8bc0 marcob:#8b2e2e decoy:#8b7d2e rescue:#2e8b57"
_u=1
for _w in $WORLDS; do
	eval "_p=\${SWM_WPASS$_u:-}"
	[ -n "$_p" ] || { echo "mk-appliance-usb: SWM_WPASS$_u (${_w%%:*}) not set" >&2; exit 1; }
	_u=$(( _u + 1 ))
done

STAGE=$(mktemp -d /var/tmp/swm-usb-esp.XXXXXX)
UKIDIR=$(mktemp -d /var/tmp/swm-usb-uki.XXXXXX)
CONFDIR=$(mktemp -d /var/tmp/swm-usb-conf.XXXXXX)
KEYDIR=$(mktemp -d /var/tmp/swm-usb-keys.XXXXXX)	# root 0700: masters, disk key
IMGDIR=$(mktemp -d /var/tmp/swm-usb-img.XXXXXX)
SRCMNT=$(mktemp -d /var/tmp/swm-usb-src.XXXXXX)
MNT=$(mktemp -d /var/tmp/swm-usb-mnt.XXXXXX)
LOOP=""
chmod 0755 "$UKIDIR" "$CONFDIR"		# the user writes the UKIs and reads the confs
[ "$RUNUSER" != root ] && chown "$RUNUSER" "$UKIDIR" "$CONFDIR" 2>/dev/null || true
cleanup() {
	mountpoint -q "$MNT" 2>/dev/null && umount "$MNT" 2>/dev/null || true
	mountpoint -q "$SRCMNT" 2>/dev/null && umount "$SRCMNT" 2>/dev/null || true
	[ -n "$LOOP" ] && losetup -d "$LOOP" 2>/dev/null || true
	command -v shred >/dev/null 2>&1 && shred -u "$KEYDIR"/* 2>/dev/null || true
	rm -rf "$STAGE" "$UKIDIR" "$CONFDIR" "$KEYDIR" "$IMGDIR"
	rmdir "$MNT" "$SRCMNT" 2>/dev/null || true
}
trap cleanup EXIT INT TERM HUP

mkdir -p "$STAGE/EFI/BOOT"
install -m 0644 "$STUB" "$STAGE/EFI/BOOT/BOOTX64.EFI"

# ---- per-world sealed UKIs (mkkernel as the user) ------------------------
# Each world's container session is named after the world: its image is
# /swmdata/images/<world> and its key keys_data_key(master, <world>).
_pairs=""
for _w in $WORLDS; do
	_user=${_w%%:*}; _color=${_w#*:}
	cat > "$CONFDIR/$_user.conf" <<CONF
modkey			= Mod4
session_default		= host
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
bar_color		= $_color
bar_format		= $_user (encrypted)   %a %b %e  %H:%M %Z
program[term]		= foot
bind[term]		= MOD+Shift+Return
program[edit]		= gvim
bind[edit]		= MOD+Shift+g
bind[poweroff]		= XF86PowerOff
# TEST STICK: accept input devices that appear after boot while the metal
# keyboard/touchpad bring-up is debugged.  The code default is off.
allow_hotplug		= 1
session_isolation[$_user]	= container
session_image[$_user]	= /swmdata/images/$_user
session_daemon[$_user]	= /opt/scrotwmd/scrotwmd
session_net[$_user]	= host
session_gpu[$_user]	= 0
session_env[$_user]	= HOME=/home/work
session_env[$_user]	= USER=work
session_env[$_user]	= TERM=foot
session_pids_max[$_user]	= 512
session_mem_max[$_user]	= 4G
session_uid[$_user]	= 500001
session_color[$_user]	= $_color
workspace_session[1]	= $_user
workspace_session[2]	= $_user
CONF
	# swmdata by its LUKS2 label (metal has no fixed /dev/vdN); the monitor
	# opens it with the handed-off disk key.
	printf 'LABEL=swmdata /swmdata xfs rw,noexec,crypt\n' > "$CONFDIR/$_user.fstab"
	[ "$RUNUSER" != root ] && chown "$RUNUSER" "$CONFDIR/$_user.conf" "$CONFDIR/$_user.fstab" 2>/dev/null || true
	echo "mk-appliance-usb: building UKI for world '$_user' (bar $_color)"
	asuser env DOM0_CONF="$CONFDIR/$_user.conf" DOM0_FSTAB="$CONFDIR/$_user.fstab" \
	    DOM0_HOSTNAME="$_user" sh "$REPO/scripts/mkkernel.sh" -f host >/dev/null
	_uki=$(ls "$BUILD"/kernel/Image-host-* 2>/dev/null | grep -v '\.sig$' | head -1)
	[ -n "$_uki" ] || { echo "mk-appliance-usb: no UKI for '$_user'" >&2; exit 1; }
	cp "$_uki" "$UKIDIR/$_user.pe"
	_pairs="$_pairs $_user $UKIDIR/$_user.pe"
done

# ---- seal every world into one keys.wrap + the ESP blobs -----------------
# One disk key for the install, sealed into every world; each world's
# master dumped (TEST/PROVISIONING only, root 0700 dir, shredded on exit) so
# its session image can be keyed from it.
_env="SWM_DISK_OUT=$KEYDIR/disk.key"
_n=1
for _w in $WORLDS; do
	_env="$_env SWM_MASTER_OUT$_n=$KEYDIR/${_w%%:*}.master"
	_n=$(( _n + 1 ))
done
# shellcheck disable=SC2086
env $_env "$MKKEYS" -m "$STAGE/keys.wrap" "$STAGE" $_pairs

# ---- each world's encrypted session image --------------------------------
mount -o ro "$ROOTFS" "$SRCMNT"
mkdir -p "$IMGDIR/images"
chmod 0755 "$IMGDIR"
for _w in $WORLDS; do
	_user=${_w%%:*}
	sh "$REPO/scripts/appliance/mk-session-image-luks.sh" \
	    "$KEYDIR/$_user.master" "$_user" "$SRCMNT" "$IMGDIR/images/$_user"
	shred -u "$KEYDIR/$_user.master" 2>/dev/null || rm -f "$KEYDIR/$_user.master"
done
umount "$SRCMNT"

# ---- size + assemble the GPT image --------------------------------------
ESP_MB=$(( $(du -sm "$STAGE" | cut -f1) * 12 / 10 + 32 ))
SWM_MB=$(( $(du -sm "$IMGDIR" | cut -f1) + 512 + 16 ))	# + LUKS2 header
IMG_MB=$(( ESP_MB + SWM_MB + 8 ))
echo "mk-appliance-usb: ESP ${ESP_MB} + swmdata ${SWM_MB} = ${IMG_MB} MiB"
rm -f "$OUT"
truncate -s "${IMG_MB}M" "$OUT"
sfdisk --quiet "$OUT" <<PART
label: gpt
start=1MiB, size=${ESP_MB}MiB, type=uefi, name="EFI System"
size=${SWM_MB}MiB, type=linux, name="swmdata"
PART
LOOP=$(losetup -f --show -P "$OUT")
_n=0; while [ ! -e "${LOOP}p2" ] && [ "$_n" -lt 50 ]; do sleep 0.1; _n=$(( _n + 1 )); done
[ -e "${LOOP}p2" ] || { echo "mk-appliance-usb: partitions did not appear" >&2; exit 1; }
mkfs.vfat -F 32 -n SWMESP "${LOOP}p1" >/dev/null
mount "${LOOP}p1" "$MNT"; cp -a "$STAGE"/. "$MNT"/; sync; umount "$MNT"
# swmdata straight onto p2: LUKS2 under the disk key, the images copied in.
MK_SWMDATA_KEY="$KEYDIR/disk.key" MK_SWMDATA_POPULATE="$IMGDIR" \
    MK_SWMDATA_REBUILD=1 sh "$REPO/scripts/appliance/mk-swmdata.sh" \
    swmdata "${LOOP}p2"
shred -u "$KEYDIR/disk.key" 2>/dev/null || rm -f "$KEYDIR/disk.key"
# Layer 1 is real: the raw data area of p2 is ciphertext, not XFS.
_magic=$(dd if="${LOOP}p2" bs=512 skip=32768 count=1 2>/dev/null | head -c 4)
[ "$_magic" != XFSB ] || { echo "mk-appliance-usb: swmdata is PLAINTEXT" >&2; exit 1; }
sync
losetup -d "$LOOP"; LOOP=""
[ "$RUNUSER" != root ] && chown "$RUNUSER" "$OUT" 2>/dev/null || true

echo "mk-appliance-usb: done -> $OUT ($(du -h "$OUT" | cut -f1))"
echo "  ESP: swmstub + keys.wrap + sealed UKIs + disk-key blobs for: $WORLDS"
echo "  qemu-test it as ONE disk (verify-appliance-usb.sh), then dd to the USB"
echo "  (verify the device first)."
