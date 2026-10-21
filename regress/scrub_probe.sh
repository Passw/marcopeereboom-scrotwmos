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
# GPU process nvidia-smi names, stops it before any change
# (regress/ada_hold.sh).
#
# usage: sudo sh regress/scrub_probe.sh <outdir>
#   env: BUILDDIR (default <repo>/build), VMRUN (default the bench's
#   vmrun.sh; none: the VM A leg is said skipped), KVER (the guest's
#   kernel, default 7.2.9_1), RESET (the reset scrub_probe -r takes, as
#   sysfs's reset_method names it: flr, bus; default the function's
#   own order).  The reset_method is put back on exit.
set -u
OUT=${1:?outdir}
ME=scrub_probe.sh
NEED="scrub_probe scrub_probe_vk"
. "$(dirname "$0")/ada_hold.sh"
BENCH=/home/user/tmp/vm-bench
VMRUN=${VMRUN:-$BENCH/vmrun.sh}
# The bench guest's kernel: its initramfs is 7.2.9's, the design's.
KVER=${KVER:-7.2.9_1}

ada_take
[ -n "${RESET:-}" ] && echo "$RESET" > "$SYS/reset_method"
ada_hold

"$BUILD/regress/scrub_probe" -r > "$OUT/host.log" 2>&1
say "host: exit $?, $(grep '^verdict' "$OUT/host.log")"

if [ ! -x "$VMRUN" ]; then
	say "VM A: skipped, no $VMRUN"
	exit 0
fi
ada_vfio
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
