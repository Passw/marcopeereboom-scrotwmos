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
# hostdev.sh -- the host's own PCI function, alone in its IOMMU group,
# lent to a qemu by VFIO and given back to its own driver after; sourced
# (check-handoff's hostnic leg, verify-appliance-wifi.sh).  As root
# (sudo -n); the host has no use of the card meanwhile.
#
#   hostdev_take ADDR: on vfio-pci, its /dev/vfio/<group> the caller's,
#     the calling shell allowed to pin its RAM (a qemu it starts pins
#     the guest's).  One lender at a time: a lock on the card's own
#     sysfs vendor file (fd 6), no user's to make first; waited for,
#     said, and held until hostdev_back.  0, or 1 with the
#     reason on stderr.
#   hostdev_back: on its own driver again (none, if it had none); said;
#     its lock let go.
#     Idempotent: a caller traps it on EXIT and calls it too.
#

hostdev_take() {
	HD=$1
	HD_SYS=/sys/bus/pci/devices/$HD
	HD_GRP=$(basename "$(readlink "$HD_SYS/iommu_group")") ||
	    { echo "$HD: no IOMMU group" >&2; return 1; }
	[ "$(ls "/sys/kernel/iommu_groups/$HD_GRP/devices" | wc -l)" -eq 1 ] ||
	    { echo "$HD: not alone in group $HD_GRP" >&2; return 1; }
	exec 6< "$HD_SYS/vendor" ||
	    { echo "$HD: no lock" >&2; return 1; }
	flock -n 6 || { echo "$HD: lent already, waiting" >&2; flock 6; } ||
	    { echo "$HD: no lock" >&2; return 1; }
	HD_LENT=1
	sudo -n sh -c "modprobe vfio-pci 2>/dev/null;
	    echo vfio-pci > $HD_SYS/driver_override &&
	    { [ ! -e $HD_SYS/driver ] || echo $HD > $HD_SYS/driver/unbind; } &&
	    echo $HD > /sys/bus/pci/drivers_probe &&
	    chown $(id -u) /dev/vfio/$HD_GRP &&
	    prlimit --memlock=unlimited:unlimited --pid $$" ||
	    { echo "$HD: not put on vfio-pci" >&2; return 1; }
}

hostdev_back() {
	[ -n "${HD_LENT:-}" ] || return 0
	sudo -n sh -c "echo > $HD_SYS/driver_override &&
	    echo $HD > /sys/bus/pci/drivers/vfio-pci/unbind;
	    echo $HD > /sys/bus/pci/drivers_probe" ||
	    echo "hostdev: $HD NOT given back" >&2
	if [ -e "$HD_SYS/driver" ]; then
		echo "hostdev: $HD back on" \
		    "$(basename "$(readlink "$HD_SYS/driver")")" >&2
	else
		echo "hostdev: $HD back on no driver" >&2
	fi
	exec 6<&-
	HD_LENT=
}
