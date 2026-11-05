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
# vmsw_l1.sh -- check-vm-switch inside L1 (test_vm_switch_boot.sh), run by
# vmsw_l1 on the build host's tree.  L1 is a box of its own: its _swm
# user, the dom0 compositor's, in a passwd and group of L1's alone, bound
# over the host's in L1 (the host's are never written); cgroup2; the
# scratch disk, XFS, at /scratch, where the suite stages its tree, its
# rootfs, and makes its volumes (9p has no fallocate; the dom0 mounts
# its own /tmp); then the suite as root, the operator the host's sudo
# named, its exit said on the console, and L1 off.
#
# usage (vmsw_l1's /cmd): vmsw_l1.sh <test_vm_switch> <swm-wl> <swm-vmm>
#     <rootfs> <operator uid> <gid> <name>
set -u
[ $# -eq 7 ] || { echo "vmsw_l1.sh: usage"; poweroff -f; }
export PATH=/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mkdir -p /run/l1
for _f in passwd group; do
	cp "/etc/$_f" "/run/l1/$_f"
done
echo "_swm:x:989:989:scrotwm compositor:/var/empty:/bin/false" \
    >> /run/l1/passwd
echo "_swm:x:989:" >> /run/l1/group
mount --bind /run/l1/passwd /etc/passwd &&
    mount --bind /run/l1/group /etc/group ||
    { echo "vmsw_l1.sh: no _swm"; poweroff -f; }
mount -t cgroup2 cgroup2 /sys/fs/cgroup ||
    { echo "vmsw_l1.sh: no cgroup2"; poweroff -f; }
# The net VM's clock beside the dom0's (ptp_kvm's precise cross-time)
# is KVM's clock pairing, which a host gives only on a TSC clocksource:
# L1 is that host, so TSC, as a box on metal runs, when L1 has one.
_cs=/sys/devices/system/clocksource/clocksource0
grep -qw tsc "$_cs/available_clocksource" &&
    echo tsc > "$_cs/current_clocksource"
echo "vmsw_l1: clocksource $(cat "$_cs/current_clocksource")"
mkdir -p /scratch && mount /dev/vda /scratch ||
    { echo "vmsw_l1.sh: no scratch disk"; poweroff -f; }
ip link set lo up
# A container's root is on a local filesystem (the monitor refuses 9p):
# the operator's rootfs copied to the scratch disk, as a box keeps it.
cp -a "$4" /scratch/rootfs ||
    { echo "vmsw_l1.sh: no rootfs copy"; poweroff -f; }
env FAIL_ON_SKIP=1 ROOTFS=/scratch/rootfs SUDO_UID="$5" SUDO_GID="$6" \
    SUDO_USER="$7" "$1" "$2" "$3"
_rc=$?
# The run's logs, kept on the scratch disk, to the build directory.
cp -a /scratch/vmsw.* "$(dirname "$1")/" 2> /dev/null
echo "vmsw_l1: rc=$_rc"
sync
poweroff -f
