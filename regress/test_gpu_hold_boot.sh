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
# test_gpu_hold_boot.sh -- the GPUs at boot on the host kernel's config,
# in qemu (make check-gpu-hold).  The host config (config.base,
# host.fragment, host.fragment.x86_64, read back by kconfig_check)
# with regress/gpu_hold_init.c as its only program (device_gpu_hold, the
# monitor's pass, linked from libsession), booted five ways:
#
#   1. a boot VGA device and a second GPU: pci-stub holds both at boot;
#      the boot VGA device is released to its driver, the second stays
#      held (driver_override pci-stub, unbound: it can runtime-suspend);
#   2. the boot VGA device at the higher address, the second GPU and a
#      NIC behind one PCI bridge (one IOMMU group): the GPU held, the NIC
#      kept on its driver;
#   3. UEFI, a framebuffer in a BAR (bochs-display), a legacy VGA device
#      and a third GPU: the framebuffer's device alone released, the
#      legacy VGA device and the third held;
#   4. no boot VGA device: nothing held;
#   5. a USB controller of another vendor in a held GPU's slot (an AMD
#      APU's CPU USB beside its GPU): kept on its driver.
#
# and the gate on each held GPU (device_gpu_gate), the built-in command
# line (no noats; check 8 is decided at boot from each card function's
# ATS capability, which none of these has, so it passes):
#
#   2's GPU, on the root bus with no FLR: check 5;
#   6. a GPU behind a root port with hot-plug off, with FLR: passed,
#      no row allows it, so no VM gets it;
#   7. the same with the port's hot-plug on: check 6;
#   8. the group leg (2): no FLR on a bus shared with the NIC, the NIC in
#      its group: checks 5 and 7, first 5; check 6 too exactly when a
#      bridge on its path shows SHPC;
#   9. a NIC beside the GPU in its slot, on a root port: check 7 alone;
#  10. interrupt remapping off: check 3;
#  and the GPU's runtime power state the same before and after the gate.
#
# Not here: a function of the GPU's own vendor on a dom0 driver in its
# slot, moved off it (qemu has no GPU with an audio or USB-C function of
# its vendor); test_helper_wire writes it, a Meteor Lake laptop's RTX 2000 Ada shows it.
#
# usage: sh regress/test_gpu_hold_boot.sh <kernel source> <out dir>
#     <build dir>
# Compiles a kernel (minutes); not in check-all.
#

set -e
KSRC=$(cd "$1" && pwd)
OUT=$2
BUILD=$(cd "$3" && pwd)
TREE=$(cd "$(dirname "$0")/.." && pwd)
# The UEFI firmware: Void's edk2-ovmf's pair, else QEMU's own, which
# every QEMU install carries (test_host_boot.sh boots on it).
if [ -f /usr/share/edk2/x64/OVMF_CODE.4m.fd ]; then
	OVMF_CODE=${OVMF_CODE:-/usr/share/edk2/x64/OVMF_CODE.4m.fd}
	OVMF_VARS=${OVMF_VARS:-/usr/share/edk2/x64/OVMF_VARS.4m.fd}
else
	OVMF_CODE=${OVMF_CODE:-/usr/share/qemu/edk2-x86_64-code.fd}
	OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
fi
fail=0

mkdir -p "$OUT/obj"
OUT=$(cd "$OUT" && pwd)
CFLAGS=$(make -s -C "$TREE" cflags) || exit 1
cc $CFLAGS -static -o "$OUT/init" \
    "$TREE/regress/gpu_hold_init.c" \
    -Wl,--gc-sections -L"$BUILD/lib/libsession" -L"$BUILD/lib/libtt" \
    -lmonitor -ltt -lsession \
    "$BUILD/lib/libkeys/libkeys.a" -L"$BUILD/lib/libcompat" -lcompat \
    2>"$OUT/link.log" || { cat "$OUT/link.log"; exit 1; }
{
	echo "dir /dev 0755 0 0"
	echo "nod /dev/console 0600 0 0 c 5 1"
	echo "dir /proc 0755 0 0"
	echo "dir /sys 0755 0 0"
	echo "file /init $OUT/init 0755 0 0"
} > "$OUT/initramfs.list"
{
	echo "CONFIG_INITRAMFS_SOURCE=\"$OUT/initramfs.list\""
	echo "CONFIG_INITRAMFS_ROOT_UID=0"
	echo "CONFIG_INITRAMFS_ROOT_GID=0"
} > "$OUT/local.fragment"
cp "$TREE/kernel/config.base.x86_64" "$OUT/obj/.config"
(cd "$KSRC" && ./scripts/kconfig/merge_config.sh -m -O "$OUT/obj" \
    "$OUT/obj/.config" "$TREE/kernel/host.fragment" \
    "$TREE/kernel/host.fragment.x86_64" "$OUT/local.fragment" >/dev/null)
make -C "$KSRC" O="$OUT/obj" ARCH=x86_64 olddefconfig >/dev/null
(cd "$TREE" && make -s --no-print-directory -f mk/kconfig.mk kconfig-check \
    CONFIG="$OUT/obj/.config" \
    FRAGS="kernel/host.fragment kernel/host.fragment.x86_64")
make -C "$KSRC" O="$OUT/obj" ARCH=x86_64 -j"$(nproc)" bzImage \
    > "$OUT/build.log" 2>&1 || { tail -20 "$OUT/build.log"; exit 1; }
KERNEL=$OUT/obj/arch/x86/boot/bzImage

# The IOMMU each run gets; a leg sets another.
IOMMU=intel-iommu,intremap=on
# run name qemu-args...: boot, keep the console in $OUT/name.log.
run() {
	name=$1
	shift
	timeout 180 qemu-system-x86_64 -machine q35,kernel-irqchip=split \
	    -accel kvm -cpu host -m 1G -smp 2 \
	    -device "$IOMMU" -kernel "$KERNEL" \
	    -display none -serial stdio -no-reboot -nic none "$@" \
	    2>&1 | tr -d '\r' > "$OUT/$name.log" || true
}

# expect name line-pattern why: a line of name's log matches.
expect() {
	if grep -Eq "$2" "$OUT/$1.log"; then
		echo "PASS: $1: $3"
	else
		echo "FAIL: $1: $3"
		fail=1
	fi
}

after() {
	echo "gpuhold: after $1 class [0-9a-fx]+ boot_vga [-01]+" \
	    "driver $2 override $3\$"
}

run two -device virtio-vga,addr=0x2 -device virtio-gpu-pci,addr=0x3
expect two "pci-stub 0000:00:03.0: claimed by stub" \
    "pci-stub holds a GPU at boot"
expect two "$(after 0000:00:02.0 virtio-pci -)" "boot VGA device released"
expect two "$(after 0000:00:03.0 none pci-stub)" "second GPU held"

run group -device pcie-pci-bridge,id=br,addr=0x4 \
    -device virtio-gpu-pci,bus=br,addr=0x1 \
    -device virtio-net-pci,bus=br,addr=0x2 -device virtio-vga,addr=0x10
expect group "$(after 0000:00:10.0 virtio-pci -)" \
    "boot VGA device at the higher address released"
expect group "$(after 0000:01:01.0 none pci-stub)" "GPU behind the bridge held"
expect group "$(after 0000:01:02.0 virtio-pci -)" \
    "NIC in its group kept on its driver"

cp "$OVMF_VARS" "$OUT/vars.fd"
run uefi -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
    -drive if=pflash,format=raw,file="$OUT/vars.fd" \
    -device bochs-display,addr=0x2 -device VGA,addr=0x5 \
    -device virtio-gpu-pci,addr=0x6
expect uefi "$(after 0000:00:02.0 none -)" "framebuffer's device released"
expect uefi "$(after 0000:00:05.0 none pci-stub)" "legacy VGA device held"
expect uefi "$(after 0000:00:06.0 none pci-stub)" "third GPU held"

run none -vga none -device virtio-gpu-pci,addr=0x3
expect none "gpuhold: held 0" "no boot VGA device: nothing held"
expect none "$(after 0000:00:03.0 virtio-pci -)" \
    "no boot VGA device: GPU released"

run slot -device virtio-vga,addr=0x2 \
    -device virtio-gpu-pci,multifunction=on,addr=0x3.0 \
    -device qemu-xhci,addr=0x3.1
expect slot "$(after 0000:00:03.0 none pci-stub)" "GPU held"
expect slot "$(after 0000:00:03.1 xhci_hcd -)" \
    "another vendor's USB in its slot kept on its driver"


# gate name addr first fails unproven why: the gate's line for addr.
gate() {
	p="gpuhold: gpu $2 row [a-z-]+ path [a-z]+ first $3"
	expect "$1" "$p fails $4 unproven $5 " "$6"
}
# same name addr: the gate left addr's runtime power state as it was.
same() {
	expect "$1" "gpuhold: gpu $2 .* runtime ([a-z]+) \\1\$" \
	    "the gate did not change its runtime power state"
}

gate two 0000:00:03.0 5 0x020 0x000 \
    "a GPU on the root bus with no FLR: no bus reset either, check 5"
same two 0000:00:03.0

run rp -device virtio-vga,addr=0x2 \
    -device pcie-root-port,id=rp,chassis=1,slot=1,hotplug=off,addr=0x4 \
    -device virtio-gpu-pci,bus=rp,addr=0x0
gate rp 0000:01:00.0 0 0x000 0x000 \
    "behind a root port, hot-plug off: passed, no ATS capability"
expect rp "gpuhold: gpu 0000:01:00.0 row none path none " \
    "no row allows it: no VM gets it"
same rp 0000:01:00.0

run hp -device virtio-vga,addr=0x2 \
    -device pcie-root-port,id=rp,chassis=1,slot=1,addr=0x4 \
    -device virtio-gpu-pci,bus=rp,addr=0x0
gate hp 0000:01:00.0 6 0x040 0x000 "the root port hot-plug capable: check 6"

if grep -Eq "gpuhold: gpu 0000:01:01.0 bridge .* cfg 0x0[2367abef]" \
    "$OUT/group.log"; then
	gate group 0000:01:01.0 5 0x0e0 "0x[0-9a-f]+" \
	    "no FLR, the NIC on its bus and group, SHPC: checks 5, 6, 7"
else
	gate group 0000:01:01.0 5 0x0a0 "0x[0-9a-f]+" \
	    "no FLR, the NIC on its bus and group: checks 5 and 7"
fi
expect group "gpuhold: gpu 0000:01:01.0 group [0-9]+ 0000:01:02.0" \
    "the NIC shares its group"

run mf -device virtio-vga,addr=0x2 \
    -device pcie-root-port,id=rp,chassis=1,slot=1,hotplug=off,addr=0x4 \
    -device virtio-gpu-pci,bus=rp,multifunction=on,addr=0x0.0 \
    -device virtio-net-pci,bus=rp,addr=0x0.1
gate mf 0000:01:00.0 7 0x080 0x000 "a NIC in its slot: check 7 alone"
expect mf "gpuhold: gpu 0000:01:00.0 group [0-9]+ 0000:01:00.1" \
    "the NIC shares its group"

IOMMU=intel-iommu,intremap=off
run ir -device virtio-vga,addr=0x2 \
    -device pcie-root-port,id=rp,chassis=1,slot=1,hotplug=off,addr=0x4 \
    -device virtio-gpu-pci,bus=rp,addr=0x0
gate ir 0000:01:00.0 3 0x008 0x000 "interrupt remapping off: check 3"

exit $fail
