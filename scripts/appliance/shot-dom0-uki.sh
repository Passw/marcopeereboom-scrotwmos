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
# shot-dom0-uki.sh -- boot the REAL appliance dom0 (the musl UKI, via swmstub)
# and screenshot the running compositor.  test_host_boot.sh proves it boots on
# serial; this proves it RENDERS.  qemu_console drives the world credential
# over the serial console (the channel swmstub reads), and its --shot grabs the
# virtio-gpu framebuffer over QMP once swm-wl serves the display.
#
# usage: sh scripts/appliance/shot-dom0-uki.sh [outdir]
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
STUB="$ROOT/build/swmstub/swmstub.efi"
MKKEYS="$ROOT/build/regress/mkkeys"
DRIVER="$ROOT/build/regress/qemu_console"
OUT=${1:-/var/tmp/swmiso/shots/dom0-uki}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
USER_NAME=marco
PASS='correct horse battery staple'
BOOT_SECS=${BOOT_SECS:-180}

make -C "$ROOT/regress" "$(basename "$DRIVER")" "$(basename "$MKKEYS")" \
    BUILDDIR="$ROOT/build" >/dev/null 2>&1 || true
for f in "$STUB" "$MKKEYS" "$DRIVER" "$OVMF" "$OVMF_VARS"; do
	[ -e "$f" ] || { echo "shot-dom0-uki: missing $f" >&2; exit 1; }
done
BLOB=$(ls "$ROOT"/build/kernel/Image-host-* 2>/dev/null | grep -v '\.sig$' | head -1)
[ -n "$BLOB" ] || { echo "shot-dom0-uki: no host UKI (make kernel-host)" >&2; exit 1; }

W=$(mktemp -d /var/tmp/swm-shotuki.XXXXXX)
trap 'rm -rf "$W"' EXIT INT TERM HUP
mkdir -p "$OUT" "$W/esp/EFI/BOOT"
cp "$STUB" "$W/esp/EFI/BOOT/BOOTX64.EFI"
# The world config the stub serves over the image: the package default.
mkdir -p "$W/conf"
printf 'modkey = Mod1\nsession_default = host\nbar_font = Terminus:pixelsize=16\n' \
    > "$W/conf/$USER_NAME.conf"
: > "$W/conf/$USER_NAME.fstab"
printf 'dom0uki\n' > "$W/conf/$USER_NAME.hostname"
SWM_CONFDIR="$W/conf" "$MKKEYS" "$W/esp/keys.wrap" "$USER_NAME" "$PASS" \
    "$BLOB" >/dev/null ||
	{ echo "shot-dom0-uki: mkkeys seal failed" >&2; exit 1; }
cp "$OVMF_VARS" "$W/vars.fd"

KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"
rm -f "$OUT/dom0-uki.ppm"
SWM_TEST_PASS="$PASS" timeout $((BOOT_SECS + 45)) "$DRIVER" \
    --esp "$W/esp" --ovmf "$OVMF" --vars "$W/vars.fd" $KVM \
    --expect "username: " --send "$USER_NAME" \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "Running on Wayland display" --shot "$OUT/dom0-uki.ppm" \
    --timeout "$BOOT_SECS" > "$W/boot.log" 2>&1
rc=$?

if [ -f "$OUT/dom0-uki.ppm" ]; then
	command -v magick >/dev/null 2>&1 &&
	    magick "$OUT/dom0-uki.ppm" "$OUT/dom0-uki.png" 2>/dev/null || true
	echo "shot-dom0-uki: compositor reached (rc=$rc) -> $OUT/dom0-uki.ppm"
	ls -la "$OUT"/dom0-uki.* 2>/dev/null
else
	echo "shot-dom0-uki: no screenshot (rc=$rc); serial tail:" >&2
	tail -20 "$W/boot.log" >&2
	exit 1
fi
