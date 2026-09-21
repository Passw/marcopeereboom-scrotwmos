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
# mk-usb.sh -- build a metal-bootable installer USB image (a FILE).
#
# The output is a raw GPT disk image you dd to a USB stick.  This script only
# ever writes the image FILE; it never touches a block device.  Burning is a
# separate, deliberate step (dd if=<img> of=/dev/sdX).
#
# Layout (GPT):
#   p1  ESP (FAT32)  GRUB-EFI removable (\EFI\BOOT\BOOTX64.EFI) + the installer
#                    kernel + initramfs + grub.cfg.  GRUB boots the installer
#                    with `swmplan=/plan.conf` on the cmdline -- metal has no
#                    qemu fw_cfg, so the plan rides the initramfs (baked by
#                    mk-installer at /plan.conf).
#   p2  XFS (LABEL=swm-work)  the container source volume (= work.img).  The
#                    installer copies it onto the target during install; the
#                    whole USB is removable, so the installer's disk selection
#                    skips it and installs to the machine's real disk.
#
# usage: sudo sh scripts/appliance/mk-usb.sh
#   env: OUT      image to write     (default ~/scrotwmos-installer-usb.img)
#        KERNEL   installer kernel   (default ~/installer.vmlinuz)
#        INITRD   installer initramfs(default ~/installer.initramfs.gz)
#        WORKVOL  container volume   (default ~/work.img)
#        ESP_MIB  ESP size in MiB    (default 900)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
OUT=${OUT:-$_home/scrotwmos-installer-usb.img}
KERNEL=${KERNEL:-$_home/installer.vmlinuz}
INITRD=${INITRD:-$_home/installer.initramfs.gz}
WORKVOL=${WORKVOL:-$_home/work.img}
ESP_MIB=${ESP_MIB:-900}

[ "$(id -u)" -eq 0 ] || { echo "mk-usb: run as root" >&2; exit 1; }
for f in "$KERNEL" "$INITRD" "$WORKVOL"; do
	[ -f "$f" ] || { echo "mk-usb: missing $f" >&2; exit 1; }
done
command -v grub-install >/dev/null || { echo "mk-usb: need grub-install" >&2; exit 1; }
[ -d /usr/lib/grub/x86_64-efi ] || { echo "mk-usb: need grub x86_64-efi modules" >&2; exit 1; }

# Size the image: ESP + the container volume + 512 MiB slack.
volbytes=$(stat -c %s "$WORKVOL")
volmib=$(( (volbytes + 1048575) / 1048576 ))
imgmib=$(( ESP_MIB + volmib + 512 ))
echo "mk-usb: image $OUT = ${imgmib} MiB (ESP ${ESP_MIB} + volume ${volmib} + slack)"

LOOP=""; ESP=$(mktemp -d)
cleanup() {
	mountpoint -q "$ESP" 2>/dev/null && umount "$ESP" 2>/dev/null || true
	[ -n "$LOOP" ] && losetup -d "$LOOP" 2>/dev/null || true
	rmdir "$ESP" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

rm -f "$OUT"
fallocate -l "${imgmib}MiB" "$OUT"

# GPT: an ESP and one Linux partition holding the container source.
sfdisk "$OUT" >/dev/null <<EOF
label: gpt
size=${ESP_MIB}MiB, type=uefi, name="EFI System"
type=linux, name="swm-work-src"
EOF

LOOP=$(losetup -f -P --show "$OUT")
P1="${LOOP}p1"; P2="${LOOP}p2"
# -P re-reads the table, but udev materialises the pNN nodes asynchronously;
# settle/poll before touching them or mkfs/dd races an absent node.
udevadm settle 2>/dev/null || true
i=0; while [ $i -lt 50 ]; do [ -b "$P1" ] && [ -b "$P2" ] && break; sleep 0.2; i=$((i+1)); done
[ -b "$P1" ] && [ -b "$P2" ] || { echo "mk-usb: partitions did not appear" >&2; exit 1; }

echo "mk-usb: ESP -> vfat; container source -> $P2 (raw copy of $WORKVOL)"
mkfs.vfat -F 32 -n SWMBOOT "$P1" >/dev/null
# The container volume is already an XFS labelled swm-work; copy it whole.
dd if="$WORKVOL" of="$P2" bs=4M conv=fsync status=none

mount "$P1" "$ESP"
echo "mk-usb: installing GRUB (removable EFI) + kernel + initramfs to the ESP"
grub-install --target=x86_64-efi --removable --no-nvram \
    --efi-directory="$ESP" --boot-directory="$ESP/boot" >/dev/null
cp "$KERNEL" "$ESP/vmlinuz"
cp "$INITRD" "$ESP/initramfs.gz"
install -d "$ESP/boot/grub"
cat > "$ESP/boot/grub/grub.cfg" <<'GRUBCFG'
set timeout=3
set default=0
menuentry "scrotwmos appliance installer" {
	linux /vmlinuz console=tty0 console=ttyS0,115200 swmplan=/plan.conf rw
	initrd /initramfs.gz
}
GRUBCFG
sync
umount "$ESP"

losetup -d "$LOOP"; LOOP=""
[ -n "${SUDO_USER:-}" ] && chown "$SUDO_USER" "$OUT" 2>/dev/null || true
echo "mk-usb: done -> $OUT ($(du -h "$OUT" | cut -f1))"
echo "mk-usb: burn with:  dd if=$OUT of=/dev/sdX bs=4M oflag=direct status=progress ; sync"
echo "mk-usb: (verify /dev/sdX is the USB stick FIRST -- lsblk -o NAME,SIZE,TRAN,RM,MODEL)"
