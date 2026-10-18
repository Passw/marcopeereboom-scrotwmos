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

#
# test_vm_pci.sh -- the VM's PCI bus under a real guest kernel and KVM
# (doc/design-vm-pci.md).  The guest-std blob boots with an
# initramfs of one program, regress/pci_client.c as /init, two vcpus and
# a disk; the client says what the guest's kernel made of the bus.
#
#   1. The test build (make vmm VMM_PCI_TEST=1): 0000:00:01.0 is
#      1af4:1044, class 0x00ff00 in the kernel's log, its driver
#      virtio-pci, and no other function is on the bus; its BARs where
#      the VMM placed them, 16 KiB at the 32-bit window's base and 4 KiB
#      after; /proc/interrupts names two
#      PCI-MSIX vectors of it; a read of 1 MiB from /dev/hwrng completes
#      and the queue's vector count rises; after those route commits, a
#      read from the virtio-mmio disk completes and its IO-APIC line's
#      count rises.  The guest's log as check-kernel's: the root
#      bridge, bus 0's ECAM and the PNP0C02 resource, no PCI error line,
#      and the one function the kernel found is 00:01.0.  The VMM says
#      its filter has the route rule, refuses nothing on the bus, and
#      the guest powers off clean.
#   2. The same under the census build of the test build (VMM_CENSUS=1
#      too): it says it is the census, the leg passes, and the kernel's
#      log has no seccomp audit line of it: no call off the list.  The
#      log is root's where dmesg is restricted; that assert then skips,
#      and leg 1, whose filter kills a call off the list, is the proof.
#   3. The shipped binary: the guest's bus 0 is empty, the kernel names
#      no function and no PCI error, the VMM says no route rule (its
#      filter has none: pci_msix, test_pci's filter leg), and the guest
#      reads its disk and powers off clean.  Its console is hvc0, the
#      kernel being the tree's blob (-B), and the kernel's last line
#      on it is "reboot: Power down", the last the guest says
#      (kernel/patches/0005: the device is kept at power-off).
#   4. The same kernel and client under QEMU -M microvm,pcie=on,acpi=on
#      with -device virtio-rng-pci, modern only, at 01.0: the same
#      function line and class, two PCI-MSIX vectors, the 1 MiB read; a
#      reference that the client reads the bus right.  Skipped without QEMU.
#
# Needs /dev/kvm, cpio, pci_client and the guest-std blob (make kernel).
#
# usage: test_vm_pci.sh test-vmm census-vmm

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=24

[ $# -eq 2 ] || { echo "usage: test_vm_pci.sh test-vmm census-vmm" >&2;
    exit 1; }
TVMM=$1
CVMM=$2
VMM="$ROOT/build/vmm/swm-vmm"
CLIENT="$ROOT/build/regress/pci_client"
FN="pci_client: function 0000:00:01.0 1af4:1044 driver virtio-pci"
BARS="pci_client: 0000:00:01.0 BAR 0 0xe1000000-0xe1003fff BAR 2"
BARS="$BARS 0xe1004000-0xe1004fff"
MSIX="pci_client: 0000:00:01.0 2 PCI-MSIX vectors"
CLASS="pci 0000:00:01.0: [1af4:1044] type 00 class 0x00ff00"
ROUTES="seccomp: KVM_SET_GSI_ROUTING allowed, for MSI-X"
ERRS='No config space access function found|does not support PCI'
ERRS="$ERRS|not using ECAM|\\[Firmware Bug\\]"
FUNC='pci 0000:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: \['
ECAM='ECAM [mem 0xe0000000-0xe00fffff] (base 0xe0000000) for domain'
ECAM="$ECAM 0000 [bus 00-00]"

echo "=== VM PCI bus tests ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
for v in "$VMM" "$TVMM" "$CVMM"; do
	[ -x "$v" ] || skip "no $v (make vmm; check-vm builds the test builds)"
done
[ -x "$CLIENT" ] || skip "no pci_client"
command -v cpio > /dev/null 2>&1 || skip "no cpio (the client's initramfs)"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] ||
    skip "no guest-std blob in the index (make kernel)"
[ "$ROOT/kernel/guest-std.fragment" -nt \
    "$ROOT/build/kernel/.indexed-guest-std" ] &&
    skip "the blob is older than kernel/guest-std.fragment (make kernel)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmpci.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

mkdir "$WORK/rd"
cp "$CLIENT" "$WORK/rd/init"
(cd "$WORK/rd" && echo init | cpio --quiet -o -H newc -R 0:0) \
    > "$WORK/client.cpio" || skip "cpio could not write the initramfs"
KSUM=$(sha256sum "$BLOBFILE" | cut -d' ' -f1)
ISUM=$(sha256sum "$WORK/client.cpio" | cut -d' ' -f1)
dd if=/dev/zero of="$WORK/disk" bs=1M count=1 2> /dev/null

# boot <name> <vmm>: the blob and the client under that VMM, two vcpus
# and the disk; the guest's console in <name>.out, the VMM's own words
# in <name>.err, its exit code in <name>.rc.
boot() {
	timeout 120 "$2" -k 8 -B -K "$KSUM" -i 7 -I "$ISUM" -b 6 -c 2 -t 60 \
	    8< "$BLOBFILE" 7< "$WORK/client.cpio" 6<> "$WORK/disk" \
	    < /dev/null > "$WORK/$1.out" 2> "$WORK/$1.err"
	echo $? > "$WORK/$1.rc"
	tr -d '\r' < "$WORK/$1.out" > "$WORK/$1.t" && mv "$WORK/$1.t" \
	    "$WORK/$1.out"
}

# has <log> <fixed string> <what>
has() {
	if grep -qF -- "$2" "$1"; then
		pass "$3"
	else
		fail "$3" "no \"$2\" in $(basename "$1")"
		tail -15 "$1" | sed 's/^/    /'
	fi
}

# rose <log> <sed pattern with two counts> <what>: the second above the
# first.
rose() {
	set -- "$1" "$(sed -n "s/^.*$2\$/\\1 \\2/p" "$1" | head -1)" "$3"
	_a=${2% *}
	_b=${2#* }
	if [ -n "$2" ] && [ "$_b" -gt "$_a" ]; then
		pass "$3"
	else
		fail "$3" "counts '${2:-none}'"
		grep 'pci_client' "$1" | sed 's/^/    /'
	fi
}

N='\([0-9]*\)'
RNG="pci_client: hwrng virtio_rng.0 1048576 bytes, vector $N to $N"
VDA="pci_client: vda 4096 bytes, line 6 $N to $N"

# 1. The test build.
boot test "$TVMM"
L="$WORK/test.out"
has "$L" "$FN" "test build: 00:01.0 is 1af4:1044, bound by virtio-pci"
if [ "$(grep -c 'pci_client: function ' "$L")" -eq 1 ]; then
	pass "test build: no other function on the bus"
else
	fail "test build: no other function on the bus" \
	    "$(grep 'pci_client: function ' "$L")"
fi
has "$L" "$BARS" "test build: its BARs where the VMM placed them"
has "$L" "$CLASS" "test build: the kernel reads class 0x00ff00, as QEMU's"
has "$L" "$MSIX" "test build: two PCI-MSIX vectors"
rose "$L" "$RNG" "test build: 1 MiB from /dev/hwrng, its vector's count rose"
rose "$L" "$VDA" \
    "test build: then the virtio-mmio disk read, its IO-APIC line rose"
if grep -q 'ACPI: PCI Root Bridge \[PCI0\] (domain 0000 \[bus 00\])' "$L" &&
    grep -qF "$ECAM" "$L"; then
	pass "test build: the PCI0 root bridge and bus 0's ECAM"
else
	fail "test build: the PCI0 root bridge and bus 0's ECAM"
fi
if grep -qE 'acpi PNP0C02:[0-9a-f]+: Reserved \[mem 0xe0000000-0xe00fffff\]' \
    "$L"; then
	pass "test build: the PNP0C02 resource reserves the ECAM"
else
	fail "test build: the PNP0C02 resource reserves the ECAM"
fi
if grep -qE "$ERRS" "$L" || grep -E "$FUNC" "$L" |
    grep -qv 'pci 0000:00:01\.0: \[1af4:1044\]'; then
	fail "test build: no PCI error line, the kernel found 00:01.0 alone" \
	    "$(grep -aE "$ERRS|pci 0000:" "$L" | head -5)"
else
	pass "test build: no PCI error line, the kernel found 00:01.0 alone"
fi
has "$WORK/test.err" "$ROUTES" "test build: its filter has the route rule"
if grep -q 'pci: 00:\|pci: .* refused' "$WORK/test.err"; then
	fail "test build: the bus refused nothing" \
	    "$(grep 'pci: ' "$WORK/test.err")"
else
	pass "test build: the bus refused nothing"
fi
if [ "$(cat "$WORK/test.rc")" = 0 ] && grep -qF "pci_client: done" "$L"; then
	pass "test build: the guest powered off clean"
else
	fail "test build: the guest powered off clean" \
	    "exit $(cat "$WORK/test.rc"); $(tail -3 "$WORK/test.err")"
fi

# 2. The census build.  dmesg's audit lines (type=1326, SECCOMP_RET_LOG)
# counted before and after: a new one of swm-vmm is a call off the list.
AUDIT='type=1326.*comm="swm-vmm"'
DM=1
A0=0
if dmesg > /dev/null 2>&1; then
	DM=0
	A0=$(dmesg | grep -c "$AUDIT")
fi
boot census "$CVMM"
L="$WORK/census.out"
has "$WORK/census.err" "seccomp: census build" \
    "census: the census build of the test build"
if grep -qF "$FN" "$L" && grep -qF "$MSIX" "$L" &&
    grep -q "pci_client: hwrng virtio_rng.0 1048576 bytes" "$L" &&
    grep -q "pci_client: vda 4096 bytes" "$L" &&
    [ "$(cat "$WORK/census.rc")" = 0 ]; then
	pass "census: the leg passes under it"
else
	fail "census: the leg passes under it" \
	    "exit $(cat "$WORK/census.rc")"
	grep 'pci_client' "$L" | sed 's/^/    /'
fi
if [ "$DM" -ne 0 ]; then
	skip_note "census: dmesg is root's here; leg 1's filter is the proof" 1
elif [ "$(dmesg | grep -c "$AUDIT")" -eq "$A0" ]; then
	pass "census: no call off the list"
else
	fail "census: no call off the list" \
	    "$(dmesg | grep "$AUDIT" | tail -5)"
fi

# 3. The shipped binary.
boot shipped "$VMM"
L="$WORK/shipped.out"
has "$L" "pci_client: bus 0 empty" "shipped: the guest's bus 0 is empty"
if grep -q 'ACPI: PCI Root Bridge \[PCI0\]' "$L" &&
    ! grep -qE "$ERRS|$FUNC" "$L"; then
	pass "shipped: the root bridge, no function and no PCI error line"
else
	fail "shipped: the root bridge, no function and no PCI error line" \
	    "$(grep -aE "$ERRS|pci 0000:|Root Bridge" "$L" | head -5)"
fi
if ! grep -qF "$ROUTES" "$WORK/shipped.err" &&
    grep -q "pci_client: vda 4096 bytes" "$L" &&
    [ "$(cat "$WORK/shipped.rc")" = 0 ]; then
	pass "shipped: no route rule; the disk read, the guest powered off"
else
	fail "shipped: no route rule; the disk read, the guest powered off" \
	    "exit $(cat "$WORK/shipped.rc");
	    $(grep seccomp "$WORK/shipped.err")"
fi
# The guest's last line, on hvc0, the kernel's own: a device reset at
# shutdown would have lost it (kernel/patches/0005).
OFF='^vmm [0-9]*| \[ *[0-9.]*\] reboot: Power down$'
W="shipped: hvc0, and \"reboot: Power down\" is the guest's last line"
if grep -q '^swm-vmm: cmdline: console=hvc0 ' "$WORK/shipped.err" &&
    tail -n 1 "$L" | grep -q "$OFF"; then
	pass "$W"
else
	fail "$W" \
	    "$(grep cmdline "$WORK/shipped.err"); last: $(tail -n 1 "$L")"
fi

# 4. The same kernel and client on QEMU's device.
if command -v qemu-system-x86_64 > /dev/null 2>&1; then
	timeout 120 qemu-system-x86_64 -M microvm,pcie=on,acpi=on \
	    -accel kvm -cpu host -m 512M -smp 2 -kernel "$BLOBFILE" \
	    -initrd "$WORK/client.cpio" -append "console=ttyS0 panic=-1" \
	    -device virtio-rng-pci,disable-legacy=on,addr=01.0 \
	    -display none -serial stdio -monitor none -no-reboot -nic none \
	    < /dev/null 2>&1 | tr -d '\r' > "$WORK/qemu.log"
	has "$WORK/qemu.log" "$FN" "QEMU: the same function line"
	has "$WORK/qemu.log" "$CLASS" "QEMU: the same class, 0x00ff00"
	has "$WORK/qemu.log" "$MSIX" "QEMU: two PCI-MSIX vectors"
	rose "$WORK/qemu.log" "$RNG" \
	    "QEMU: 1 MiB from /dev/hwrng, its vector's count rose"
else
	skip_note "no qemu-system-x86_64" 4
fi

tally_done
