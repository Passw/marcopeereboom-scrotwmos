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
# vfio_start.sh -- step 19's M4 and M6 on an Ada card
# (doc/design-vm-vfio.md, "The measure"), as root, on Void's kernel.
# M4, read before the card is taken: its root port's slot, AER, DPC and
# Root Control; the boot's _OSC lines; vfio's allow_unsafe_interrupts; an
# "IRQ injection" line or none; the IOMMU unit that serves the card and
# its Snoop Control bit.  M6: the card on vfio-pci with its power on,
# then vfio_start's ten starts of swm-vmm with it: 3 GiB, 8 vCPUs, Void's
# kernel KVER with an initramfs of pci_client alone, which says the
# guest's bus and powers off.  The card goes back to nvidia on every
# exit (regress/ada_hold.sh).
#
# usage: sudo sh regress/vfio_start.sh <pci address> <outdir>
#   env: BUILDDIR (default <repo>/build), KVER (default 7.2.9_1), KERNEL
#   (the guest's kernel, default /boot/vmlinuz-KVER), INITRD (its -i,
#   default an initramfs of pci_client alone), DISK (the guest's -b, a
#   volume, default none), RUNS (default 10), GUEST_S (the guest's own
#   end, -t, default the harness's), WIRE (a size, WxH: the guest held
#   through vm_wire_test -s -H instead of the starts, its frames read for
#   WIRE_S seconds, default 30, and WIRE_SPAWN, a command, spawned in the
#   guest 5 s after the size, so something draws).
set -u
DEV=${1:?pci address}
OUT=${2:?outdir}
ME=vfio_start.sh
NEED="vfio_start pci_client vm_wire_test"
. "$(dirname "$0")/ada_hold.sh"
KVER=${KVER:-7.2.9_1}
KERNEL=${KERNEL:-/boot/vmlinuz-$KVER}
VMM=$BUILD/vmm/swm-vmm
[ -x "$VMM" ] || { echo "$ME: no $VMM (make vmm)" >&2; exit 2; }

ada_take

# M4.  The root port above the card, and the IOMMU unit that serves it.
port=$(basename "$(dirname "$(readlink -f "$SYS")")")
{
	echo "port $port"
	lspci -vvv -s "$port" | grep -E 'Express \(|SltCap|HotPlug|RootCtl' |
	    sed 's/^[[:space:]]*//'
	lspci -vvv -s "$port" | grep -cE 'Advanced Error Reporting' |
	    sed 's/^/aer_capability /'
	lspci -vvv -s "$port" | grep -cE 'Downstream Port Containment' |
	    sed 's/^/dpc_capability /'
	grep -h '_OSC' /var/log/dmesg.log 2>/dev/null | sed 's/^/boot /'
	echo "allow_unsafe_interrupts" \
	    "$(cat /sys/module/vfio_iommu_type1/parameters/allow_unsafe_interrupts)"
	echo "irq_injection_lines" \
	    "$( (dmesg; cat /var/log/dmesg.log 2>/dev/null) |
	    grep -c 'IRQ injection')"
	for u in /sys/class/iommu/*; do
		[ -e "$u/devices/$DEV" ] || continue
		e=$(cat "$u/intel-iommu/ecap")
		echo "iommu $(basename "$u") ecap $e" \
		    "snoop_control $(( (0x$e >> 7) & 1 ))"
	done
} > "$OUT/m4.log" 2>&1
say "M4: $(wc -l < "$OUT/m4.log") lines in m4.log"

# M6.  pci_client as the guest's /init, alone.
if [ -z "${INITRD:-}" ]; then
	rm -rf "$OUT/initrd" && mkdir -p "$OUT/initrd"
	cp "$BUILD/regress/pci_client" "$OUT/initrd/init"
	(cd "$OUT/initrd" && echo init | cpio -o -H newc 2>/dev/null) \
	    > "$OUT/initrd.cpio"
	INITRD=$OUT/initrd.cpio
fi
ada_vfio
say "on vfio-pci: driver $(driver), reset_method" \
    "$(cat "$SYS/reset_method")"
if [ -n "${WIRE:-}" ]; then
	# The guest held through the wire, as dom0 would hold it: an output
	# size of WIRE, its frames read for WIRE_S seconds, then let go.
	{ echo "$WIRE"; if [ -n "${WIRE_SPAWN:-}" ]; then sleep 5;
	    echo "spawn $WIRE_SPAWN"; fi; sleep "${WIRE_S:-30}"; echo; } |
	    timeout $((${WIRE_S:-30} + 120)) "$BUILD/regress/vm_wire_test" \
	    -s -H -K "$KERNEL" -I "$INITRD" -V $DEV ${DISK:+-D "$DISK"} \
	    > "$OUT/wire.log" 2>&1
	say "wire: exit $?, $(grep -c '^WIRE FRAME' "$OUT/wire.log") frames," \
	    "$(grep '^WIRE LAST FRAME' "$OUT/wire.log")"
	exit 0
fi
"$BUILD/regress/vfio_start" -n "${RUNS:-10}" ${GUEST_S:+-t "$GUEST_S"} \
    ${DISK:+-d "$DISK"} "$VMM" $DEV \
    "$KERNEL" "$INITRD" > "$OUT/m6.log" 2>&1
say "M6: exit $?, $(grep '^verdict' "$OUT/m6.log")"
exit 0
