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
# The EFI boot stub loads and runs under real firmware.
#
# We build swmstub.efi (freestanding gcc -> ld i386pep -> PE32+ EFI app,
# no gnu-efi), drop it on a FAT ESP at the removable path
# EFI/BOOT/BOOTX64.EFI, boot it under qemu/OVMF, and read the serial
# console: firmware -> our stub -> its banner.  OVMF mirrors ConOut to
# serial, so no disk, no root, and no kvm are needed -- this is a pure
# firmware+application boot, safe on any box with qemu + edk2.
#
# usage: sh test_stub.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
STUB="$ROOT/build/swmstub/swmstub.efi"
OVMF=/usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS=/usr/share/qemu/edk2-i386-vars.fd
BOOT_SECS="${BOOT_SECS:-30}"
BANNER='swmstub: scrotwmos boot stub'

. "$ROOT/regress/tally.sh"
PLAN=1

[ -f "$STUB" ] || skip "no swmstub.efi (make stub)"
command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu"
[ -f "$OVMF" ] && [ -f "$OVMF_VARS" ] || skip "no edk2 firmware"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/stub.XXXXXX")
cleanup() { rm -rf "$WORK" 2>/dev/null; }
trap cleanup EXIT INT TERM HUP

# Removable-path ESP the firmware auto-boots, served by qemu's own FAT
# emulation -- no image, no loop device, no privilege.
mkdir -p "$WORK/esp/EFI/BOOT"
cp "$STUB" "$WORK/esp/EFI/BOOT/BOOTX64.EFI"
cp "$OVMF_VARS" "$WORK/vars.fd"

# Optional kvm acceleration if this box has it; TCG otherwise (the stub
# is tiny, so plain emulation reaches the banner in seconds).
ACCEL=""
[ -e /dev/kvm ] && ACCEL="-enable-kvm -cpu host"

SER="$WORK/serial.log"
# shellcheck disable=SC2086
timeout "$BOOT_SECS" qemu-system-x86_64 -M q35 -m 256 $ACCEL \
    -drive if=pflash,unit=0,format=raw,readonly=on,file="$OVMF" \
    -drive if=pflash,unit=1,format=raw,file="$WORK/vars.fd" \
    -drive file=fat:rw:"$WORK/esp",format=raw,if=virtio \
    -display none -serial file:"$SER" -no-reboot \
    < /dev/null > "$WORK/qemu.log" 2>&1 || true

if grep -aq "$BANNER" "$SER" 2>/dev/null; then
	pass "swmstub: OVMF loaded and ran the EFI stub"
else
	sed 's/^/    /' "$SER" 2>/dev/null | tail -20
	fail "swmstub: did not reach the stub banner on serial"
fi

tally_done
