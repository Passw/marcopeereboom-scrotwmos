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
# ada_hold.sh -- an Ada card taken from nvidia for a root test, and
# given back, sourced by regress/scrub_probe.sh, regress/vfio_start.sh
# and regress/gpu_rom_probe.sh.  The caller sets ME (its name, for its
# lines), DEV (the card's PCI address, its argument), OUT (its directory)
# and NEED (the regress programs it runs), then calls ada_take, which
# refuses unless only nvidia-powerd holds the card, stops it, keeps the
# power control and reset_method as found, and sets the trap: on every
# exit ada_give_back kills VMPG's process group if set (a VM holding the
# card on vfio-pci), gives the card back to nvidia, puts both back and
# starts nvidia-powerd again if it was stopped.

case $DEV in
[0-9a-f][0-9a-f][0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f].[0-7]) ;;
*)	echo "$ME: '$DEV' is not a PCI address (dddd:bb:dd.f)" >&2
	exit 2 ;;
esac
SYS=/sys/bus/pci/devices/$DEV
REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
POWERD=0
CONTROL=
METHODS=
VMPG=

say() { echo "$ME: $*" | tee -a "$OUT/run.log"; }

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

ada_give_back() {
	trap - EXIT INT TERM HUP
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

ada_take() {
	[ "$(id -u)" -eq 0 ] || { echo "$ME: run as root" >&2; exit 2; }
	mkdir -p "$OUT"
	: > "$OUT/run.log"
	[ "$(cat "$SYS/vendor"):$(cat "$SYS/device")" = 0x10de:0x28b8 ] ||
	    { say "$DEV is not the Ada"; exit 2; }
	[ "$(driver)" = nvidia ] ||
	    { say "$DEV is on '$(driver)', not nvidia"; exit 2; }
	for t in $NEED; do
		[ -x "$BUILD/regress/$t" ] ||
		    { say "no $BUILD/regress/$t (make -C regress ada-probes)"
		    exit 2; }
	done
	apps=$(nvidia-smi --query-compute-apps=pid --format=csv,noheader \
	    2>/dev/null)
	[ -z "$apps" ] || { say "GPU processes: $apps"; exit 2; }
	holders=$(lsof -t /dev/nvidia* 2>/dev/null | sort -u)
	for p in $holders; do
		[ "$(cat /proc/$p/comm)" = nvidia-powerd ] || { say \
		    "/dev/nvidia* held by $p ($(cat /proc/$p/comm))"; exit 2; }
	done
	say "start: $(uname -r), $(cat /proc/cmdline)"
	say "iommu: $(cat /sys/kernel/iommu_groups/*/type 2>/dev/null |
	    sort | uniq -c | tr '\n' ' ')"
	trap ada_give_back EXIT
	trap 'exit 3' INT TERM HUP
	if [ -n "$holders" ]; then
		sv stop nvidia-powerd >/dev/null && POWERD=1
		sleep 1
		[ -z "$(lsof -t /dev/nvidia* 2>/dev/null)" ] ||
		    { say "/dev/nvidia* still held"; exit 2; }
	fi
	CONTROL=$(cat "$SYS/power/control")
	METHODS=$(cat "$SYS/reset_method")
}

# The card held by pci-stub with its power on.
ada_hold() {
	bind_to pci-stub || { say "not held by pci-stub"; exit 2; }
	echo on > "$SYS/power/control"
	say "held: override $(cat "$SYS/driver_override")," \
	    "driver '$(driver)', power $(cat "$SYS/power/runtime_status")," \
	    "reset_method $(cat "$SYS/reset_method" 2>/dev/null)"
}

# The card on vfio-pci with its power on.
ada_vfio() {
	modprobe vfio-pci || { say "no vfio-pci"; exit 2; }
	bind_to vfio-pci || { say "not on vfio-pci"; exit 2; }
	echo on > "$SYS/power/control"
}
