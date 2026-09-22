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
# mk-appliance-usb.sh -- the multi-partition appliance USB image (metal-ready).
#
# A single GPT disk, dd-able to a USB stick and bootable by UEFI:
#   p1  ESP (FAT)   swmstub as BOOTX64.EFI + keys.wrap (a slot per world) + the
#                   per-world sealed UKIs
#   p2  swm-work    the shared container rootfs (the app suite)
#   p3  swmdata-ab  world A + B's shared data
#   p4  swmd-rescue rescue's own data
# The per-world UKIs mount their disks by LABEL (metal has no fixed /dev/vdN;
# swm-wl reads the XFS superblock label -- no udev).  A/B share swmdata-ab and
# the rootfs; rescue has its own data.
#
# The per-world UKI build (mkkernel) runs as the invoking user (signify keys);
# sealing + image assembly run as root.  Run under sudo -E so SWM_WPASS* survive.
#
# usage: sudo -E sh scripts/appliance/mk-appliance-usb.sh
#   env: SWM_WPASS1/2/3  world passwords (marco / marcob / rescue), never argv
#        OUT     image path   (default: build/appliance-usb-3world.img)
#        ROOTFS  rootfs image (default: ~/session-work.img, label swm-work)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
[ -n "$_home" ] || { echo "mk-appliance-usb: cannot resolve invoking user home" >&2; exit 1; }
OUT=${OUT:-$BUILD/appliance-usb-3world.img}
ROOTFS=${ROOTFS:-$_home/session-work.img}
SWMDATA_AB=${SWMDATA_AB:-$_home/swmdata-ab.img}
SWMDATA_RESCUE=${SWMDATA_RESCUE:-$_home/swmdata-rescue.img}
STUB="$BUILD/swmstub/swmstub.efi"
MKKEYS="$BUILD/regress/mkkeys"

[ "$(id -u)" -eq 0 ] || { echo "mk-appliance-usb: run as root (sudo -E)" >&2; exit 1; }
for t in sfdisk losetup mkfs.vfat; do command -v "$t" >/dev/null 2>&1 || { echo "mk-appliance-usb: need $t" >&2; exit 1; }; done
for f in "$STUB" "$MKKEYS" "$ROOTFS" "$SWMDATA_AB" "$SWMDATA_RESCUE"; do
	[ -e "$f" ] || { echo "mk-appliance-usb: missing $f" >&2; exit 1; }
done
RUNUSER=${SUDO_USER:-root}
asuser() { if [ "$RUNUSER" != root ]; then sudo -u "$RUNUSER" "$@"; else "$@"; fi; }

# The worlds: user, bar color, swmdata label.  A/B share swmdata-ab; each
# password comes from SWM_WPASS<n> (n = world order), inherited from the env
# (never on argv).
set -- marco '#2e8bc0' swmdata-ab \
       marcob '#8b2e2e' swmdata-ab \
       rescue '#2e8b57' swmd-rescue
_i=0; _u=1
while [ "$_u" -le 3 ]; do
	eval "_p=\${SWM_WPASS$_u:-}"
	[ -n "$_p" ] || { echo "mk-appliance-usb: SWM_WPASS$_u not set" >&2; exit 1; }
	_u=$(( _u + 1 ))
done

STAGE=$(mktemp -d /var/tmp/swm-usb-esp.XXXXXX)
UKIDIR=$(mktemp -d /var/tmp/swm-usb-uki.XXXXXX)
CONFDIR=$(mktemp -d /var/tmp/swm-usb-conf.XXXXXX)
MNT=$(mktemp -d /var/tmp/swm-usb-mnt.XXXXXX)
LOOP=""
[ "$RUNUSER" != root ] && chown "$RUNUSER" "$UKIDIR" "$CONFDIR" 2>/dev/null || true
cleanup() {
	mountpoint -q "$MNT" 2>/dev/null && umount "$MNT" 2>/dev/null || true
	[ -n "$LOOP" ] && losetup -d "$LOOP" 2>/dev/null || true
	rm -rf "$STAGE" "$UKIDIR" "$CONFDIR"; rmdir "$MNT" 2>/dev/null || true
}
trap cleanup EXIT INT TERM HUP

mkdir -p "$STAGE/EFI/BOOT"
install -m 0644 "$STUB" "$STAGE/EFI/BOOT/BOOTX64.EFI"

# ---- per-world sealed UKIs (mkkernel as the user) ------------------------
_pairs=""
_wi=0
for _spec in "marco #2e8bc0 swmdata-ab" "marcob #8b2e2e swmdata-ab" "rescue #2e8b57 swmd-rescue"; do
	set -- $_spec
	_user=$1; _color=$2; _swm=$3
	_wi=$(( _wi + 1 ))
	cat > "$CONFDIR/$_user.conf" <<CONF
modkey			= Mod4
session_default		= host
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
bar_color		= $_color
bar_format		= $_user   %a %b %e  %H:%M %Z
program[term]		= foot
bind[term]		= MOD+Shift+Return
program[edit]		= gvim
bind[edit]		= MOD+Shift+g
bind[poweroff]		= XF86PowerOff
session_isolation[work]	= container
session_rootfs[work]	= /srv/session-root
session_daemon[work]	= /opt/scrotwmd/scrotwmd
session_net[work]	= host
session_gpu[work]	= 0
session_mount[work]	= /srv/work /home/work rw
session_env[work]	= HOME=/home/work
session_env[work]	= USER=work
session_env[work]	= TERM=foot
session_pids_max[work]	= 512
session_mem_max[work]	= 4G
session_uid[work]	= 500001
session_color[work]	= $_color
workspace_session[1]	= work
workspace_session[2]	= work
CONF
	# Mount by LABEL, not device: metal has no /dev/vdN.  Rootfs shared
	# (swm-work); the world's own data disk at /srv/work, noexec.
	printf 'LABEL=swm-work /srv/session-root xfs rw\nLABEL=%s /srv/work xfs rw,noexec\n' \
	    "$_swm" > "$CONFDIR/$_user.fstab"
	[ "$RUNUSER" != root ] && chown "$RUNUSER" "$CONFDIR/$_user.conf" "$CONFDIR/$_user.fstab" 2>/dev/null || true
	echo "mk-appliance-usb: building UKI for world '$_user' (bar $_color, data $_swm)"
	asuser env DOM0_CONF="$CONFDIR/$_user.conf" DOM0_FSTAB="$CONFDIR/$_user.fstab" \
	    DOM0_HOSTNAME="$_user" sh "$REPO/scripts/mkkernel.sh" -f host >/dev/null
	_uki=$(ls "$BUILD"/kernel/Image-host-* 2>/dev/null | grep -v '\.sig$' | head -1)
	[ -n "$_uki" ] || { echo "mk-appliance-usb: no UKI for '$_user'" >&2; exit 1; }
	cp "$_uki" "$UKIDIR/$_user.pe"
	_pairs="$_pairs $_user $UKIDIR/$_user.pe"
done

# ---- seal all worlds into one keys.wrap + the ESP blobs (root, SWM_WPASS* in env) ----
# shellcheck disable=SC2086
"$MKKEYS" -m "$STAGE/keys.wrap" "$STAGE" $_pairs

# ---- size + assemble the GPT image --------------------------------------
_mib() { echo $(( ($(stat -c %s "$1") + 1048575) / 1048576 )); }
ESP_MB=$(( $(du -sm "$STAGE" | cut -f1) * 12 / 10 + 32 ))
ROOT_MB=$(_mib "$ROOTFS")
AB_MB=$(_mib "$SWMDATA_AB")
RESCUE_MB=$(_mib "$SWMDATA_RESCUE")
IMG_MB=$(( ESP_MB + ROOT_MB + AB_MB + RESCUE_MB + 8 ))
echo "mk-appliance-usb: ESP ${ESP_MB} + rootfs ${ROOT_MB} + ab ${AB_MB} + rescue ${RESCUE_MB} = ${IMG_MB} MiB"
rm -f "$OUT"
truncate -s "${IMG_MB}M" "$OUT"
sfdisk --quiet "$OUT" <<PART
label: gpt
start=1MiB, size=${ESP_MB}MiB, type=uefi, name="EFI System"
size=${ROOT_MB}MiB, type=linux, name="swm-work"
size=${AB_MB}MiB, type=linux, name="swmdata-ab"
size=${RESCUE_MB}MiB, type=linux, name="swmd-rescue"
PART
LOOP=$(losetup -f --show -P "$OUT")
_n=0; while [ ! -e "${LOOP}p4" ] && [ "$_n" -lt 50 ]; do sleep 0.1; _n=$(( _n + 1 )); done
[ -e "${LOOP}p4" ] || { echo "mk-appliance-usb: partitions did not appear" >&2; exit 1; }
# ESP: FAT + the staged tree.  Data partitions: dd the labelled XFS images in.
mkfs.vfat -F 32 -n SWMESP "${LOOP}p1" >/dev/null
mount "${LOOP}p1" "$MNT"; cp -a "$STAGE"/. "$MNT"/; sync; umount "$MNT"
dd if="$ROOTFS" of="${LOOP}p2" bs=4M conv=fsync status=none
dd if="$SWMDATA_AB" of="${LOOP}p3" bs=4M conv=fsync status=none
dd if="$SWMDATA_RESCUE" of="${LOOP}p4" bs=4M conv=fsync status=none
sync
losetup -d "$LOOP"; LOOP=""
[ "$RUNUSER" != root ] && chown "$RUNUSER" "$OUT" 2>/dev/null || true

echo "mk-appliance-usb: done -> $OUT ($(du -h "$OUT" | cut -f1))"
echo "  ESP: swmstub + keys.wrap + $(ls "$STAGE" | grep -vE 'EFI|keys.wrap' | wc -l) sealed worlds; rootfs+swmdata by label."
echo "  qemu-test it as ONE disk, then dd to the USB (verify the device first)."
