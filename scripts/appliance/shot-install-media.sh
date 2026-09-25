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
# shot-install-media.sh -- the install media's screen, as metal shows it:
# qemu boots the media (a USB stick on xHCI) with a display and nothing
# handed in (no fw_cfg), so media-init takes the metal path.  Three shots:
# swminstall's splash while the kernel loads (before Linux runs), the page
# media-init draws on the first console (the boot is quiet), and the wizard
# under the page and the glossary once the mirror answers (nothing cleared) -- then the power button
# (ACPI, by QMP), which must power it off.  Each shot must be green on
# black: green pixels, and no white one (the palette took).  The splash
# must come before media-init said a word, the wizard after.  The shots
# are kept as PNGs.
#
# usage: sh scripts/appliance/shot-install-media.sh [outdir]
#   env: MEDIA  the media image (default build/install-media.img)

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
MEDIA="${MEDIA:-$BUILD/install-media.img}"
OUTDIR="${1:-$BUILD/install-media-shots}"
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
unset LD_PRELOAD

die() { echo "shot-install-media: $*" >&2; exit 1; }
[ "$(id -u)" -ne 0 ] || die "run as the user"
for _f in "$MEDIA" "$OVMF" "$OVMF_VARS"; do
	[ -e "$_f" ] || die "missing $_f"
done
command -v convert >/dev/null || die "no convert (ImageMagick)"
mkdir -p "$OUTDIR"
rm -f "$OUTDIR/serial" "$OUTDIR"/*.png
W=$(mktemp -d /var/tmp/swm-media-shot.XXXXXX)
QPID=
cleanup() {
	[ -z "$QPID" ] || kill "$QPID" 2>/dev/null || true
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
cc -o "$W/qmp" "$REPO/scripts/appliance/qmp.c" || die "cannot build qmp"
cp "$OVMF_VARS" "$W/vars.fd"
truncate -s 16G "$W/disk.img"

qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -smp 2 -m 3G \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF" \
    -drive if=pflash,format=raw,file="$W/vars.fd" \
    -device qemu-xhci \
    -drive if=none,id=media,format=raw,readonly=on,file="$MEDIA" \
    -device usb-storage,drive=media,removable=on,bootindex=0 \
    -drive if=none,id=target,format=raw,file="$W/disk.img" \
    -device nvme,drive=target,serial=swmtarget \
    -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
    -vga std -display none -qmp unix:"$W/qmp.sock",server=on,wait=off \
    -serial file:"$OUTDIR/serial" -no-reboot &
QPID=$!

# <marker> <seconds>: wait for the serial to say it, looking every 0.1 s
# (swminstall's LOADING is up for well under a second under kvm).
until_serial() {
	_t=0
	until grep -aq "$1" "$OUTDIR/serial" 2>/dev/null; do
		kill -0 "$QPID" 2>/dev/null || die "qemu exited before '$1'"
		[ "$_t" -lt "$(( $2 * 10 ))" ] ||
		    die "no '$1' in $2 s (see $OUTDIR/serial)"
		sleep 0.1
		_t=$(( _t + 1 ))
	done
}

# <name>: a shot of the screen, kept as <name>.png; its verdict in _why.
shot() {
	"$W/qmp" "$W/qmp.sock" shot "$W/$1.ppm" >/dev/null ||
	    die "screendump failed"
	convert "$W/$1.ppm" "$OUTDIR/$1.png"
	# The pixels green (g well over r and b), and white ones (none).
	_g=$(convert "$W/$1.ppm" -fx 'g > 0.35 && g > 2 * r && g > 1.5 * b' \
	    -format '%[fx:mean]' info:)
	_w=$(convert "$W/$1.ppm" -fx 'r > 0.7 && g > 0.7 && b > 0.7' \
	    -format '%[fx:mean]' info:)
	_why=
	awk -v g="$_g" 'BEGIN { exit !(g > 0.002) }' ||
	    _why="no green text (green fraction $_g)"
	awk -v w="$_w" 'BEGIN { exit !(w == 0) }' ||
	    _why="${_why:+$_why; }white pixels (fraction $_w): the palette did not take"
}

fails=0
# swminstall paints the splash, then says LOADING while it reads, verifies
# and starts the kernel.  The guest is paused there for the shot.  The
# serial proves the order (the splash, then LOADING, then media-init; the
# quiet kernel says nothing between); the shot counts only if nothing
# followed LOADING yet, so it is swminstall's screen, not media-init's.
until_serial 'LOADING' 60
"$W/qmp" "$W/qmp.sock" stop >/dev/null || die "qmp stop failed"
shot splash
_after=$(tr -d '\r' < "$OUTDIR/serial" | sed -n '/LOADING/,$p' | sed 1d |
    grep -a '[[:alnum:]]' | head -3)
[ -z "$_after" ] ||
    _why="${_why:+$_why; }shot too late: the kernel had started ($_after)"
"$W/qmp" "$W/qmp.sock" cont >/dev/null || die "qmp cont failed"
if [ -n "$_why" ]; then
	echo "shot-install-media[splash]: FAIL -- $_why"
	fails=$(( fails + 1 ))
else
	echo "shot-install-media[splash]: PASS -- swminstall's splash, green on black"
fi

# The boot is quiet: the first screen is the page media-init draws, up
# while it asks for an address (the wizard clears it after).
until_serial 'swm-install: network: asking' 90
shot page
if [ -n "$_why" ]; then
	echo "shot-install-media[page]: FAIL -- $_why"
	fails=$(( fails + 1 ))
else
	echo "shot-install-media[page]: PASS -- the page, green on black"
fi

until_serial 'swm-install: network: .*the mirror answers' 180
sleep 4
shot wizard
grep -aq 'swm-install: the scrotwmos installer' "$OUTDIR/serial" ||
    _why="${_why:+$_why; }media-init never started"
if [ -n "$_why" ]; then
	echo "shot-install-media[wizard]: FAIL -- $_why"
	fails=$(( fails + 1 ))
else
	echo "shot-install-media[wizard]: PASS -- the banner and the wizard, green"
fi
# The power button (ACPI, as the machine's) powers the installer off.
"$W/qmp" "$W/qmp.sock" powerdown >/dev/null || die "qmp powerdown failed"
_t=0
while kill -0 "$QPID" 2>/dev/null && [ "$_t" -lt 30 ]; do
	sleep 1
	_t=$(( _t + 1 ))
done
if kill -0 "$QPID" 2>/dev/null; then
	echo "shot-install-media[power]: FAIL -- still up 30 s after the power button"
	fails=$(( fails + 1 ))
elif ! grep -aq 'swm-install: the power button: powering off' \
    "$OUTDIR/serial"; then
	QPID=
	echo "shot-install-media[power]: FAIL -- off, but not by the watcher"
	fails=$(( fails + 1 ))
else
	QPID=
	echo "shot-install-media[power]: PASS -- the power button powered it off"
fi
echo "shot-install-media: shots in $OUTDIR"
[ "$fails" -eq 0 ]
