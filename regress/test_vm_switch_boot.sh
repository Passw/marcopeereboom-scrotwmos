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
# test_vm_switch_boot.sh -- check-vm-switch in nested QEMU.  The net VM
# takes its uplink whole, a PCI NIC through VFIO, from the box the dom0
# holds as PID 1, so the suite runs in a box of its own, L1: QEMU q35 with an
# emulated Intel IOMMU, the host's config (check-handoff's L1 kernel), and the
# build host's own tree, read-only over 9p, its build directory writable
# (vmsw_l1).  L1's devices:
#   the uplink: qemu's e1000e (the TEST release's row, GPU_TEST_NIC),
#     alone in its group behind a root port of its own, at the suite's
#     pinned MAC: the dom0 holds it and the net VM takes it whole;
#   the servers' end: a virtio-net behind a PCI bridge with a virtio-rng,
#     its group shared, so the dom0 holds none of it (net_hold_groups)
#     and L1 drives it: the suite moves it into the servers' netns;
#   both on one QEMU hub, the wire between them, with a third port of no
#     device, so the hub always takes a frame, as a switch does, and the
#     servers' NIC never stalls while the e1000e has no driver yet.
#   a scratch disk, sparse, XFS, the suite's volumes': 9p has no
#     fallocate.
#   QEMU's own monitor (QMP), on a virtio-serial port, org.scrotwmos.qmp:
#     the suite takes the uplink's carrier down and up with set_link, on
#     the e1000e's hub port ("up"), as a cable pulled and put back.
# test_vm_switch runs in L1 as root (vmsw_l1.sh); its logs are kept in
# the build directory as before.  Needs QEMU, nested KVM, cpio and sudo
# -n (QEMU's 9p passes ownership through as root).  Not in check-all.
# NICS=3 (check-vm-switch-nics): two more e1000e, each behind a root
# port of its own: a second uplink on the hub, and a broken one, its MAC
# a multicast one, which its driver in the net VM refuses; test_vm_switch
# then runs its run6 alone.
#
# usage: sh regress/test_vm_switch_boot.sh <L1 kernel> <build dir>
#     <swm-wl> <swm-vmm> <rootfs>
set -u
[ $# -eq 5 ] || { echo "usage: test_vm_switch_boot.sh <L1 kernel>" \
    "<build dir> <swm-wl> <swm-vmm> <rootfs>" >&2; exit 1; }
KERNEL=$1
BUILD=$(cd "$2" && pwd) || exit 1
REGRESS=$(cd "$(dirname "$0")" && pwd)
die() {
	echo "test_vm_switch_boot: $*" >&2
	exit 1
}
for _f in "$KERNEL" "$BUILD/regress/nested/vmsw_l1" \
    "$BUILD/regress/test_vm_switch" "$3" "$4"; do
	[ -e "$_f" ] || die "missing $_f"
done
[ -d "$5" ] || die "no rootfs at $5"
command -v qemu-system-x86_64 > /dev/null 2>&1 || die "no qemu-system-x86_64"
[ -w /dev/kvm ] || die "no /dev/kvm"
[ "$(cat /sys/module/kvm_intel/parameters/nested 2>/dev/null)" = Y ] ||
    die "no nested KVM (kvm_intel nested=Y)"
W=$(mktemp -d "${TMPDIR:-/tmp}/vmsw-boot.XXXXXX") || die "no work dir"
trap 'rm -rf "$W"' EXIT INT TERM HUP
mkdir "$W/rd" "$W/rd/dev" "$W/rd/proc" "$W/rd/sys"
cp "$BUILD/regress/nested/vmsw_l1" "$W/rd/init" || die "no init"
printf '%s\n' "$BUILD" "$REGRESS/vmsw_l1.sh" "$BUILD/regress/test_vm_switch" \
    "$(realpath "$3")" "$(realpath "$4")" "$(realpath "$5")" \
    "$(id -u)" "$(id -g)" "$(id -un)" > "$W/rd/cmd"
(cd "$W/rd" && find . -mindepth 1 | sed 's|^\./||' |
    cpio --quiet -o -H newc -R 0:0) > "$W/l1.cpio" || die "no initramfs"
# The scratch disk the suite stages its tree and makes its volumes on
# (vmsw_l1.sh, /scratch), sparse, XFS, on this host's /var/tmp.
SCRATCH=$(mktemp /var/tmp/vmsw-scratch.XXXXXX) || die "no scratch disk"
trap 'rm -rf "$W" "$SCRATCH"' EXIT INT TERM HUP
truncate -s 24G "$SCRATCH" && mkfs.xfs -q -f "$SCRATCH" ||
    die "the scratch disk not made"
LOG="$BUILD/regress/vmsw-l1.log"
RP=pcie-root-port,x-speed=5,hotplug=off
MORE=
case ${NICS:-1} in
1) ;;
3) MORE="-netdev hubport,id=up2,hubid=0 -netdev hubport,id=up3,hubid=0
    -device $RP,id=rp2,chassis=3,slot=2,addr=0x6
    -device e1000e,rombar=0,romfile=,netdev=up2,mac=52:54:00:3a:00:03,bus=rp2,addr=0x0
    -device $RP,id=rp3,chassis=4,slot=3,addr=0x7
    -device e1000e,rombar=0,romfile=,netdev=up3,mac=03:54:00:3a:00:04,bus=rp3,addr=0x0" ;;
*) die "NICS is 1 or 3" ;;
esac
echo "=== test_vm_switch in L1; its console in $LOG ==="
timeout 7200 sudo -n qemu-system-x86_64 -machine q35,kernel-irqchip=split \
    -accel kvm -cpu host -m 12G -smp 8 \
    -device intel-iommu,intremap=on,caching-mode=on \
    -kernel "$KERNEL" -initrd "$W/l1.cpio" \
    -display none -serial stdio -monitor none -no-reboot -nic none \
    -device virtio-vga,addr=0x2 \
    -virtfs local,path=/,mount_tag=host,security_model=passthrough,readonly=on \
    -virtfs "local,path=$BUILD,mount_tag=build,security_model=passthrough" \
    -netdev hubport,id=up,hubid=0 -netdev hubport,id=srv,hubid=0 \
    -netdev hubport,id=sink,hubid=0 \
    -device "$RP,id=rp1,chassis=1,slot=1,addr=0x4" \
    -device e1000e,rombar=0,netdev=up,mac=52:54:00:3a:00:01,bus=rp1,addr=0x0 \
    -device pci-bridge,id=br1,chassis_nr=2,addr=0x5 \
    -device virtio-net-pci,netdev=srv,mac=52:54:00:3a:00:02,bus=br1,addr=0x1 \
    -device virtio-rng-pci,bus=br1,addr=0x2 \
    $MORE \
    -drive "file=$SCRATCH,if=virtio,format=raw" \
    -chardev "socket,id=qmps,path=$W/qmp.sock,server=on,wait=off" \
    -mon chardev=qmps,mode=control \
    -device virtio-serial-pci,id=vser \
    -chardev "socket,id=qmpc,path=$W/qmp.sock" \
    -device virtserialport,bus=vser.0,chardev=qmpc,name=org.scrotwmos.qmp \
    < /dev/null 2>&1 | tr -d '\r' > "$LOG"
grep -a '^vmsw_l1: rc=' "$LOG" | tail -1
grep -aq '^vmsw_l1: rc=0$' "$LOG"
