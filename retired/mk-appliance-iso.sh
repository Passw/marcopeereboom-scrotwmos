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
# mk-appliance-iso.sh -- build a bootable appliance USB image (GPT + one ESP).
#
# Raw GPT disk, one EFI System Partition holding the boot payload; dd it to a
# USB stick and a UEFI box boots it.  (Not ISO-9660: no xorriso/mtools here,
# and a GPT+ESP raw image is the more reliable USB-boot artifact anyway --
# needs only sfdisk + losetup + mkfs.vfat.)
#
# Two shapes, chosen by whether world credentials are in the ENV:
#
#   FDE (SWM_WORLDS set):  swmstub as BOOTX64.EFI + one keys.wrap with a slot
#     per world + each world's OWN sealed UKI blob.  Every world gets its own
#     master AND its own UKI, built with a distinct hostname (= the username)
#     and bar color, so a test can tell the worlds apart.  Boot ->
#     swmstub prompts username+password; the username selects the world.
#
#   passwordless (SWM_WORLDS empty):  the UKI itself as BOOTX64.EFI; UEFI boots
#     the EFISTUB PE with no stub and no unlock.
#
# The per-world UKI build (make kernel-host) and the sealing (mkkeys) run as the
# invoking user (signify keys + build cache live in the user's home); only the
# FAT image assembly needs root.  So run it under sudo:
#
# usage: sudo -E sh scripts/appliance/mk-appliance-iso.sh
#   env: SWM_WORLDS   space-separated world usernames (empty => passwordless)
#        SWM_WPASS<n>  password for world <n> (1-based, aligned to SWM_WORLDS),
#                      1+ chars (INSTALL_PASSPHRASE_MIN; under 12 is said)
#        OUT          output image        (default: build/appliance-usb.img)
#        SWMSTUB      the EFI stub         (default: build/swmstub/swmstub.efi)
#        MKKEYS       the sealer           (default: build/regress/mkkeys)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
OUT=${OUT:-$BUILD/appliance-usb.img}
SWMSTUB=${SWMSTUB:-$BUILD/swmstub/swmstub.efi}
MKKEYS=${MKKEYS:-$BUILD/regress/mkkeys}
: "${SWM_WORLDS:=}"

[ "$(id -u)" -eq 0 ] || { echo "mk-appliance-iso: run as root (sudo -E, so SWM_* env survives)" >&2; exit 1; }
for t in sfdisk losetup mkfs.vfat; do
	command -v "$t" >/dev/null 2>&1 || { echo "mk-appliance-iso: need $t" >&2; exit 1; }
done
# The unprivileged half (make kernel-host, mkkeys) runs as the invoking user.
RUNUSER=${SUDO_USER:-root}
asuser() { if [ "$RUNUSER" != root ]; then sudo -u "$RUNUSER" "$@"; else "$@"; fi; }

# A distinct, high-contrast bar background per world index (the visible marker).
world_color() {
	case "$1" in
	1) echo '#2e8bc0' ;;   2) echo '#8b2e2e' ;;
	3) echo '#2e8b57' ;;   4) echo '#8b7d2e' ;;
	5) echo '#6a3d9a' ;;   *) echo '#555555' ;;
	esac
}

set -- $SWM_WORLDS
NW=$#
STAGE=$(mktemp -d /var/tmp/swm-esp-stage.XXXXXX)
UKIDIR=$(mktemp -d /var/tmp/swm-world-uki.XXXXXX)
CONFDIR=$(mktemp -d /var/tmp/swm-world-conf.XXXXXX)
MNT=$(mktemp -d /var/tmp/swm-appliance-mnt.XXXXXX)
LOOP=""
[ "$RUNUSER" != root ] && chown "$RUNUSER" "$STAGE" "$UKIDIR" "$CONFDIR" 2>/dev/null || true
cleanup() {
	mountpoint -q "$MNT" 2>/dev/null && umount "$MNT" 2>/dev/null || true
	[ -n "$LOOP" ] && losetup -d "$LOOP" 2>/dev/null || true
	rm -rf "$STAGE" "$UKIDIR" "$CONFDIR"
	rmdir "$MNT" 2>/dev/null || true
}
trap cleanup EXIT INT TERM HUP

# ---- stage the ESP contents (as the user) --------------------------------
mkdir -p "$STAGE/EFI/BOOT"
if [ "$NW" -eq 0 ]; then
	echo "mk-appliance-iso: passwordless -- building one UKI"
	asuser make -C "$REPO" BUILDDIR="$BUILD" kernel-host >/dev/null
	_uki=$(ls "$BUILD"/kernel/Image-host-* 2>/dev/null | grep -v '\.sig$' | head -1)
	[ -n "$_uki" ] || { echo "mk-appliance-iso: make kernel-host produced no UKI" >&2; exit 1; }
	install -m 0644 "$_uki" "$STAGE/EFI/BOOT/BOOTX64.EFI"
else
	[ -x "$SWMSTUB" ] || { echo "mk-appliance-iso: no swmstub at $SWMSTUB (make stub)" >&2; exit 1; }
	[ -x "$MKKEYS" ]  || { echo "mk-appliance-iso: no mkkeys at $MKKEYS (make -C regress mkkeys)" >&2; exit 1; }
	install -m 0644 "$SWMSTUB" "$STAGE/EFI/BOOT/BOOTX64.EFI"
	# One UKI; per world a config (dom0.conf with its bar color/name, no
	# disks, its hostname) that mkkeys seals beside it (SWM_CONFDIR) and the
	# stub serves over the image's defaults.
	echo "mk-appliance-iso: building the UKI"
	asuser make -C "$REPO" BUILDDIR="$BUILD" kernel-host >/dev/null
	_wuki=$(ls "$BUILD"/kernel/Image-host-* 2>/dev/null | grep -v '\.sig$' | head -1)
	[ -n "$_wuki" ] || { echo "mk-appliance-iso: no UKI" >&2; exit 1; }
	cp "$_wuki" "$UKIDIR/dom0.pe"
	_pairs=""
	_wi=0
	for _u in $SWM_WORLDS; do
		_wi=$(( _wi + 1 ))
		eval "_p=\${SWM_WPASS$_wi:-}"
		[ -n "$_p" ] || { echo "mk-appliance-iso: SWM_WPASS$_wi (world '$_u') not set" >&2; exit 1; }
		_color=$(world_color "$_wi")
		cat > "$CONFDIR/$_u.conf" <<CONF
# scrotwmos dom0 -- world '$_u' (generated by mk-appliance-iso).
modkey			= Mod4
session_default		= host
bar_enabled		= 1
bar_font		= Terminus:style=Bold:pixelsize=20
bar_color		= $_color
bar_format		= $_u:+E:+I   %a %b %e  %H:%M %Z
CONF
		: > "$CONFDIR/$_u.fstab"
		printf '%s\n' "$_u" > "$CONFDIR/$_u.hostname"
		[ "$RUNUSER" != root ] && chown "$RUNUSER" "$CONFDIR/$_u.conf" \
		    "$CONFDIR/$_u.fstab" "$CONFDIR/$_u.hostname" 2>/dev/null || true
		echo "mk-appliance-iso: world config for '$_u' (host=$_u, bar $_color)"
		_pairs="$_pairs $_u $UKIDIR/dom0.pe"
	done
	# One keys.wrap (a slot per world) + each world's sealed blob, into STAGE.
	# The passwords are inherited, never on argv (ps shows it): sudo
	# keeps only the ones named.
	_keep=SWM_CONFDIR; _i=0
	export SWM_CONFDIR="$CONFDIR"
	for _u in $SWM_WORLDS; do
		_i=$((_i + 1))
		_keep="$_keep,SWM_WPASS$_i"
	done
	# shellcheck disable=SC2086
	if [ "$RUNUSER" != root ]; then
		sudo -u "$RUNUSER" --preserve-env="$_keep" \
		    "$MKKEYS" -m "$STAGE/keys.wrap" "$STAGE" $_pairs
	else
		"$MKKEYS" -m "$STAGE/keys.wrap" "$STAGE" $_pairs
	fi
fi

# ---- size + assemble the GPT/ESP image (root) ----------------------------
_stage_kb=$(du -sk "$STAGE" | cut -f1)
ESP_MB=$(( (_stage_kb / 1024) * 12 / 10 + 48 ))   # 1.2x + 48 MiB FAT/slack
IMG_MB=$(( ESP_MB + 2 ))
echo "mk-appliance-iso: $([ "$NW" -eq 0 ] && echo passwordless || echo "FDE, $NW world(s): $SWM_WORLDS"); ESP ${ESP_MB} MiB, image ${IMG_MB} MiB"
rm -f "$OUT"
truncate -s "${IMG_MB}M" "$OUT"
sfdisk --quiet "$OUT" <<'PART'
label: gpt
start=1MiB, type=uefi, name="EFI System"
PART
LOOP=$(losetup -f --show -P "$OUT")
_part="${LOOP}p1"
_n=0; while [ ! -e "$_part" ] && [ "$_n" -lt 50 ]; do sleep 0.1; _n=$(( _n + 1 )); done
[ -e "$_part" ] || { echo "mk-appliance-iso: $_part never appeared" >&2; exit 1; }
mkfs.vfat -F 32 -n SWMESP "$_part" >/dev/null
mount "$_part" "$MNT"
cp -a "$STAGE"/. "$MNT"/
sync
umount "$MNT"
losetup -d "$LOOP"; LOOP=""
[ "$RUNUSER" != root ] && chown "$RUNUSER" "$OUT" 2>/dev/null || true

echo "mk-appliance-iso: done -> $OUT ($(du -h "$OUT" | cut -f1))"
[ "$NW" -gt 0 ] && echo "  ESP: swmstub + keys.wrap + $(ls "$STAGE" | grep -vE 'EFI|keys.wrap' | wc -l) sealed world blob(s)"
echo "  boot-test: qemu OVMF, or dd to a USB stick (confirm the device first)."
