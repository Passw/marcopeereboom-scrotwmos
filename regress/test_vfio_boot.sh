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
# nested QEMU (make check-vfio).  The outer VM (L1) is QEMU q35 with
# an emulated Intel IOMMU, interrupt remapping on, and our host kernel's
# config (config.base, host.fragment, host.fragment.x86_64, read back by
# kconfig_check), its /init regress/vfio_init.c, the root harness: it
# binds an emulated device, or a slot's functions, behind a PCIe root
# port to vfio-pci, writes reset_method, sets RLIMIT_MEMLOCK, opens the
# files, and runs swm-vmm as a user with -C, -V and -A; the inner guest
# (L2) is guest-std's config with regress/vfio_l2.fragment over it
# (AHCI, NVMe and SD disks), built here, never shipped, with
# regress/pci_client.c as its /init.  The device sits on L2's bus 0 at
# 00:02.0.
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
#      its host driver (xhci_hcd: dom0 drives no NIC): exit 5, the group
#      not viable;
#   unbind: vfio-pci unbound from the device while L2 runs: the VMM ends
#      with exit 10, and the unbind returns;
#   msi: an ich9-ahci with a disk, behind its own root port, whose MSI
#      L1 reads as Count=1/1, Maskable-, 64bit+: L2 finds it at 00:02.0,
#      binds ahci on an MSI, reads 1 MiB of the disk by DMA into its RAM
#      through L1's IOMMU, the bytes the script wrote, and the MSI's
#      count rises;
#   storm: the same disk, taken from ahci by L2, its commands pointed
#      at an IOVA L1 never mapped, issued for 10 s: L1 counts its
#      IOMMU's fault interrupts and the CPU time in interrupts, logs the
#      faults, and the VMM ends clean;
#   msix: an nvme with a disk: L2 binds nvme on MSI-X and reads 1 MiB as
#      the msi leg does;
#   pair: an ich9-ahci and an nvme on one slot, one group, reset_method
#      emptied: one hot reset reaches both, L2 binds both, each reads
#      its own pin, INTA and INTB, and each disk reads on an IRQ of its
#      own;
#   lone: the pair's nvme alone, its function 1 and no function 0 in
#      -A (a Wi-Fi card at 00:14.3, alone): FLR, L2 finds it at 00:02.0,
#      binds nvme and reads its disk;
#   xhci: a qemu-xhci on bus 0, beside no bridge, no reset method:
#      VFIO resets nothing and no hot reset reaches it, so the VMM's
#      line names the xHCI class reset, HCRST, and L2 finds it at
#      00:02.0;
#   intx: an sdhci-pci with an SD card, which has no MSI capability, so
#      its driver takes the line (pci=nomsi cannot be had: the VMM writes
#      L2's command line): L2 binds sdhci-pci on GSI 16 and reads 1 MiB
#      as the msi leg does;
#   census: each of the above again with the VMM's census build: the
#      same exit, and no audit line of a call off the filter's list;
#   ir: L1 with interrupt remapping off: exit 6, the gate's check 3;
#   ats: L1's IOMMU with device-iotlb, the device with ATS: the kernel
#      turns ATS on at the attach, exit 8, the gate's check 8.
#
# Needs QEMU, nested KVM, cpio, cksum, a static libc, swm-vmm (make vmm)
# and its census build (make check-vfio builds it).  Compiles two kernels
# (minutes); not in check-all.  Runs on a Rocket Lake desktop, and on a Meteor Lake laptop with the owner
# told first.
#
# usage: sh regress/test_vfio_boot.sh <kernel source> <out dir> <build dir>
#     <kernel source> is -: boot the kernels <out dir> holds, built before.
#

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=81

[ $# -eq 3 ] || { echo "usage: test_vfio_boot.sh <kernel source> <out dir>" \
    "<build dir>" >&2; exit 1; }
OUT=$2
BUILD=$(cd "$3" && pwd)
VMM=$BUILD/vmm/swm-vmm
CVMM=$BUILD/vfiocensus/vmm/swm-vmm

echo "=== VFIO in the VMM, nested (check-vfio) ==="

command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu-system-x86_64"
command -v cpio > /dev/null 2>&1 || skip "no cpio"
[ -e /dev/kvm ] || skip "no /dev/kvm"
[ "$(cat /sys/module/kvm_intel/parameters/nested 2>/dev/null)" = Y ] ||
    skip "no nested KVM (kvm_intel nested=Y)"
[ -x "$VMM" ] || skip "no $VMM (make vmm)"
[ -x "$CVMM" ] || skip "no $CVMM (make check-vfio builds it)"
mkdir -p "$OUT/obj" "$OUT/l2obj"
OUT=$(cd "$OUT" && pwd)
KERNEL=$OUT/obj/arch/x86/boot/bzImage
L2KERNEL=$OUT/l2obj/arch/x86/boot/bzImage

# kbuild <obj> <check overlay or -> <fragment>...: a config merged over
# the base, read back, then the image.  The VMM and QEMU pass the /init;
# the built-in initramfs is one directory, so the config has one, as the
# host's does, and its compression lines take (host.fragment.x86_64).
kbuild() {
	_obj=$1
	_over=$2
	shift 2
	echo 'dir /dev 0755 0 0' > "$_obj/initramfs.list"
	printf 'CONFIG_INITRAMFS_SOURCE="%s"\n' "$_obj/initramfs.list" \
	    > "$_obj/local.fragment"
	cp "$ROOT/kernel/config.base.x86_64" "$_obj/.config"
	(cd "$KSRC" && ./scripts/kconfig/merge_config.sh -m -O "$_obj" \
	    "$_obj/.config" "$@" "$_obj/local.fragment" > /dev/null)
	make -C "$KSRC" O="$_obj" ARCH=x86_64 olddefconfig > /dev/null
	[ "$_over" != - ] || _over=
	(cd "$ROOT" && make -s --no-print-directory -f mk/kconfig.mk \
	    kconfig-check CONFIG="$_obj/.config" FRAGS="$*" OVERLAY="$_over") ||
	    { echo "FAIL: the config in $_obj"; exit 1; }
	make -C "$KSRC" O="$_obj" ARCH=x86_64 -j"$(nproc)" bzImage \
	    > "$_obj/build.log" 2>&1 || { tail -20 "$_obj/build.log"; exit 1; }
}

# The drivers check-vfio's legs bind in L2: the msi, storm and pair legs'
# ich9-ahci takes ahci over libata, its disk sd over SCSI; the msix and
# pair legs' nvme takes nvme; the intx leg's sdhci-pci takes sdhci-pci
# over the MMC core, its card mmc_block.  A leg that binds another driver
# adds its symbols here and to the fragment.
L2_DRIVERS="ATA SATA_AHCI SCSI BLK_DEV_SD BLK_DEV_NVME"
L2_DRIVERS="$L2_DRIVERS MMC MMC_BLOCK MMC_SDHCI MMC_SDHCI_PCI"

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
# fragment over it.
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

# L1's root: the harness, the VMM and its census build, L2's kernel and
# its initramfs, and the storm's, which holds /storm too.
rm -rf "$OUT/rd" "$OUT/l2rd"
mkdir -p "$OUT/rd/l2" "$OUT/l2rd"
CFLAGS=$(make -s -C "$ROOT" cflags) || exit 1
for p in vfio_init pci_client; do
	cc $CFLAGS -static -o "$OUT/$p" \
	    "$ROOT/regress/$p.c" 2> "$OUT/$p.log" ||
	    { cat "$OUT/$p.log"; exit 1; }
done
cp "$OUT/vfio_init" "$OUT/rd/init"
cp "$VMM" "$OUT/rd/swm-vmm"
cp "$CVMM" "$OUT/rd/swm-vmm-census"
cp "$L2KERNEL" "$OUT/rd/l2/kernel"
cp "$OUT/pci_client" "$OUT/l2rd/init"
(cd "$OUT/l2rd" && echo init | cpio --quiet -o -H newc -R 0:0) \
    > "$OUT/rd/l2/initrd" || skip "cpio could not write L2's initramfs"
: > "$OUT/l2rd/storm"
(cd "$OUT/l2rd" && printf 'init\nstorm\n' | cpio --quiet -o -H newc -R 0:0) \
    > "$OUT/rd/l2/initrd-storm" || skip "cpio could not write the storm's"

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

# leg <boot> <leg> [<name>]: that leg's lines, into $OUT/<name>.leg, the
# leg's own name without one.
leg() {
	sed -n "/^vfioinit: $2 begin\$/,/^vfioinit: $2 end\$/p" \
	    "$OUT/$1.log" > "$OUT/${3:-$2}.leg"
}

# hasnt_re <log> <extended pattern> <what>: hasnt, on a pattern.
hasnt_re() {
	if grep -qE -- "$2" "$1"; then
		fail "$3" "$(grep -E -- "$2" "$1" | head -2)"
	else
		pass "$3"
	fi
}

RNG="virtio-rng-pci,disable-legacy=on"
RAM_KB=262144

# The disks: 4 MiB each, its first MiB random, and that MiB's cksum(1);
# an AHCI and an NVMe disk alone, another of each on one slot, an SD
# card.
for _d in ahci nvme ahci2 nvme2 sd; do
	dd if=/dev/urandom of="$OUT/$_d.img" bs=1048576 count=4 \
	    2> /dev/null || skip "no disk image"
	eval "CK_$_d=$(head -c 1048576 "$OUT/$_d.img" | cksum |
	    awk '{ print $1 }')"
done

# The devices of the main and the census boots: a device behind the
# first root port; a slot of two, one group, behind the second, its
# second function on a host driver; an ich9-ahci with a disk, plain MSI
# (Count=1/1, Maskable-, 64bit+), behind the third; an nvme, MSI-X,
# behind the fourth; both on one slot, one group, behind the fifth; an
# sdhci-pci with an SD card, no MSI capability, behind the sixth.  Each
# root port alone on its slot of bus 0, so the buses are 1 to 6;
# and a qemu-xhci on bus 0 itself, as a chipset's.
set -- -device "$RNG,bus=rp1,addr=0x0" \
    -device "$RP,id=rp2,chassis=2,slot=2,addr=0x5" \
    -device "$RNG,bus=rp2,addr=0x0.0,multifunction=on" \
    -device qemu-xhci,bus=rp2,addr=0x0.1 \
    -device "$RP,id=rp3,chassis=3,slot=3,addr=0x6" \
    -drive "file=$OUT/ahci.img,if=none,id=d0,format=raw" \
    -device ich9-ahci,bus=rp3,addr=0x0,id=ahci \
    -device ide-hd,drive=d0,bus=ahci.0 \
    -device "$RP,id=rp4,chassis=4,slot=4,addr=0x7" \
    -drive "file=$OUT/nvme.img,if=none,id=n0,format=raw" \
    -device nvme,bus=rp4,addr=0x0,serial=vfio0,drive=n0 \
    -device "$RP,id=rp5,chassis=5,slot=5,addr=0x8" \
    -drive "file=$OUT/ahci2.img,if=none,id=d1,format=raw" \
    -device ich9-ahci,bus=rp5,addr=0x0.0,multifunction=on,id=ahci2 \
    -device ide-hd,drive=d1,bus=ahci2.0 \
    -drive "file=$OUT/nvme2.img,if=none,id=n1,format=raw" \
    -device nvme,bus=rp5,addr=0x0.1,serial=vfio1,drive=n1 \
    -device "$RP,id=rp6,chassis=6,slot=6,addr=0x9" \
    -drive "file=$OUT/sd.img,if=none,id=s0,format=raw" \
    -device sdhci-pci,bus=rp6,addr=0x0,id=sdhci \
    -device sd-card,drive=s0 \
    -device qemu-xhci,bus=pcie.0,addr=0xa

boot main on "$@"
if ! grep -q '^vfioinit: done' "$OUT/main.log"; then
	tail -20 "$OUT/main.log" | sed 's/^/    /'
fi

leg main setup
has "$OUT/setup.leg" "vfioinit: setup type1v2 1" \
    "setup: the container answers VFIO_CHECK_EXTENSION(TYPE1v2)"
has "$OUT/setup.leg" "vfioinit: setup reset_method flr" \
    "setup: reset_method flr"
has "$OUT/setup.leg" "vfio: 0000:01:00.0 VFIO_DEVICE_RESET ok, " \
    "setup: the VMM's reset line names VFIO_DEVICE_RESET"
hasnt_re "$OUT/setup.leg" 'vfio: .*(FLR|flr|bus reset|function-level)' \
    "setup: the VMM names no reset method"
has "$OUT/setup.leg" "vfio: guest RAM mapped for DMA, IOVA 0 to 0xfffffff, 256 MiB, \
pinned in " "setup: the map's line, its size and time"
has "$OUT/setup.leg" "vfio: the group and the container closed; 1 device descriptor \
kept" "setup: the group and the container closed"
has "$OUT/setup.leg" "vfioinit: setup vmlck $RAM_KB kB" \
    "setup: VmLck is guest RAM"
has "$OUT/setup.leg" "vfioinit: setup fds: no container or group, 1 device" \
    "setup: while L2 runs the VMM holds its device alone"
has "$OUT/setup.leg" "vfio: 0000:01:00.0 is 00:02.0, INTx on its own GSI" \
    "setup: the VMM puts the device at 00:02.0, on a line of its own"
has "$OUT/setup.leg" "pci_client: function 0000:00:02.0 1af4:1044 driver none" \
    "setup: L2 finds the device at 00:02.0, no driver for it"
hasnt_re "$OUT/setup.leg" 'pci_client: virtio .* device 0x0005' \
    "setup: L2 has no balloon"
has "$OUT/setup.leg" "pci_client: done" "setup: L2 ran to its end"
has "$OUT/setup.leg" "vfioinit: setup exit 0" "setup: the VMM ends clean"

leg main limit
has "$OUT/limit.leg" \
    "vfio: RLIMIT_MEMLOCK 268431360 is below guest RAM 268435456" \
    "limit: one page short is named"
has "$OUT/limit.leg" "vfioinit: limit exit 5" "limit: one page short: exit 5"

leg main hot
has "$OUT/hot.leg" "vfioinit: hot reset_method (empty)" \
    "hot: reset_method emptied"
has "$OUT/hot.leg" "vfio: VFIO_DEVICE_PCI_HOT_RESET ok, 1 device, " \
    "hot: the VMM's line names VFIO_DEVICE_PCI_HOT_RESET"
has "$OUT/hot.leg" "pci_client: done" "hot: L2 ran to its end"
has "$OUT/hot.leg" "vfioinit: hot exit 0" "hot: the VMM ends clean"

if grep -q "^vfioinit: 0000:02:00.1 driver xhci_hcd\$" "$OUT/main.log"; then
	pass "group: the second function on its host driver"
else
	fail "group: the second function on its host driver" \
	    "$(grep 'vfioinit: 0000:02:00.1' "$OUT/main.log")"
fi
leg main group
has "$OUT/group.leg" "the group is not viable: a member is on a host driver" \
    "group: not viable, said"
has "$OUT/group.leg" "vfioinit: group exit 5" "group: exit 5"

leg main unbind
has "$OUT/unbind.leg" "vfioinit: unbind unbind asked" \
    "unbind: asked while L2 runs"
has "$OUT/unbind.leg" "vfio: 0000:01:00.0: the host asks for the device back" \
    "unbind: the VMM names the request"
has "$OUT/unbind.leg" "vfioinit: unbind exit 10" "unbind: exit 10"
has "$OUT/unbind.leg" "vfioinit: unbind unbind returned, driver none" \
    "unbind: the unbind returns"

# disk <leg> <dev> <cksum> <chip> <what>: L2 read 1 MiB of dev by DMA,
# the bytes written, its driver's interrupts on chip, its name and the
# first line's type, rising; the IRQ into $IRQ.
disk() {
	_l=$(sed -n "s/.*pci_client: $2 1048576 bytes cksum $3, irq \
\([0-9]*\) $4 \([0-9]*\) to \([0-9]*\), [0-9]* lines\$/\1 \2 \3/p" \
	    "$OUT/$1.leg" | head -1)
	set -- "$1" "$2" "$3" "$4" "$5" $_l
	IRQ=${6:-}
	if [ -n "$IRQ" ] && [ "$8" -gt "$7" ]; then
		pass "$5"
	else
		fail "$5" "$(grep "pci_client: \($2\|FAIL\)" "$OUT/$1.leg")"
	fi
}

# The MSI leg: the AHCI disk, its MSI shown.
leg main msi
has "$OUT/msi.leg" "vfioinit: msi 0000:03:00.0 msi Count=1/1 Maskable- 64bit+" \
    "msi: L1 reads the disk's MSI as Count=1/1, Maskable-, 64bit+"
has "$OUT/msi.leg" "vfio: 0000:03:00.0 is 00:02.0, INTx on its own GSI, MSI 1, \
MSI-X 0" "msi: the VMM offers its INTx line and one MSI vector"
has "$OUT/msi.leg" "pci_client: function 0000:00:02.0 8086:2922 driver ahci" \
    "msi: L2 binds ahci to it"
disk msi sda "$CK_ahci" "PCI-MSI-0000:00:02.0 0-edge" \
    "msi: 1 MiB read by DMA, the bytes written, on an MSI that rises"
hasnt_re "$OUT/msi.leg" 'DMAR.*[Ff]ault|AER:' \
    "msi: no DMAR fault or AER line in L1"
has "$OUT/msi.leg" "vfioinit: msi exit 0" "msi: the VMM ends clean"

# The storm: L2 points the AHCI disk's commands at an IOVA L1 never
# mapped, for 10 s; L1 counts its IOMMU's fault interrupts and the CPU
# time in interrupts meanwhile, and stays up.
leg main storm
STORM=$(sed -n 's/.*pci_client: storm \([0-9]*\) commands.*/\1/p' \
    "$OUT/storm.leg")
COST=$(sed -n "s/^vfioinit: storm cost dmar faults \([0-9]*\), irq ticks \
\([0-9]*\), softirq ticks \([0-9]*\)\$/\1 \2 \3/p" "$OUT/storm.leg")
if [ -n "$STORM" ] && [ "$STORM" -gt 0 ] && [ -n "$COST" ] &&
    [ "${COST%% *}" -gt 0 ]; then
	pass "storm: $STORM commands at an unmapped IOVA in 10 s; L1: \
${COST%% *} fault interrupts, irq and softirq ticks ${COST#* }"
else
	fail "storm: commands at an unmapped IOVA, L1's faults counted" \
	    "$(grep 'pci_client: storm\|storm cost\|FAIL' "$OUT/storm.leg")"
fi
has "$OUT/storm.leg" "DMAR" "storm: L1's kernel logs the faults"
has "$OUT/storm.leg" "vfioinit: storm exit 0" "storm: the VMM ends clean"

# The MSI-X leg: the NVMe disk.
leg main msix
has "$OUT/msix.leg" "vfio: 0000:04:00.0 is 00:02.0, INTx on its own GSI, MSI 0, \
MSI-X 65" "msix: the VMM offers its INTx line and its 65 MSI-X vectors"
has "$OUT/msix.leg" "pci_client: function 0000:00:02.0 1b36:0010 driver nvme" \
    "msix: L2 binds nvme to it"
disk msix nvme0n1 "$CK_nvme" "PCI-MSIX-0000:00:02.0 0-edge" \
    "msix: 1 MiB read by DMA, the bytes written, on MSI-X that rises"
hasnt_re "$OUT/msix.leg" 'DMAR.*[Ff]ault|AER:' \
    "msix: no DMAR fault or AER line in L1"
has "$OUT/msix.leg" "vfioinit: msix exit 0" "msix: the VMM ends clean"

# Two functions on one slot, one group: one hot reset for both, each a
# pin and an IRQ of its own.
leg main pair
has "$OUT/pair.leg" "vfio: VFIO_DEVICE_PCI_HOT_RESET ok, 2 devices, " \
    "pair: one hot reset reaches both"
has "$OUT/pair.leg" "pci_client: function 0000:00:02.0 8086:2922 driver ahci" \
    "pair: L2 binds ahci to 00:02.0"
has "$OUT/pair.leg" "pci_client: function 0000:00:02.1 1b36:0010 driver nvme" \
    "pair: L2 binds nvme to 00:02.1"
has "$OUT/pair.leg" "pci_client: 0000:00:02.0 pin A" "pair: 00:02.0 reads INTA"
has "$OUT/pair.leg" "pci_client: 0000:00:02.1 pin B" "pair: 00:02.1 reads INTB"
disk pair sda "$CK_ahci2" "PCI-MSI-0000:00:02.0 0-edge" \
    "pair: the AHCI disk read on its MSI"
I0=$IRQ
disk pair nvme0n1 "$CK_nvme2" "PCI-MSIX-0000:00:02.1 0-edge" \
    "pair: the NVMe disk read on its MSI-X"
if [ -n "$I0" ] && [ -n "$IRQ" ] && [ "$I0" != "$IRQ" ]; then
	pass "pair: two IRQs in L2, $I0 and $IRQ"
else
	fail "pair: two IRQs in L2" "ahci's ${I0:-none}, nvme's ${IRQ:-none}"
fi
has "$OUT/pair.leg" "vfioinit: pair exit 0" "pair: the VMM ends clean"

# The pair's second function alone: no function 0 in -A, so the VMM
# puts it at 00:02.0, where L2 finds it (vfio_place.h).
leg main lone
has "$OUT/lone.leg" "vfio: 0000:05:00.1 VFIO_DEVICE_RESET ok, " \
    "lone: its FLR, VFIO_DEVICE_RESET"
has "$OUT/lone.leg" "vfio: 0000:05:00.1 is 00:02.0, " \
    "lone: function 1 alone is the guest's 00:02.0"
has "$OUT/lone.leg" "pci_client: function 0000:00:02.0 1b36:0010 driver nvme" \
    "lone: L2 binds nvme to 00:02.0"
disk lone nvme0n1 "$CK_nvme2" "PCI-MSIX-0000:00:02.0 0-edge" \
    "lone: the NVMe disk read on its MSI-X"
has "$OUT/lone.leg" "vfioinit: lone exit 0" "lone: the VMM ends clean"

# INTx alone: an SD card's host has no MSI capability, so its driver
# takes the line (pci=nomsi cannot be had: the VMM writes L2's command
# line).
leg main intx
has "$OUT/intx.leg" "vfioinit: intx 0000:06:00.0 msi none" \
    "intx: the host has no MSI"
has "$OUT/intx.leg" "vfio: 0000:06:00.0 is 00:02.0, INTx on its own GSI, MSI 0, \
MSI-X 0" "intx: the VMM puts it at 00:02.0, on a line of its own"
has "$OUT/intx.leg" \
    "pci_client: function 0000:00:02.0 1b36:0007 driver sdhci-pci" \
    "intx: L2 binds sdhci-pci to it"
disk intx mmcblk0 "$CK_sd" "IO-APIC 16-fasteoi" \
    "intx: 1 MiB read by DMA, the bytes written, on line 16, which rises"
hasnt_re "$OUT/intx.leg" 'DMAR.*[Ff]ault|AER:' \
    "intx: no DMAR fault or AER line in L1"
has "$OUT/intx.leg" "vfioinit: intx exit 0" "intx: the VMM ends clean"

# The xHCI on bus 0: no FLR and no bridge to reset it, so the class
# reset (vmm/vfio.c xhci_reset), as a chipset's xHCI.
leg main xhci
has "$OUT/xhci.leg" "vfioinit: xhci reset_method none" \
    "xhci: the kernel knows no reset method for it"
has "$OUT/xhci.leg" "vfio: 0000:00:0a.0 xHCI HCRST ok, " \
    "xhci: no hot reset reaches it, the VMM's line names HCRST"
has "$OUT/xhci.leg" "pci_client: function 0000:00:02.0 1b36:000d driver none" \
    "xhci: L2 finds it at 00:02.0"
has "$OUT/xhci.leg" "vfioinit: xhci exit 0" "xhci: the VMM ends clean"

# The census build under every leg: the same legs, the VMM's filter
# logging what it would refuse, the kernel's audit lines (type=1326)
# read in each; a leg that ends before the filter has none to log.  The
# init's control first: a call a filter of its own logs must show, or
# no line in a leg would prove nothing.
boot census on "$@"
if grep -q "^vfioinit: census control logged\$" "$OUT/census.log"; then
	pass "census: L1's kernel logs a call a filter logs (type=1326)"
else
	fail "census: L1's kernel logs a call a filter logs (type=1326)" \
	    "$(grep 'census control' "$OUT/census.log")"
fi
for _l in setup limit hot group unbind msi storm msix pair lone intx xhci; do
	leg census "$_l" "census-$_l"
	_x=$(sed -n "s/^vfioinit: $_l exit \([0-9]*\)\$/\1/p" "$OUT/$_l.leg")
	_y=$(sed -n "s/^vfioinit: $_l exit \([0-9]*\)\$/\1/p" \
	    "$OUT/census-$_l.leg")
	case $_l in
	limit|group)	_f="" ;;
	*)		_f=1 ;;
	esac
	if [ -n "$_y" ] && [ "$_y" = "$_x" ] && { [ -z "$_f" ] ||
	    grep -q "seccomp: census build" "$OUT/census-$_l.leg"; } &&
	    ! grep -q "type=1326" "$OUT/census-$_l.leg"; then
		pass "census: $_l, exit $_y, no call off the list"
	else
		fail "census: $_l, no call off the list" \
		    "exit ${_y:-none}, not ${_x:-none}; $(grep 'type=1326' \
		    "$OUT/census-$_l.leg" | head -2)"
	fi
done

# Interrupt remapping off.
boot ir off -device "$RNG,bus=rp1,addr=0x0"
leg ir ir
has "$OUT/ir.leg" "no interrupt remapping (the gate's check 3)" \
    "ir: check 3, said"
has "$OUT/ir.leg" "vfioinit: ir exit 6" "ir: exit 6"

# A device with ATS behind an IOMMU with a device TLB.
boot ats "on,device-iotlb=on" -device "$RNG,bus=rp1,addr=0x0,ats=on"
leg ats ats
has "$OUT/ats.leg" "ATS is on after the attach (the gate's check 8)" \
    "ats: check 8, said"
has "$OUT/ats.leg" "vfioinit: ats exit 8" "ats: exit 8"

tally_done
