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
# The installed disk actually boots.  swmtool install writes a file
# standing in for a disk, with serial_console set in the answer, and this
# boots that image under qemu/OVMF and reads the serial line: firmware ->
# our removable GRUB -> the Void kernel -> our provisioned userspace,
# hostname and all.  It is the runtime proof the on-disk artifacts the
# integration test checks are not just correct-looking but bootable.
#
# The serial console is a real dom0 feature (serial_console in the
# answer), so nothing is tampered with after the install.  swm-wl itself
# does not composite headless (no VT/DRM to observe here); that is proven
# on real glass, not in this test.
#
# Test box only: root, the Void toolchain, a repo, /dev/kvm and the edk2
# firmware -- each a clean skip when absent.
#
# usage: sh test_boot.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"
BITS="$ROOT/installer/bits.sh"
OVMF=/usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS=/usr/share/qemu/edk2-i386-vars.fd
BOOT_SECS="${BOOT_SECS:-75}"

. "$ROOT/regress/tally.sh"
PLAN=4

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
[ -x "$ROOT/build/bin/swm-wl/swm-wl" ] || skip "no built swm-wl (make)"
[ -f "$ROOT/build/kernel/index" ] || skip "no guest blob (make kernel)"
[ -x "$ROOT/build/vmm/swm-vmm" ] || skip "no swm-vmm (make vmm)"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
[ -e /dev/kvm ] || skip "no /dev/kvm"
command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu"
[ -f "$OVMF" ] && [ -f "$OVMF_VARS" ] || skip "no edk2 firmware"
for t in losetup sfdisk mkfs.vfat mkfs.xfs xbps-install grub-install chroot; do
	command -v "$t" > /dev/null 2>&1 || skip "no $t"
done
sudo -n xbps-install -S -n > /dev/null 2>&1 || skip "no reachable xbps repo"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/boot.XXXXXX")
IMG="$WORK/dom0.img"
TARGET="$WORK/target"
VARS="$WORK/vars.fd"
SERIAL="$WORK/serial.log"
LOOP=""
QPID=""
mkdir -p "$TARGET"

cleanup() {
	[ -n "$QPID" ] && kill "$QPID" 2>/dev/null || true
	sudo -n umount -R "$TARGET" 2>/dev/null || true
	[ -n "$LOOP" ] && sudo -n losetup -d "$LOOP" 2>/dev/null || true
	if grep -q " $WORK" /proc/mounts 2>/dev/null; then
		echo "test_boot: WARNING: mounts remain under $WORK; not rm'ing" >&2
		return
	fi
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT INT TERM HUP

truncate -s 8G "$IMG"
LOOP=$(sudo -n losetup -fP --show "$IMG") || { skip_note "losetup" "$PLAN"; tally_done; }

cat > "$WORK/answer" <<EOF
keyboard = us
disk = $LOOP
hostname = qbootbox
user = marco
password_hash = \$6\$rounds=4096\$abcd\$0123456789
timezone = UTC
serial_console = ttyS0,115200
EOF

# Install (the real destructive path, onto the loop-backed file).
if sudo -n env SWM_TARGET="$TARGET" SWM_BITS="$BITS" SCROTWMOS_SRC="$ROOT" \
    "$SWMTOOL" install "$WORK/answer" > "$WORK/install.log" 2>&1; then
	pass "swmtool install produced the image"
else
	sed 's/^/    /' "$WORK/install.log" | tail -30
	fail "swmtool install failed"
	skip_note "no image to boot" 3
	tally_done
fi
sudo -n losetup -d "$LOOP" 2>/dev/null || true
LOOP=""

# Boot it: OVMF (split pflash; x86_64 shares the i386 vars template),
# virtio disk, virtio-gpu, headless, serial to a file.  The dom0 does not
# power off on its own, so qemu runs until the timeout; we read what the
# boot wrote in that window.
cp "$OVMF_VARS" "$VARS"
timeout "$BOOT_SECS" qemu-system-x86_64 -M q35 -cpu host -m 2048 \
    -enable-kvm \
    -drive if=pflash,unit=0,format=raw,readonly=on,file="$OVMF" \
    -drive if=pflash,unit=1,format=raw,file="$VARS" \
    -drive file="$IMG",format=raw,if=virtio \
    -device virtio-gpu -display none \
    -serial file:"$SERIAL" -no-reboot < /dev/null > "$WORK/qemu.log" 2>&1 &
QPID=$!
wait "$QPID" 2>/dev/null || true
QPID=""

# Read the serial line for the boot chain.
grep -aq 'BdsDxe: starting' "$SERIAL" 2>/dev/null \
	&& pass "OVMF started the removable boot entry (our GRUB)" \
	|| { sed 's/^/    /' "$SERIAL" 2>/dev/null | tail -20; \
	     fail "firmware did not start our boot entry"; }

grep -aq 'Welcome to Void' "$SERIAL" 2>/dev/null \
	&& pass "the Void kernel booted to userspace (runit)" \
	|| fail "did not reach Void userspace"

grep -aq "hostname to 'qbootbox'" "$SERIAL" 2>/dev/null \
	&& pass "it booted OUR install (hostname from the answer file)" \
	|| fail "did not apply the answer's hostname"

tally_done
