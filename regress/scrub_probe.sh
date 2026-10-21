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
# scrub_probe.sh -- the GPU scrub's probe on an RTX 2000 Ada
# (doc/design-gpu-scrub.md, "The measure"), as root, on Void's kernel:
# the card at the address given taken from nvidia and held by pci-stub
# with its power on, scrub_probe -r on the host.  Then, when a guest
# initramfs is given, VM A: the card on vfio-pci and one start of
# swm-vmm with it by vfio_start, as the tree starts a VM with a whole
# GPU (regress/vfio_start.sh), 4 vCPUs, 600 s at most, its lines in
# vm.log.  The initramfs's /init loads NVIDIA's driver and runs
# scrub_probe_vk (make -C regress) on NVIDIA's own Vulkan, which says
# its verdict on the console.  The tree builds no such initramfs: it
# needs NVIDIA's driver and Vulkan for the guest's kernel.  With none
# given, VM A is said skipped.  On every exit, a fault's too, the card
# goes back to nvidia with its power control as found, and
# nvidia-powerd is started again if this stopped it.  Nothing runs while
# another process holds the card: a holder other than nvidia-powerd, or
# a GPU process nvidia-smi names, stops it before any change
# (regress/ada_hold.sh).
#
# usage: sudo sh regress/scrub_probe.sh <pci address> <outdir>
#     [<guest initramfs>]
#   env: BUILDDIR (default <repo>/build), KVER (the guest's kernel,
#   default 7.2.9_1), KERNEL (default /boot/vmlinuz-KVER), RESET (the
#   reset scrub_probe -r takes, as sysfs's reset_method names it: flr,
#   bus; default the function's own order).  The reset_method is put
#   back on exit.
set -u
DEV=${1:?pci address}
OUT=${2:?outdir}
INITRD=${3:-}
ME=scrub_probe.sh
NEED="scrub_probe vfio_start"
. "$(dirname "$0")/ada_hold.sh"
KVER=${KVER:-7.2.9_1}
KERNEL=${KERNEL:-/boot/vmlinuz-$KVER}
VMM=$BUILD/vmm/swm-vmm

ada_take
[ -n "${RESET:-}" ] && echo "$RESET" > "$SYS/reset_method"
ada_hold

"$BUILD/regress/scrub_probe" -r > "$OUT/host.log" 2>&1
say "host: exit $?, $(grep '^verdict' "$OUT/host.log")"

if [ -z "$INITRD" ]; then
	say "VM A: skipped, no guest initramfs given"
	exit 0
fi
for f in "$INITRD" "$KERNEL"; do
	[ -f "$f" ] || { say "VM A: no $f"; exit 2; }
done
[ -x "$VMM" ] || { say "VM A: no $VMM (make vmm)"; exit 2; }
ada_vfio
"$BUILD/regress/vfio_start" -n 1 -c 4 -t 600 "$VMM" $DEV "$KERNEL" \
    "$INITRD" > "$OUT/vm.log" 2>&1
rc=$?
say "VM A: exit $rc, $(grep -o 'verdict.*' "$OUT/vm.log" | head -1)"
exit 0
