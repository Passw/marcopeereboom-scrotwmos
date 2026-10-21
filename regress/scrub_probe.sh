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
# scrub_probe.sh -- M0 of the GPU scrub on an Ada card
# (doc/design-gpu-scrub.md, "The measure"), as root, on Void's kernel:
# the Ada taken from nvidia and held by pci-stub with its power on,
# scrub_probe -r on the host; then given to vfio-pci and the bench's
# guest (doc/design-vm-vfio.md, "The measure"), where scrub_probe_vk runs
# on NVIDIA's own Vulkan as VM A.  On every exit, a fault's too, the Ada
# goes back to nvidia with its power control as found, and
# nvidia-powerd is started again if this stopped it.  Nothing runs while
# another process holds the Ada: a holder other than nvidia-powerd, or a
# GPU process nvidia-smi names, stops it before any change.
#
# usage: sudo sh regress/scrub_probe.sh <outdir>
#   env: BUILDDIR (default <repo>/build), VMRUN (default the bench's
#   vmrun.sh; none: the VM A leg is said skipped), KVER (the guest's
#   kernel, default 7.2.9_1), RESET (the reset scrub_probe -r takes, as
#   sysfs's reset_method names it: flr, bus; default the function's
#   own order).  The reset_method is put back on exit.
set -u
OUT=${1:?outdir}
DEV=0000:01:00.0
SYS=/sys/bus/pci/devices/$DEV
REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
BENCH=/home/user/tmp/vm-bench
VMRUN=${VMRUN:-$BENCH/vmrun.sh}
# The bench guest's kernel: its initramfs is 7.2.9's, the design's.
KVER=${KVER:-7.2.9_1}
POWERD=0
CONTROL=
METHODS=
VMPG=

say() { echo "scrub_probe.sh: $*" | tee -a "$OUT/run.log"; }

driver() { basename "$(readlink "$SYS/driver" 2>/dev/null)" 2>/dev/null; }

# The function unbound and its driver_override d; probed, unless d is
# pci-stub: held as dom0 holds a GPU, by the override and no driver, as
# sysfs's enable takes only a function no driver has.
bind_to() {
	d=$(driver)
	[ -n "$d" ] && echo $DEV > "/sys/bus/pci/drivers/$d/unbind"
	echo "$1" > "$SYS/driver_override"
	if [ "$1" = pci-stub ]; then
		[ -z "$(driver)" ]
		return
	fi
	echo $DEV > /sys/bus/pci/drivers_probe
	[ "$(driver)" = "$1" ]
}

give_back() {
	trap - EXIT INT TERM HUP
	# VM A's QEMU, a child of vmrun.sh, holds the Ada on vfio-pci: its
	# whole group goes first, or the unbind below waits on it.
	if [ -n "$VMPG" ]; then
		kill -TERM -- -"$VMPG" 2>/dev/null
		sleep 2
		kill -KILL -- -"$VMPG" 2>/dev/null
	fi
	d=$(driver)
	[ -n "$d" ] && [ "$d" != nvidia ] &&
	    echo $DEV > "/sys/bus/pci/drivers/$d/unbind"
	echo > "$SYS/driver_override"
	[ "$(driver)" = nvidia ] || echo $DEV > /sys/bus/pci/drivers_probe
	[ -n "$CONTROL" ] && echo "$CONTROL" > "$SYS/power/control"
	[ -n "$METHODS" ] && echo "$METHODS" > "$SYS/reset_method"
	[ "$POWERD" = 1 ] && sv start nvidia-powerd >/dev/null
	say "end: driver $(driver), power/control $(cat "$SYS/power/control")," \
	    "nvidia-powerd $(sv status nvidia-powerd | cut -d: -f1)"
}

[ "$(id -u)" -eq 0 ] || { echo "scrub_probe.sh: run as root" >&2; exit 2; }
mkdir -p "$OUT"
: > "$OUT/run.log"
[ "$(cat "$SYS/vendor"):$(cat "$SYS/device")" = 0x10de:0x28b8 ] ||
    { say "$DEV is not the Ada"; exit 2; }
[ "$(driver)" = nvidia ] ||
    { say "$DEV is on '$(driver)', not nvidia"; exit 2; }
for t in scrub_probe scrub_probe_vk; do
	[ -x "$BUILD/regress/$t" ] ||
	    { say "no $BUILD/regress/$t (make -C regress)"; exit 2; }
done
apps=$(nvidia-smi --query-compute-apps=pid --format=csv,noheader 2>/dev/null)
[ -z "$apps" ] || { say "GPU processes: $apps"; exit 2; }
holders=$(lsof -t /dev/nvidia* 2>/dev/null | sort -u)
for p in $holders; do
	[ "$(cat /proc/$p/comm)" = nvidia-powerd ] ||
	    { say "/dev/nvidia* held by $p ($(cat /proc/$p/comm))"; exit 2; }
done
say "start: $(uname -r), $(cat /proc/cmdline)"
say "iommu: $(cat /sys/kernel/iommu_groups/*/type 2>/dev/null |
    sort | uniq -c | tr '\n' ' ')"

trap give_back EXIT
trap 'exit 3' INT TERM HUP
if [ -n "$holders" ]; then
	sv stop nvidia-powerd >/dev/null && POWERD=1
	sleep 1
	[ -z "$(lsof -t /dev/nvidia* 2>/dev/null)" ] ||
	    { say "/dev/nvidia* still held"; exit 2; }
fi
CONTROL=$(cat "$SYS/power/control")
METHODS=$(cat "$SYS/reset_method")
[ -n "${RESET:-}" ] && echo "$RESET" > "$SYS/reset_method"
bind_to pci-stub || { say "not held by pci-stub"; exit 2; }
echo on > "$SYS/power/control"
say "held: override $(cat "$SYS/driver_override")," \
    "driver '$(driver)', power $(cat "$SYS/power/runtime_status")," \
    "reset_method $(cat "$SYS/reset_method" 2>/dev/null)"

"$BUILD/regress/scrub_probe" -r > "$OUT/host.log" 2>&1
say "host: exit $?, $(grep '^verdict' "$OUT/host.log")"

if [ ! -x "$VMRUN" ]; then
	say "VM A: skipped, no $VMRUN"
	exit 0
fi
modprobe vfio-pci || { say "no vfio-pci"; exit 2; }
bind_to vfio-pci || { say "not on vfio-pci"; exit 2; }
cat > "$OUT/job.sh" <<EOF
modprobe nvidia
modprobe nvidia_uvm
$BUILD/regress/scrub_probe_vk > \$O/vk.log 2>&1
echo "vk exit \$?" >> \$O/vk.log
EOF
mkdir -p "$OUT/vm"
# In a session of its own, so VM A's QEMU goes with vmrun.sh at 600 s.
HOME=/home/user KVER=$KVER VM_OUT="$OUT/vm" VM_CPUS=4 NO_WATCHDOG=1 \
    setsid sh "$VMRUN" vfio "$OUT/job.sh" > "$OUT/vmrun.log" 2>&1 &
VMPG=$!
n=0
while kill -0 "$VMPG" 2>/dev/null && [ $n -lt 600 ]; do
	sleep 1
	n=$((n + 1))
done
if kill -0 "$VMPG" 2>/dev/null; then
	say "VM A: past 600 s, ended"
	kill -KILL -- -"$VMPG" 2>/dev/null
fi
wait "$VMPG" 2>/dev/null
rc=$?
VMPG=
say "VM A: exit $rc, $(grep '^verdict' "$OUT/vm/vk.log" 2>/dev/null)"
exit 0
