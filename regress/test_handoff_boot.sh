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
# test_handoff_boot.sh -- the GPU hand-off in nested QEMU (make
# check-handoff; doc/design-gpu-handoff.md, "Tests").
# L1 is QEMU q35 with an emulated Intel IOMMU, interrupt remapping on,
# and our host kernel's config; its /init is regress/handoff_drive.c,
# linked with the test build's GPU rows (gpu.c, GPU_TEST_ROWS), which
# give a bochs-display and a virtio-gpu-pci whole.  The display GPU is a
# virtio-vga.  The card is a bochs-display behind its own root port with
# hot-plug off, its ROM one the suite makes (romfile=); it has no FLR,
# so check 5 is "bus only" at boot.  The guest's kernel is guest-std's
# config with regress/l2_idle as its /init, signed with a key the suite
# makes.  The record lives on a raw disk across L1's boots; the test init
# alone writes it, sealed with a test master.  The boots:
#
#   first: the card held, the gate "bus only", taken, probed (the
#      hot-reset probe proves check 5; the ROM read and digested), no
#      record: held "no recorded ROM", its alert; then approved as F9's
#      y approves it (mon_scrub_approve, its record sealed and written),
#      the cycle again: the record found, "ready";
#   second: the record read; the probe matches it; "ready"; the digest
#      the first boot's;
#   norom: rombar=0: "no ROM image";
#   noir: L1 with interrupt remapping off: check 3 fails at boot, its
#      alert, never taken (the probe's EPERM is test_mon_scrub's);
#   ats: a virtio-gpu-pci with ATS behind its own root port, the IOMMU's
#      device-iotlb on: check 8 fails at boot, its alert, the root port
#      in the line;
#   unsafe: allow_unsafe_interrupts written Y after boot: check 3 fails
#      at the gate before the take;
#   guest: the second boot's record; "ready"; the GPU named for a guest
#      and given, its note written; a guest VMM on its descriptors with
#      the tree's guest-std (an /init that only waits), its VFIO device
#      attached, killed; the hold (the bus reset, the error bits,
#      pci-stub); held as used for the rest of the boot, never taken
#      again, its note kept;
#   after: the guest's disk, the next boot: the probe matches, its note
#      removed, "ready";
#   busy: the guest's, the init keeping a copy of the group: the hold
#      finds a descriptor alive, no reset, held, its alert.
#   nic: an e1000e behind its own root port, no ROM, the test build's
#      network row: its group held, approved as the first boot's card,
#      named for the net VM and never a guest, given; a VMM attaches it
#      and ends; to check again, never used for the boot; taken again and
#      "ready" for the next trunk.
#   hostnic (HANDOFF_HOSTNIC=dddd:bb:dd.f): the nic leg on the host's own
#      NIC, passed into L1 by VFIO and given back after; its test row.
#
# Needs QEMU, nested KVM, cpio, signify and swm-vmm.  make check-handoff
# builds first what it boots (the top Makefile's nested builds): L1's
# and L2's kernels, handoff_drive and mkrom; two kernels, minutes.  Not in check-all.  Runs on a test box, with the owner
# told first.
#
# usage: sh regress/test_handoff_boot.sh <nested dir> <out dir>
#     <build dir>
#     <nested dir> holds L1's kernel (l1/) and L2's (l2/).
#

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=55

[ $# -eq 3 ] || { echo "usage: test_handoff_boot.sh <nested dir>" \
    "<out dir> <build dir>" >&2; exit 1; }
NEST=$(cd "$1" && pwd) || { echo "test_handoff_boot.sh: no nested dir $1" \
    >&2; exit 1; }
OUT=$2
BUILD=$(cd "$3" && pwd) || { echo "test_handoff_boot.sh: no build dir $3" \
    >&2; exit 1; }
VMM=$BUILD/vmm/swm-vmm
NB=$BUILD/regress/nested
GPU=0000:01:00.0		# the bochs-display, behind rp1
ATSRP=0000:00:05.0		# the virtio-gpu-pci's root port

echo "=== The GPU hand-off's probe, nested (check-handoff) ==="

command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu-system-x86_64"
command -v cpio > /dev/null 2>&1 || skip "no cpio"
command -v signify > /dev/null 2>&1 || skip "no signify"
[ -e /dev/kvm ] || skip "no /dev/kvm"
[ "$(cat /sys/module/kvm_intel/parameters/nested 2>/dev/null)" = Y ] ||
    skip "no nested KVM (kvm_intel nested=Y)"
[ -x "$VMM" ] || skip "no $VMM (make vmm)"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
KERNEL=$NEST/l1/arch/x86/boot/bzImage
L2KERNEL=$NEST/l2/arch/x86/boot/bzImage
KVER=$(awk '{ print $1; exit }' "$ROOT/kernel/upstream")

# die <why>: a broken run past the tools' checks fails, never skips.
die() {
	echo "FAIL: $*"
	exit 1
}

[ -f "$KERNEL" ] || die "no $KERNEL (make check-handoff builds it)"
[ -f "$L2KERNEL" ] || die "no $L2KERNEL"
for _p in handoff_drive mkrom; do
	[ -x "$NB/$_p" ] || die "no $NB/$_p (make -C regress nested-handoff)"
done

# L1's tree: the marker, the suite's key, the guest's kernel indexed and
# signed, the VMM, and handoff_drive, which /init names.
rm -rf "$OUT/rd" "$OUT/key"
mkdir -p "$OUT/rd/tree/scripts" "$OUT/rd/tree/kernel/keys" \
    "$OUT/rd/tree/build/kernel" "$OUT/rd/tree/bin" "$OUT/key"
signify -G -n -p "$OUT/key/kernel.pub" -s "$OUT/key/kernel.sec" ||
    die "signify could not make the suite's key"
cp "$ROOT/scripts/kernel-verify.sh" "$OUT/rd/tree/scripts/"
cp "$OUT/key/kernel.pub" "$OUT/rd/tree/kernel/keys/kernel.pub"
K=$OUT/rd/tree/build/kernel
# The guest legs' guest-std: a guest that never ends.
cp "$L2KERNEL" "$K/blob-guest"
printf 'guest-std %s %s blob-guest\n' "$KVER" \
    "$(sha256sum "$K/blob-guest" | cut -d' ' -f1)" > "$K/index"
signify -S -s "$OUT/key/kernel.sec" -m "$K/index" -x "$K/index.sig" ||
    die "signing the index"
rm -f "$OUT/key/kernel.sec"
# The init, built with the test rows (make -C regress nested-handoff).
cp "$NB/handoff_drive" "$OUT/rd/tree/bin/handoff_drive"
"$NB/mkrom" "$OUT/test.rom" 0x1234 0x1111 || die "no test ROM"
cp "$VMM" "$OUT/rd/tree/bin/swm-vmm"
ln -sf tree/bin/handoff_drive "$OUT/rd/init"
chmod -R go-w "$OUT/rd"

# boot <leg> <iommu options> <qemu args...>: L1 with /leg <leg>, its
# console in <leg>.log.
RP=pcie-root-port,x-speed=5,hotplug=off
CARD="bochs-display,vgamem=16M,romfile=$OUT/test.rom"
boot() {
	_leg=$1
	_iommu=$2
	shift 2
	echo "$_leg" > "$OUT/rd/leg"
	(cd "$OUT/rd" && find . -mindepth 1 | sed 's|^\./||' |
	    cpio --quiet -o -H newc -R 0:0) > "$OUT/$_leg.cpio" ||
	    die "cpio could not write L1's initramfs"
	timeout 1800 qemu-system-x86_64 -machine q35,kernel-irqchip=split \
	    -accel kvm -cpu host -m 2G -smp 2 \
	    -device "intel-iommu,$_iommu,caching-mode=on" \
	    -kernel "$KERNEL" -initrd "$OUT/$_leg.cpio" \
	    -display none -serial stdio -monitor none -no-reboot -nic none \
	    -device virtio-vga,addr=0x2 "$@" \
	    < /dev/null 2>&1 | tr -d '\r' > "$OUT/$_leg.log"
	grep -q '^handoffinit: done' "$OUT/$_leg.log" ||
	    tail -20 "$OUT/$_leg.log" | sed 's/^/    /'
}

# disk <name>: a fresh raw disk for the record, and its drive.
disk() {
	dd if=/dev/zero of="$OUT/$1.img" bs=1M count=1 2> /dev/null ||
	    die "no disk"
}
drive() {
	echo "-drive file=$OUT/$1.img,if=virtio,format=raw"
}

disk swmdata
boot first intremap=on $(drive swmdata) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device "$CARD,bus=rp1,addr=0x0"
boot second intremap=on $(drive swmdata) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device "$CARD,bus=rp1,addr=0x0"
disk norom
boot norom intremap=on $(drive norom) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device "$CARD,rombar=0,bus=rp1,addr=0x0"
disk noir
boot noir intremap=off $(drive noir) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device "$CARD,bus=rp1,addr=0x0"
disk ats
boot ats intremap=on,device-iotlb=on $(drive ats) \
    -device "$RP,id=rp2,chassis=2,slot=2,addr=0x5" \
    -device "virtio-gpu-pci,disable-legacy=on,ats=on,x-pcie-flr-init=on,bus=rp2,addr=0x0"
disk unsafe
boot unsafe intremap=on $(drive unsafe) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device "$CARD,bus=rp1,addr=0x0"
cp "$OUT/swmdata.img" "$OUT/guest.img" || die "no guest disk"
boot guest intremap=on $(drive guest) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device "$CARD,bus=rp1,addr=0x0"
boot after intremap=on $(drive guest) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device "$CARD,bus=rp1,addr=0x0"
cp "$OUT/swmdata.img" "$OUT/busy.img" || die "no busy disk"
boot busy intremap=on $(drive busy) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device "$CARD,bus=rp1,addr=0x0"
disk nic
boot nic intremap=on $(drive nic) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -netdev user,id=n0 -device "e1000e,rombar=0,netdev=n0,bus=rp1,addr=0x0"

# hostnic, with HANDOFF_HOSTNIC=dddd:bb:dd.f alone: the host's own NIC,
# alone in its IOMMU group, on vfio-pci for its boot alone and back on
# its own driver after, as root (sudo -n) -- the host has no network
# through it meanwhile -- and the leg's L1 allowed to pin its RAM.
hostnic_back() {
	[ -n "${HN_DRV:-}" ] || return 0
	sudo -n sh -c "echo > $HN/driver_override &&
	    echo $HANDOFF_HOSTNIC > /sys/bus/pci/drivers/vfio-pci/unbind;
	    echo $HANDOFF_HOSTNIC > /sys/bus/pci/drivers_probe" ||
	    echo "test_handoff_boot.sh: $HANDOFF_HOSTNIC NOT given back" >&2
	echo "test_handoff_boot.sh: $HANDOFF_HOSTNIC back on" \
	    "$(basename "$(readlink "$HN/driver")")" >&2
	HN_DRV=
}
if [ -n "${HANDOFF_HOSTNIC:-}" ]; then
	PLAN=$((PLAN + 7))
	HN=/sys/bus/pci/devices/$HANDOFF_HOSTNIC
	HN_GRP=$(basename "$(readlink "$HN/iommu_group")") ||
	    die "$HANDOFF_HOSTNIC: no IOMMU group"
	[ "$(ls "/sys/kernel/iommu_groups/$HN_GRP/devices" | wc -l)" -eq 1 ] ||
	    die "$HANDOFF_HOSTNIC: not alone in group $HN_GRP"
	HN_DRV=$(basename "$(readlink "$HN/driver")")
	trap hostnic_back EXIT
	sudo -n sh -c "modprobe vfio-pci 2>/dev/null;
	    echo vfio-pci > $HN/driver_override &&
	    echo $HANDOFF_HOSTNIC > $HN/driver/unbind &&
	    echo $HANDOFF_HOSTNIC > /sys/bus/pci/drivers_probe &&
	    chown $(id -u) /dev/vfio/$HN_GRP &&
	    prlimit --memlock=unlimited:unlimited --pid $$" ||
	    die "$HANDOFF_HOSTNIC: not put on vfio-pci"
	disk hostnic
	# The vIOMMU's address width no wider than the host IOMMU's (39 on
	# a Rocket Lake's): qemu refuses a vfio-pci device under a wider one.
	boot hostnic intremap=on,aw-bits=39 $(drive hostnic) \
	    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
	    -device "vfio-pci,host=$HANDOFF_HOSTNIC,rombar=0,bus=rp1,addr=0x0"
	hostnic_back
fi

has "$OUT/first.log" "gpu: $GPU gate not proven; reset not proven: bus only" \
    "first: the card held; check 5 \"bus only\" at boot"
has "$OUT/first.log" "hand-off: taken: " "first: taken"
has "$OUT/first.log" "hot reset: 1 devices, the card alone" \
    "first: the hot-reset probe reaches the card alone"
has "$OUT/first.log" "rom: card, " "first: its ROM read from the card"
has "$OUT/first.log" "the ROM: no recorded ROM" "first: no record"
if [ "$(grep -c '^handoffinit: alert #08050001 ' "$OUT/first.log")" -eq 1 ]
then
	pass "first: its alert, once"
else
	fail "first: its alert, once" "$(grep -c '^handoffinit: alert #08050001 ' \
	    "$OUT/first.log") lines"
fi
has "$OUT/first.log" "handoffinit: approve $GPU: 0" \
    "first: approved, as F9's y approves it"
has "$OUT/first.log" "handoffinit: record written" \
    "first: its record sealed and written"
has "$OUT/first.log" "ready: the monitor holds its container and group" \
    "first: the cycle after the approval: the record found, ready"
has "$OUT/first.log" "handoffinit: gpu $GPU hand 5 why 0 " "first: \" ready\" \
    at the end"
has "$OUT/first.log" "proven 0x028 refused 0x000" "first: checks 3 and 5 proven"
SHA1=$(sed -n 's/.*hand-off: probed: .*rom: card, [0-9]* bytes, [0-9]* watched, \([0-9a-f]\{16\}\);.*/\1/p' \
    "$OUT/first.log" | head -1)

has "$OUT/second.log" "handoffinit: record read" \
    "second: the record across the boot"
has "$OUT/second.log" "the ROM: approved" "second: the probe matches"
has "$OUT/second.log" "ready: the monitor holds its container and group" \
    "second: ready"
has "$OUT/second.log" "handoffinit: gpu $GPU hand 5 why 0 " "second: \" \
    ready\" kept"
SHA2=$(sed -n 's/.*hand-off: probed: .*watched, \([0-9a-f]\{16\}\);.*/\1/p' \
    "$OUT/second.log" | head -1)
if [ -n "$SHA1" ] && [ "$SHA1" = "$SHA2" ]; then
	pass "the same digest over two boots"
else
	fail "the same digest over two boots" "${SHA1:-none} ${SHA2:-none}"
fi

has "$OUT/norom.log" "rom: no ROM image" "norom: rombar=0: \"no ROM image\""
has "$OUT/norom.log" "handoffinit: gpu $GPU hand 7 why 1 " \
    "norom: held, no record of none"

has "$OUT/noir.log" "3: interrupts not fenced" \
    "noir: no remapping: check 3 fails at boot"
has "$OUT/noir.log" "handoffinit: boot alert #08010003" "noir: its alert"
hasnt "$OUT/noir.log" "hand-off: taken: " "noir: never taken"

has "$OUT/ats.log" "8: ATS capable; root port $ATSRP" \
    "ats: check 8 fails at boot, its root port in the line"
has "$OUT/ats.log" "handoffinit: boot alert #08010008" "ats: its alert"
hasnt "$OUT/ats.log" "hand-off: taken: " "ats: never taken"
hasnt "$OUT/ats.log" "reset not proven" "ats: check 5 passes by FLR"

has "$OUT/unsafe.log" "allow_unsafe_interrupts Y written" \
    "unsafe: written after boot"
has "$OUT/unsafe.log" "the gate before the take: 3: " \
    "unsafe: check 3 fails at the gate before the take"
hasnt "$OUT/unsafe.log" "hand-off: taken: " "unsafe: never taken"

has "$OUT/guest.log" "handoffinit: guest named $GPU; net -1 gfx -1" \
    "guest: the ready GPU named for a guest, for no other role"
has "$OUT/guest.log" "handoffinit: guest gate fails 0x000" \
    "guest: the gate again at its start, vfio-pci expected: passed"
has "$OUT/guest.log" "handoffinit: guest given $GPU" "guest: given"
has "$OUT/guest.log" "handoffinit: note written work" \
    "guest: its note, the guest's name"
if sed -n '/^handoffinit: guest launched/,/^handoffinit: guest ended/p' \
    "$OUT/guest.log" | grep -qF "vfio: KVM's VFIO device has the group"; then
	pass "guest: its VMM attaches the card on the given descriptors"
else
	fail "guest: its VMM attaches the card on the given descriptors" \
	    "no attach between the guest's launch and its end"
fi
has "$OUT/guest.log" "handoffinit: guest ended " "guest: it ends, reaped"
has "$OUT/guest.log" "the hold after work" "guest: the hold after it"
has "$OUT/guest.log" "reset_subordinate <- 1" "guest: the bus reset (no FLR)"
has "$OUT/guest.log" "$GPU errors " "guest: the card's error bits read"
has "$OUT/guest.log" "handoffinit: gpu $GPU hand 7 why 17 " \
    "guest: held as used for the rest of the boot"
if [ "$(grep -c 'hand-off: taken: ' "$OUT/guest.log")" -eq 1 ]; then
	pass "guest: never taken again after its guest"
else
	fail "guest: never taken again after its guest" "$(grep -c \
	    'hand-off: taken: ' "$OUT/guest.log") takes"
fi
hasnt "$OUT/guest.log" "handoffinit: note removed" \
    "guest: its note kept this boot"

has "$OUT/after.log" "handoffinit: note read" \
    "after: the guest's note kept on the disk"
has "$OUT/after.log" "the ROM: approved" "after: the next boot's probe matches"
has "$OUT/after.log" "handoffinit: note removed" "after: its note removed"
has "$OUT/after.log" "handoffinit: gpu $GPU hand 5 why 0 " "after: \"ready\""

has "$OUT/busy.log" "busy: a descriptor lives" \
    "busy: the hold finds the group open"
has "$OUT/busy.log" "handoffinit: gpu $GPU hand 7 why 15 " \
    "busy: held, \"a descriptor outlives its VM\""
has "$OUT/busy.log" "handoffinit: alert #08050009 " "busy: its alert"

has "$OUT/nic.log" "gpu: $GPU row 'test: e1000e': VFIO allowed" \
    "nic: in the box, the network test row"
has "$OUT/nic.log" "gpu: $GPU held" "nic: its group held, all NIC"
has "$OUT/nic.log" "handoffinit: nic named $GPU; guest -1" \
    "nic: named for the net VM, never a guest"
has "$OUT/nic.log" "handoffinit: nic given $GPU" "nic: given"
if sed -n '/^handoffinit: guest launched/,/^handoffinit: guest ended/p' \
    "$OUT/nic.log" | grep -qF "vfio: KVM's VFIO device has the group"; then
	pass "nic: its VMM attaches the NIC on the given descriptors"
else
	fail "nic: its VMM attaches the NIC on the given descriptors" \
	    "no attach between the launch and its end"
fi
has "$OUT/nic.log" "the hold after its guest: to check again" \
    "nic: to check again after its VM, never used for the boot"
# Three takes: held for its approval, approved, and again after its VM.
if [ "$(grep -c 'hand-off: taken: ' "$OUT/nic.log")" -eq 3 ]; then
	pass "nic: taken again after its VM"
else
	fail "nic: taken again after its VM" "$(grep -c \
	    'hand-off: taken: ' "$OUT/nic.log") takes"
fi
has "$OUT/nic.log" "handoffinit: gpu $GPU hand 5 why 0 " \
    "nic: \"ready\" again for the next trunk"

if [ -n "${HANDOFF_HOSTNIC:-}" ]; then
	has "$OUT/hostnic.log" "gpu: $GPU row 'Realtek RTL8111/8168, PCIe (r8169)': VFIO allowed" \
	    "hostnic: in the box, its shipped row"
	has "$OUT/hostnic.log" "gpu: $GPU held" "hostnic: its group held"
	has "$OUT/hostnic.log" "handoffinit: nic named $GPU; guest -1" \
	    "hostnic: named for the net VM"
	has "$OUT/hostnic.log" "handoffinit: nic given $GPU" "hostnic: given"
	has "$OUT/hostnic.log" "vfio: KVM's VFIO device has the group" \
	    "hostnic: its VMM attaches it"
	has "$OUT/hostnic.log" "the hold after its guest: to check again" \
	    "hostnic: to check again after its VM"
	has "$OUT/hostnic.log" "handoffinit: gpu $GPU hand 5 why 0 " \
	    "hostnic: \"ready\" again"
fi

tally_done
