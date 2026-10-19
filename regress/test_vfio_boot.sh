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
# test_vfio_boot.sh -- swm-vmm with a device passed through VFIO, in
# nested QEMU (make check-vfio; doc/design-vm-vfio.md; the setup leg
# and the INTx leg).  The outer VM (L1) is QEMU q35 with an emulated
# Intel IOMMU, interrupt remapping on, and our host kernel's config
# (config.base, host.fragment, host.fragment.x86_64, read back by
# kconfig-check.sh), its /init regress/vfio_init.c, the root harness: it
# binds an emulated device behind a PCIe root port to vfio-pci, writes
# reset_method, sets RLIMIT_MEMLOCK, opens the files, and runs swm-vmm
# as a user with -C, -V and -A; the inner guest (L2) is guest-std's
# config with regress/vfio_l2.fragment over it (AHCI and SCSI disks),
# built here, never shipped, with regress/pci_client.c as
# its /init.  The device sits on L2's bus 0 at 00:02.0.
#
#   setup: the container answers VFIO_CHECK_EXTENSION(TYPE1v2); with
#      "flr" in reset_method the VMM's lines name VFIO_DEVICE_RESET, the
#      map's size and its time, and the close of the group and the
#      container; L2 boots and finds the device at 00:02.0 (a virtio
#      device, whose vendor capabilities are hidden, so no driver takes
#      it), no balloon, and powers off clean; while it runs the VMM's
#      VmLck is guest RAM and it holds no container or group, its device
#      descriptor alone;
#   limit: RLIMIT_MEMLOCK one page short: exit 5, the limit named;
#   hot: reset_method emptied, VFIO resets nothing at open: the VMM's
#      line names VFIO_DEVICE_PCI_HOT_RESET, and L2 boots;
#   group: a slot of two functions, one group, its second function on
#      its host driver (e1000e): exit 5, the group not viable;
#   unbind: vfio-pci unbound from the device while L2 runs: the VMM ends
#      with exit 10, and the unbind returns;
#   intx: an ich9-ahci with a disk, behind its own root port, passed to
#      L2 with no MSI capability shown: L2 finds it
#      at 00:02.0, binds ahci on its INTx line, GSI 16, reads 1 MiB of
#      the disk by DMA into its RAM through L1's IOMMU, the bytes the
#      script wrote, and the line's count rises;
#   ir: L1 with interrupt remapping off: exit 6, the gate's check 3;
#   ats: L1's IOMMU with device-iotlb, the device with ATS: the kernel
#      turns ATS on at the attach, exit 8, the gate's check 8.
#
# Needs QEMU, nested KVM, cpio, cksum, a static libc and swm-vmm (make
# vmm).  Compiles two kernels (minutes); not in check-all.  Runs on a box
# with the owner told first.
#
# usage: sh regress/test_vfio_boot.sh <kernel source> <out dir> <build dir>
#     <kernel source> is -: boot the kernels <out dir> holds, built before.
#

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=35

[ $# -eq 3 ] || { echo "usage: test_vfio_boot.sh <kernel source> <out dir>" \
    "<build dir>" >&2; exit 1; }
OUT=$2
BUILD=$(cd "$3" && pwd)
VMM=$BUILD/vmm/swm-vmm

echo "=== VFIO in the VMM, nested (check-vfio) ==="

command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu-system-x86_64"
command -v cpio > /dev/null 2>&1 || skip "no cpio"
[ -e /dev/kvm ] || skip "no /dev/kvm"
[ "$(cat /sys/module/kvm_intel/parameters/nested 2>/dev/null)" = Y ] ||
    skip "no nested KVM (kvm_intel nested=Y)"
[ -x "$VMM" ] || skip "no $VMM (make vmm)"
mkdir -p "$OUT/obj" "$OUT/l2obj"
OUT=$(cd "$OUT" && pwd)
KERNEL=$OUT/obj/arch/x86/boot/bzImage
L2KERNEL=$OUT/l2obj/arch/x86/boot/bzImage

# kbuild <obj> <check overlay or -> <fragment>...: a config merged over
# the base, its initramfs none (the VMM and QEMU pass one), read back,
# then the image.
kbuild() {
	_obj=$1
	_over=$2
	shift 2
	echo 'CONFIG_INITRAMFS_SOURCE=""' > "$_obj/local.fragment"
	cp "$ROOT/kernel/config.base.x86_64" "$_obj/.config"
	(cd "$KSRC" && ./scripts/kconfig/merge_config.sh -m -O "$_obj" \
	    "$_obj/.config" "$@" "$_obj/local.fragment" > /dev/null)
	make -C "$KSRC" O="$_obj" ARCH=x86_64 olddefconfig > /dev/null
	if [ "$_over" = - ]; then
		(cd "$ROOT" && sh scripts/kconfig-check.sh "$_obj/.config" "$@")
	else
		(cd "$ROOT" && sh scripts/kconfig-check.sh -o "$_over" \
		    "$_obj/.config" "$@")
	fi || { echo "FAIL: the config in $_obj"; exit 1; }
	make -C "$KSRC" O="$_obj" ARCH=x86_64 -j"$(nproc)" bzImage \
	    > "$_obj/build.log" 2>&1 || { tail -20 "$_obj/build.log"; exit 1; }
}

# The drivers check-vfio's legs bind in L2 (decision 20): the intx
# leg's ich9-ahci takes ahci over libata, its disk sd over SCSI.  A leg
# that binds another driver adds its symbols here and to the fragment.
L2_DRIVERS="ATA SATA_AHCI SCSI BLK_DEV_SD"

# The fragment holds those drivers alone, each =y, each declared under
# drivers/ in the kernel's source.  kbuild's read-back takes the
# fragment as its overlay, which skips every guest-std line the
# fragment names, so it cannot see a line here that turns off or
# loosens an option of guest-std's: this check is what can.
l2check() {
	{ cat "$1"; echo; } | tr -d '\r' | while IFS= read -r _line; do
		case "$_line" in
		'# CONFIG_'*)	echo "FAIL: $1: turns off: $_line"
				exit 1 ;;
		''|'#'*)	continue ;;
		CONFIG_*=y)	_sym=${_line#CONFIG_}
				_sym=${_sym%=y} ;;
		*)		echo "FAIL: $1: not a driver =y: $_line"
				exit 1 ;;
		esac
		case " $L2_DRIVERS " in
		*" $_sym "*)	;;
		*)		echo "FAIL: $1: $_sym: no leg binds it"
				exit 1 ;;
		esac
		grep -rqE "^(menu)?config $_sym\$" --include='Kconfig*' \
		    "$KSRC/drivers" ||
		    { echo "FAIL: $1: $_sym: not a driver"; exit 1; }
	done
}

# L1's kernel is the host's config; L2's guest-std's with the test
# fragment over it (decision 20).
if [ "$1" != - ]; then
	KSRC=$(cd "$1" && pwd)
	l2check "$ROOT/regress/vfio_l2.fragment" || exit 1
	kbuild "$OUT/obj" - "$ROOT/kernel/host.fragment" \
	    "$ROOT/kernel/host.fragment.x86_64"
	kbuild "$OUT/l2obj" "$ROOT/regress/vfio_l2.fragment" \
	    "$ROOT/kernel/guest-std.fragment" "$ROOT/regress/vfio_l2.fragment"
fi
[ -f "$KERNEL" ] || skip "no $KERNEL"
[ -f "$L2KERNEL" ] || skip "no $L2KERNEL"

# L1's root: the harness, the VMM, L2's kernel and its initramfs.
rm -rf "$OUT/rd" "$OUT/l2rd"
mkdir -p "$OUT/rd/l2" "$OUT/l2rd"
for p in vfio_init pci_client; do
	cc -static -O2 -Wall -Wextra -Werror -o "$OUT/$p" \
	    "$ROOT/regress/$p.c" 2> "$OUT/$p.log" ||
	    { cat "$OUT/$p.log"; exit 1; }
done
cp "$OUT/vfio_init" "$OUT/rd/init"
cp "$VMM" "$OUT/rd/swm-vmm"
cp "$L2KERNEL" "$OUT/rd/l2/kernel"
cp "$OUT/pci_client" "$OUT/l2rd/init"
(cd "$OUT/l2rd" && echo init | cpio --quiet -o -H newc -R 0:0) \
    > "$OUT/rd/l2/initrd" || skip "cpio could not write L2's initramfs"

# The root ports at 5 GT/s, as the Ada's link is: at QEMU's default of
# 16 GT/s the kernel waits after a bus reset for Data Link Layer Link
# Active, which QEMU's port does not set again in time ("Data Link Layer
# Link Active not set in 100 msec", pci_bridge_wait_for_secondary_bus),
# and the hot reset fails ENOTTY.  At 5 GT/s and below it waits, then
# reads the device.
RP=pcie-root-port,x-speed=5

# boot <name> <iommu options> <qemu args...>: L1 with /leg <name>, its
# console in <name>.log.
boot() {
	_name=$1
	_iommu=$2
	shift 2
	echo "$_name" > "$OUT/rd/leg"
	(cd "$OUT/rd" && find . -mindepth 1 | sed 's|^\./||' |
	    cpio --quiet -o -H newc -R 0:0) > "$OUT/$_name.cpio"
	timeout 900 qemu-system-x86_64 -machine q35,kernel-irqchip=split \
	    -accel kvm -cpu host -m 2G -smp 2 \
	    -device "intel-iommu,intremap=$_iommu,caching-mode=on" \
	    -kernel "$KERNEL" -initrd "$OUT/$_name.cpio" \
	    -display none -serial stdio -monitor none -no-reboot -nic none \
	    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" "$@" \
	    < /dev/null 2>&1 | tr -d '\r' > "$OUT/$_name.log"
}

# leg <boot> <leg>: that leg's lines, into $OUT/<leg>.leg.
leg() {
	sed -n "/^vfioinit: $2 begin\$/,/^vfioinit: $2 end\$/p" \
	    "$OUT/$1.log" > "$OUT/$2.leg"
}

# has <leg> <fixed string> <what>
has() {
	if grep -qF -- "$2" "$OUT/$1.leg"; then
		pass "$3"
	else
		fail "$3" "no \"$2\" in $1's lines"
		tail -8 "$OUT/$1.leg" | sed 's/^/    /'
	fi
}

# hasnt <leg> <extended pattern> <what>
hasnt() {
	if grep -qE -- "$2" "$OUT/$1.leg"; then
		fail "$3" "$(grep -E -- "$2" "$OUT/$1.leg" | head -2)"
	else
		pass "$3"
	fi
}

RNG="virtio-rng-pci,disable-legacy=on"
RAM_KB=262144

# The AHCI disk: 4 MiB, its first MiB random, and that MiB's cksum(1).
dd if=/dev/urandom of="$OUT/ahci.img" bs=1048576 count=4 2> /dev/null ||
    skip "no disk image"
CKSUM=$(head -c 1048576 "$OUT/ahci.img" | cksum | awk '{ print $1 }')

# The main boot: a device behind the first root port; a slot of two,
# one group, behind the second, its second function on a host driver;
# an ich9-ahci with the disk behind the third.
boot main on -device "$RNG,bus=rp1,addr=0x0" \
    -device "$RP,id=rp2,chassis=2,slot=2,addr=0x5" \
    -device "$RNG,bus=rp2,addr=0x0.0,multifunction=on" \
    -device e1000e,bus=rp2,addr=0x0.1 \
    -device "$RP,id=rp3,chassis=3,slot=3,addr=0x6" \
    -drive "file=$OUT/ahci.img,if=none,id=d0,format=raw" \
    -device ich9-ahci,bus=rp3,addr=0x0,id=ahci \
    -device ide-hd,drive=d0,bus=ahci.0
if ! grep -q '^vfioinit: done' "$OUT/main.log"; then
	tail -20 "$OUT/main.log" | sed 's/^/    /'
fi

leg main setup
has setup "vfioinit: setup type1v2 1" \
    "setup: the container answers VFIO_CHECK_EXTENSION(TYPE1v2)"
has setup "vfioinit: setup reset_method flr" "setup: reset_method flr"
has setup "vfio: 0000:01:00.0 VFIO_DEVICE_RESET ok, " \
    "setup: the VMM's reset line names VFIO_DEVICE_RESET"
hasnt setup 'vfio: .*(FLR|flr|bus reset|function-level)' \
    "setup: the VMM names no reset method"
has setup "vfio: guest RAM mapped for DMA, IOVA 0 to 0xfffffff, 256 MiB, \
pinned in " "setup: the map's line, its size and time"
has setup "vfio: the group and the container closed; 1 device descriptor \
kept" "setup: the group and the container closed"
has setup "vfioinit: setup vmlck $RAM_KB kB" "setup: VmLck is guest RAM"
has setup "vfioinit: setup fds: no container or group, 1 device" \
    "setup: while L2 runs the VMM holds its device alone"
has setup "vfio: 0000:01:00.0 is 00:02.0, INTx on its own GSI" \
    "setup: the VMM puts the device at 00:02.0, on a line of its own"
has setup "pci_client: function 0000:00:02.0 1af4:1044 driver none" \
    "setup: L2 finds the device at 00:02.0, no driver for it"
hasnt setup 'pci_client: virtio .* device 0x0005' "setup: L2 has no balloon"
has setup "pci_client: done" "setup: L2 ran to its end"
has setup "vfioinit: setup exit 0" "setup: the VMM ends clean"

leg main limit
has limit "vfio: RLIMIT_MEMLOCK 268431360 is below guest RAM 268435456" \
    "limit: one page short is named"
has limit "vfioinit: limit exit 5" "limit: one page short: exit 5"

leg main hot
has hot "vfioinit: hot reset_method (empty)" "hot: reset_method emptied"
has hot "vfio: VFIO_DEVICE_PCI_HOT_RESET ok, 1 device, " \
    "hot: the VMM's line names VFIO_DEVICE_PCI_HOT_RESET"
has hot "pci_client: done" "hot: L2 ran to its end"
has hot "vfioinit: hot exit 0" "hot: the VMM ends clean"

if grep -q "^vfioinit: 0000:02:00.1 driver e1000e\$" "$OUT/main.log"; then
	pass "group: the second function on its host driver"
else
	fail "group: the second function on its host driver" \
	    "$(grep 'vfioinit: 0000:02:00.1' "$OUT/main.log")"
fi
leg main group
has group "vfio: the group is not viable" "group: not viable, said"
has group "vfioinit: group exit 5" "group: exit 5"

leg main unbind
has unbind "vfioinit: unbind unbind asked" "unbind: asked while L2 runs"
has unbind "vfio: 0000:01:00.0: the host asks for the device back" \
    "unbind: the VMM names the request"
has unbind "vfioinit: unbind exit 10" "unbind: exit 10"
has unbind "vfioinit: unbind unbind returned, driver none" \
    "unbind: the unbind returns"

leg main intx
has intx "vfio: 0000:03:00.0 is 00:02.0, INTx on its own GSI" \
    "intx: the VMM puts the disk at 00:02.0, on a line of its own"
has intx "pci_client: function 0000:00:02.0 8086:2922 driver ahci" \
    "intx: L2 binds ahci to it"
SDA=$(sed -n "s/.*pci_client: sda 1048576 bytes cksum $CKSUM, line 16 \
\([0-9]*\) to \([0-9]*\)\$/\1 \2/p" "$OUT/intx.leg")
if [ -n "$SDA" ] && [ "${SDA#* }" -gt "${SDA% *}" ]; then
	pass "intx: 1 MiB read by DMA, the bytes written, and line 16 rises"
else
	fail "intx: 1 MiB read by DMA, the bytes written, and line 16 rises" \
	    "$(grep 'pci_client: \(sda\|FAIL\)' "$OUT/intx.leg")"
fi
hasnt intx 'DMAR.*[Ff]ault|AER:' "intx: no DMAR fault or AER line in L1"
has intx "vfioinit: intx exit 0" "intx: the VMM ends clean"

# Interrupt remapping off.
boot ir off -device "$RNG,bus=rp1,addr=0x0"
leg ir ir
has ir "no interrupt remapping (the gate's check 3)" "ir: check 3, said"
has ir "vfioinit: ir exit 6" "ir: exit 6"

# A device with ATS behind an IOMMU with a device TLB.
boot ats "on,device-iotlb=on" -device "$RNG,bus=rp1,addr=0x0,ats=on"
leg ats ats
has ats "ATS is on after the attach (the gate's check 8)" "ats: check 8, said"
has ats "vfioinit: ats exit 8" "ats: exit 8"

tally_done
