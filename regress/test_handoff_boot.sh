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
# test_handoff_boot.sh -- the GPU hand-off's probe in nested QEMU (make
# check-handoff; doc/design-gpu-handoff.md, "Tests": the probe legs).
# L1 is QEMU q35 with an emulated Intel IOMMU, interrupt remapping on,
# and our host kernel's config; its /init is regress/handoff_drive.c,
# linked with the test build's GPU rows (gpu.c, GPU_TEST_ROWS), which
# give a bochs-display and a virtio-gpu-pci whole.  The display GPU is a
# virtio-vga.  The card is a bochs-display behind its own root port with
# hot-plug off, its ROM one the suite makes (romfile=); it has no FLR,
# so check 5 is "bus only" at boot.  The scrub image is the scrub
# flavor with swm-scrub's test build, whose test backend takes the
# card's framebuffer as its "VRAM", signed with a key the suite makes.
# The record lives on a raw disk across L1's boots; the test init alone
# writes it, sealed with a test master.  The boots:
#
#   first: the card held, the gate "bus only", taken, probed (the
#      hot-reset probe proves check 5; the ROM read and digested), no
#      record: held "no recorded ROM", its alert; the test init records
#      the probe's reading;
#   second: the record read; the first probe matches it; the scrub on
#      the probe's descriptors, clean; the second probe the same digest;
#      "ready"; the digest the first boot's;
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
#      the tree's guest-std (the scrub image here, which waits for a
#      bus that sends nothing), its VFIO device attached, killed; the
#      hold (the bus reset, the error bits, pci-stub); the full cycle
#      again, its first probe removing the note; "ready" again;
#   busy: the guest's, the init keeping a copy of the group: the hold
#      finds a descriptor alive, no reset, held, its alert.
#
# Needs QEMU, nested KVM, cpio, signify and swm-vmm.  make check-handoff
# builds first what it boots (the top Makefile's nested builds): L1's
# kernel, the scrub image, handoff_drive and mkrom; two kernels,
# minutes.  Not in check-all.  Runs on a test box, with the owner
# told first.
#
# usage: sh regress/test_handoff_boot.sh <nested dir> <out dir>
#     <build dir>
#     <nested dir> holds L1's kernel (l1/) and the scrub image
#     (blob-report).
#

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=44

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
L2KERNEL=$NEST/blob-report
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

# L1's tree: the marker, the suite's key, the scrub image indexed and
# signed, the VMM, and handoff_drive, which /init names.
rm -rf "$OUT/rd" "$OUT/key"
mkdir -p "$OUT/rd/tree/scripts" "$OUT/rd/tree/kernel/keys" \
    "$OUT/rd/tree/build/kernel" "$OUT/rd/tree/bin" "$OUT/key"
signify -G -n -p "$OUT/key/kernel.pub" -s "$OUT/key/kernel.sec" ||
    die "signify could not make the suite's key"
cp "$ROOT/scripts/kernel-verify.sh" "$OUT/rd/tree/scripts/"
cp "$OUT/key/kernel.pub" "$OUT/rd/tree/kernel/keys/kernel.pub"
K=$OUT/rd/tree/build/kernel
cp "$L2KERNEL" "$K/blob-scrub"
printf 'scrub %s %s blob-scrub\n' "$KVER" \
    "$(sha256sum "$K/blob-scrub" | cut -d' ' -f1)" > "$K/index"
# The guest legs' guest-std: the same image, a guest that never ends.
cp "$L2KERNEL" "$K/blob-guest"
printf 'guest-std %s %s blob-guest\n' "$KVER" \
    "$(sha256sum "$K/blob-guest" | cut -d' ' -f1)" >> "$K/index"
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

# has <leg> <fixed string> <what>; hasnt the same, absent.
has() {
	if grep -qF -- "$2" "$OUT/$1.log"; then
		pass "$3"
	else
		fail "$3" "no \"$2\" in $1's log"
	fi
}
hasnt() {
	if grep -qF -- "$2" "$OUT/$1.log"; then
		fail "$3" "$(grep -F -- "$2" "$OUT/$1.log" | head -2)"
	else
		pass "$3"
	fi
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
cp "$OUT/swmdata.img" "$OUT/busy.img" || die "no busy disk"
boot busy intremap=on $(drive busy) \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device "$CARD,bus=rp1,addr=0x0"

has first "gpu: $GPU gate not proven; reset not proven: bus only" \
    "first: the card held; check 5 \"bus only\" at boot"
has first "scrub: taken: " "first: taken"
has first "hot reset: 1 devices, the card alone" \
    "first: the hot-reset probe reaches the card alone"
has first "rom: card, " "first: its ROM read from the card"
has first "the ROM: no recorded ROM" "first: no record"
if [ "$(grep -c '^handoffinit: alert #08050001 ' "$OUT/first.log")" -eq 1 ]
then
	pass "first: its alert, once"
else
	fail "first: its alert, once" "$(grep -c '^handoffinit: alert #08050001 ' \
	    "$OUT/first.log") lines"
fi
has first "handoffinit: record written" "first: the test world records it"
has first "handoffinit: gpu $GPU hand 7 why 1 " \
    "first: held, \"no recorded ROM\""
has first "proven 0x028 refused 0x000" "first: checks 3 and 5 proven"
SHA1=$(sed -n 's/.*scrub: probed: .*rom: card, [0-9]* bytes, [0-9]* watched, \([0-9a-f]\{16\}\);.*/\1/p' \
    "$OUT/first.log" | head -1)

has second "handoffinit: record read" "second: the record across the boot"
has second "the ROM: approved" "second: the first probe matches"
has second "scrub: clean; " "second: scrubbed clean on its descriptors"
has second "scrub: probed again: " "second: the second probe"
has second "ready: the monitor holds its container and group" \
    "second: ready"
has second "handoffinit: gpu $GPU hand 5 why 0 " "second: \"ready\" kept"
SHA2=$(sed -n 's/.*scrub: probed: .*watched, \([0-9a-f]\{16\}\);.*/\1/p' \
    "$OUT/second.log" | head -1)
SHA3=$(sed -n 's/.*scrub: probed again: .*watched, \([0-9a-f]\{16\}\);.*/\1/p' \
    "$OUT/second.log" | head -1)
if [ -n "$SHA1" ] && [ "$SHA1" = "$SHA2" ] && [ "$SHA2" = "$SHA3" ]; then
	pass "the same digest over two boots and both probes of a cycle"
else
	fail "the same digest over two boots and both probes of a cycle" \
	    "${SHA1:-none} ${SHA2:-none} ${SHA3:-none}"
fi

has norom "rom: no ROM image" "norom: rombar=0: \"no ROM image\""
has norom "handoffinit: gpu $GPU hand 7 why 1 " \
    "norom: held, no record of none"

has noir "3: interrupts not fenced" "noir: no remapping: check 3 fails at boot"
has noir "handoffinit: boot alert #08010003" "noir: its alert"
hasnt noir "scrub: taken: " "noir: never taken"

has ats "8: ATS capable; root port $ATSRP" \
    "ats: check 8 fails at boot, its root port in the line"
has ats "handoffinit: boot alert #08010008" "ats: its alert"
hasnt ats "scrub: taken: " "ats: never taken"
hasnt ats "reset not proven" "ats: check 5 passes by FLR"

has unsafe "allow_unsafe_interrupts Y written" "unsafe: written after boot"
has unsafe "the gate before the take: 3: " \
    "unsafe: check 3 fails at the gate before the take"
hasnt unsafe "scrub: taken: " "unsafe: never taken"

has guest "handoffinit: guest named $GPU; net -1 scrub -1 gfx -1" \
    "guest: the ready GPU named for a guest, for no other role"
has guest "handoffinit: guest gate fails 0x000" \
    "guest: the gate again at its start, vfio-pci expected: passed"
has guest "handoffinit: guest given $GPU" "guest: given"
has guest "handoffinit: note written work" "guest: its note, the guest's name"
if sed -n '/^handoffinit: guest launched/,/^handoffinit: guest ended/p' \
    "$OUT/guest.log" | grep -qF "vfio: KVM's VFIO device has the group"; then
	pass "guest: its VMM attaches the card on the given descriptors"
else
	fail "guest: its VMM attaches the card on the given descriptors" \
	    "no attach between the guest's launch and its end"
fi
has guest "handoffinit: guest ended " "guest: it ends, reaped"
has guest "the hold after work" "guest: the hold after it"
has guest "reset_subordinate <- 1" "guest: the bus reset (no FLR)"
has guest "$GPU errors " "guest: the card's error bits read"
has guest "held again after work" "guest: held on pci-stub, to check"
has guest "handoffinit: note removed" \
    "guest: the next first probe matches: its note removed"
if [ "$(grep -c 'ready: the monitor holds its container and group' \
    "$OUT/guest.log")" -eq 2 ]; then
	pass "guest: the full cycle again: ready twice"
else
	fail "guest: the full cycle again: ready twice" "$(grep -c \
	    'ready: the monitor holds' "$OUT/guest.log") times"
fi
has guest "handoffinit: gpu $GPU hand 5 why 0 " "guest: \"ready\" at the end"

has busy "busy: a descriptor lives" "busy: the hold finds the group open"
has busy "handoffinit: gpu $GPU hand 7 why 15 " \
    "busy: held, \"a descriptor outlives its VM\""
has busy "handoffinit: alert #08050009 " "busy: its alert"

tally_done
