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
# verify-appliance-adddisk.sh -- swmtool unlock --add on the install
# stick, in qemu: a second disk joined to swmdata before its mount, as
# a restore's room.
#
# The media booted as the stick, behind an IOMMU as on the box (no dom0
# task without one), beside the installed disk and a blank one, each
# named by its serial (udev's by-id links: the kernel's names swap from
# boot to boot); the keyboard US, as the keys are typed; at its task
# question the shell, and in it:
#   1. swmtool unlock --esp the disk's ESP --add the blank disk marco, the
#      password typed: the disk added, XFS grown into it at the mount,
#      swmdata open.
#   2. the stick booted again, unlock with no --add: the blank disk is
#      found by its tag, its disk 1 of 2, and swmdata opens whole.
# swmtool's words go to the serial line, where the driver reads them.
# usage: sh verify-appliance-adddisk.sh <installed disk> <outdir>
#        MEDIA       the install media (build/install-media.img)
#        SWM_WPASS1  marco's world password, typed
#        OVMF, OVMF_VARS

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
IMG=${1:-}
OUTDIR=${2:-}
MEDIA=${MEDIA:-$BUILD/install-media.img}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
DRIVER="$BUILD/regress/qemu_console"
export LD_PRELOAD=
export SWM_LAYOUT=

die() {
	echo "verify-appliance-adddisk: $*" >&2
	exit 1
}

[ "$(id -u)" -ne 0 ] || die "run as the user"
[ -n "$IMG" ] && [ -n "$OUTDIR" ] ||
	die "usage: verify-appliance-adddisk.sh <installed disk> <outdir>"
for f in "$IMG" "$MEDIA" "$DRIVER" "$OVMF" "$OVMF_VARS"; do
	[ -e "$f" ] || die "missing $f"
done
case ${SWM_WPASS1:-} in
'' | *[!a-z0-9]*) die "SWM_WPASS1 (marco) unset or not [a-z0-9]" ;;
esac
mkdir -p "$OUTDIR" || die "no $OUTDIR"
W=$(mktemp -d "${TMPDIR:-/var/tmp}/swm-adddisk.XXXXXX") || die "no scratch"
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
cp --reflink=auto --sparse=always "$MEDIA" "$W/media.img" ||
	die "no copy of $MEDIA"
truncate -s 2G "$W/extra.img" || die "no blank disk"

# The commands typed at the stick's shell, its words on the serial line.
# Short lines, from the by-id directory: a long typed line loses its end.
TO=">/dev/ttyS0 2>&1"
ID=./nvme-QEMU_NVMe_Ctrl
export CD_CMD="cd /dev/disk/by-id"
export ADD_CMD="swmtool unlock --esp ${ID}_swmtarget-part1 --add ${ID}_swmextra marco $TO"
export OPEN_CMD="swmtool unlock --esp ${ID}_swmtarget-part1 marco $TO"

# boot <n> <command variable> <line the command ends with>: the stick,
# its keyboard by Enter, the task the shell, the command typed, the
# password typed at its prompt (each with its Enter; one typed before
# the prompt is flushed), then powered down.  Its log
# $OUTDIR/boot-<n>.log.
boot() {
	cp "$OVMF_VARS" "$W/vars.fd"
	timeout --foreground 900 "$DRIVER" --img "$W/media.img" --usb-disk \
	    --ro --target "$IMG" --nvme-extra "$W/extra.img" --viommu \
	    --ovmf "$OVMF" --vars "$W/vars.fd" --mem 4096 \
	    --done "swm-install: keyboards: " \
	    --timeout 300 --wait 2 --key ret \
	    --until-next "swm-install: install: update/dom0/byol" \
	    --wait 2 --key s --key ret --until "swm-install: install: shell" \
	    --wait 3 --type-env CD_CMD --wait 1 --type-env "$2" \
	    --within 60 --until "Password? " \
	    --wait 1 --type-env SWM_WPASS1 --within 120 --until "$3" \
	    --wait 2 --powerdown > "$OUTDIR/boot-$1.log" 2>&1
}

boot 1 ADD_CMD "swmtool: swmdata: open at"
_rc=$?
tr -d '\r' < "$OUTDIR/boot-1.log" > "$W/log1"
_why=""
[ "$_rc" = 0 ] || _why="boot 1 rc=$_rc"
[ -n "$_why" ] || grep -aq "swmtool: disk ${ID}_swmextra: added" "$W/log1" ||
	_why="the blank disk not added"
[ -n "$_why" ] || grep -aq "swmdata: /swmdata grown to" "$W/log1" ||
	_why="XFS not grown into it"
if [ -z "$_why" ]; then
	boot 2 OPEN_CMD "swmtool: swmdata: open at"
	_rc=$?
	tr -d '\r' < "$OUTDIR/boot-2.log" > "$W/log2"
	[ "$_rc" = 0 ] || _why="boot 2 rc=$_rc"
	[ -n "$_why" ] ||
	    grep -aqE "swmdata: nvme[0-9]n1 is its disk 1 of 2" "$W/log2" ||
	    _why="the added disk not found by its tag"
fi
if [ -n "$_why" ]; then
	echo "verify-appliance-adddisk: FAIL ($_why); logs in $OUTDIR"
	exit 1
fi
echo "verify-appliance-adddisk: PASS; logs in $OUTDIR"
