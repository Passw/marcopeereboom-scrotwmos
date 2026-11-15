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
# gpu_rom_probe.sh -- the hand-off's M0 on a Meteor Lake laptop's Ada
# (doc/design-gpu-handoff.md, "The measure"), as root, on Void's kernel:
# the card on vfio-pci, then gpu_rom_probe five times in this boot: the
# first also through the sysfs rom file, an FLR before the second, a
# bus reset before the third, the VFIO open's own reset before the
# fourth (the third's detach), and the fifth with config 0x50's bit 0
# set.  The five the design takes after a second boot are not run here:
# this box is not rebooted by a test.  The card goes back to nvidia on
# every exit (regress/ada_hold.sh).
#
# usage: sudo sh regress/gpu_rom_probe.sh <pci address> <outdir>
#   env: BUILDDIR (default <repo>/build).
set -u
DEV=${1:?pci address}
OUT=${2:?outdir}
ME=gpu_rom_probe.sh
NEED="gpu_rom_probe"
. "$(dirname "$0")/ada_hold.sh"

# The function's reset by method m, through sysfs.
reset_by() {
	echo "$1" > "$SYS/reset_method" &&
	    echo 1 > "$SYS/reset" && say "reset by $1"
}

probe() {
	n=$1
	shift
	"$BUILD/regress/gpu_rom_probe" "$@" $DEV > "$OUT/probe$n.log" 2>&1
	say "probe $n: exit $?, $(grep -E '^rom (size|no|unreadable)' \
	    "$OUT/probe$n.log" | cut -c1-120)"
}

ada_take
ada_vfio
say "on vfio-pci: driver $(driver), reset_method $METHODS"
probe 1 -r
reset_by flr || say "FLR refused"
probe 2
reset_by bus || say "bus reset refused"
probe 3
probe 4
probe 5 -s
exit 0
