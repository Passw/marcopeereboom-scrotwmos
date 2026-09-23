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
# iommu_check.sh -- the dom0 IOMMU check, sourced by the boots of the host
# kernel under qemu_console --viommu (test_host_boot.sh,
# verify-appliance-usb.sh).  It prints why it failed, or nothing.

# iommu_why <boot log>: the dom0 kernel ran the IOMMU as the host fragments
# set it.  iommu_subsys_init (drivers/iommu/iommu.c) prints the default
# domain and the invalidation policy, with "(set via kernel command line)"
# when an iommu.* word set them; the signed cmdline has none, so the line
# must end at the policy.  Then VT-d came up with no intel_iommu=on
# (intel_iommu_init's banner), interrupts are remapped, the devices are in
# IOMMU groups, and no DMA or interrupt request faulted.  What this proves
# is the configured default: the policy line is printed at subsys_initcall,
# before the vendor driver probes, so a per-device identity domain (a
# firmware quirk) is not seen here, and a lazy domain boots the same way.
# The "strict mode" line is what refuses LAZY.
iommu_why() {
	_il="$1.iommu"
	tr -d '\r' < "$1" > "$_il"
	if ! grep -aq 'iommu: Default domain type: Translated$' "$_il"; then
		echo "the default domain is not Translated by config:" \
		    "$(grep -a 'Default domain type' "$_il" | head -1)"
	elif ! grep -aq \
	    'iommu: DMA domain TLB invalidation policy: strict mode$' "$_il"; then
		echo "the invalidation policy is not strict by config:" \
		    "$(grep -a 'invalidation policy' "$_il" | head -1)"
	elif ! grep -aq \
	    'DMAR: Intel(R) Virtualization Technology for Directed I/O' \
	    "$_il"; then
		echo "VT-d did not come up"
	elif ! grep -aq 'DMAR-IR: Enabled IRQ remapping in ' "$_il"; then
		echo "interrupt remapping is not on"
	elif ! grep -aq 'Adding to iommu group ' "$_il"; then
		echo "no device is in an IOMMU group"
	elif grep -aqE 'DMAR: \[(DMA Read|DMA Write|INTR-REMAP)' "$_il"; then
		echo "a device faulted: $(grep -aE \
		    'DMAR: \[(DMA Read|DMA Write|INTR-REMAP)' "$_il" | head -1)"
	fi
	rm -f "$_il"
}
