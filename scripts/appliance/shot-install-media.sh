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
# media-init draws on the first console (the boot is quiet), and the
# wizard under the page and the glossary once the network is up (nothing
# cleared), still running then: its start is the last word on the serial.
# Then Ctrl-C, a shell, and man swmtool paged by Space and ended by q.
# Then the power button (ACPI, by QMP), which must power it off.  Each
# shot must be green on black: green pixels, and no white one (the
# palette took).  The splash must come before media-init said a word, the
# wizard after.  The shots are kept as PNGs.
#
# Then the network's retry, a second boot: the NIC's link is down from
# the first instruction (the guest started paused, the link cut, then
# run), and media-init must say it has no address; with the link up and
# Enter pressed, it must take one, reach the mirror and start the wizard.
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
# This run's serials and shots only: an old serial would answer the waits.
rm -f "$OUTDIR/serial" "$OUTDIR/serial-retry" "$OUTDIR"/*.png
W=$(mktemp -d /var/tmp/swm-media-shot.XXXXXX)
QPID=
cleanup() {
	[ -z "$QPID" ] || kill "$QPID" 2>/dev/null || true
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
CFLAGS=$(make -s -C "$REPO" cflags) || die "no flags from make"
cc $CFLAGS -o "$W/qmp" "$REPO/scripts/appliance/qmp.c" ||
    die "cannot build qmp"
truncate -s 16G "$W/disk.img"

# [qemu option...]: boot the media, its serial to $SER, QMP on
# $W/qmp.sock; the NIC's device id is nic0.
boot() {
	cp "$OVMF_VARS" "$W/vars.fd"
	rm -f "$W/qmp.sock"
	qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -smp 2 -m 3G \
	    -drive if=pflash,format=raw,readonly=on,file="$OVMF" \
	    -drive if=pflash,format=raw,file="$W/vars.fd" \
	    -device qemu-xhci \
	    -drive if=none,id=media,format=raw,readonly=on,file="$MEDIA" \
	    -device usb-storage,drive=media,removable=on,bootindex=0 \
	    -drive if=none,id=target,format=raw,file="$W/disk.img" \
	    -device nvme,drive=target,serial=swmtarget \
	    -netdev user,id=n0 -device virtio-net-pci,netdev=n0,id=nic0 \
	    -vga std -display none \
	    -qmp unix:"$W/qmp.sock",server=on,wait=off \
	    -serial file:"$SER" -no-reboot "$@" &
	QPID=$!
}

# The running qemu, ended and reaped.
stop() {
	[ -n "$QPID" ] || return 0
	kill "$QPID" 2>/dev/null || true
	wait "$QPID" 2>/dev/null || true
	QPID=
}

# <marker> <seconds>: wait for the serial to say it, looking every 0.1 s
# (swminstall's LOADING is up for well under a second under kvm).
until_serial() {
	_t=0
	until grep -aq "$1" "$SER" 2>/dev/null; do
		kill -0 "$QPID" 2>/dev/null || die "qemu exited before '$1'"
		[ "$_t" -lt "$(( $2 * 10 ))" ] ||
		    die "no '$1' in $2 s (see $SER)"
		sleep 0.1
		_t=$(( _t + 1 ))
	done
}

# The wizard is up: started once, and no word from media-init since (no
# outcome: it did not end).  Why not, appended to _why.
wizard_up() {
	_last=$(tr -d '\r' < "$SER" | grep -ao 'swm-install: .*' | tail -1)
	if [ "$_last" != "swm-install: wizard: started" ]; then
		_why="${_why:+$_why; }the wizard is not up"
		_why="$_why (last: ${_last:-none})"
	elif [ "$(grep -ac 'swm-install: wizard: started' "$SER")" != 1 ]; then
		_why="${_why:+$_why; }the wizard ended and started again"
	fi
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
	if ! awk -v w="$_w" 'BEGIN { exit !(w == 0) }'; then
		_why="${_why:+$_why; }white pixels (fraction $_w):"
		_why="$_why the palette did not take"
	fi
}

# <leg> <what it proved>: the leg's verdict, from _why.
verdict() {
	if [ -n "$_why" ]; then
		echo "shot-install-media[$1]: FAIL -- $_why"
		fails=$(( fails + 1 ))
	else
		echo "shot-install-media[$1]: PASS -- $2"
	fi
}

fails=0
SER="$OUTDIR/serial"
boot
# swminstall paints the splash, then says LOADING while it reads, verifies
# and starts the kernel.  The guest is paused there for the shot.  The
# serial proves the order (the splash, then LOADING, then media-init; the
# quiet kernel says nothing between); the shot counts only if nothing
# followed LOADING yet, so it is swminstall's screen, not media-init's.
until_serial 'LOADING' 60
"$W/qmp" "$W/qmp.sock" stop >/dev/null || die "qmp stop failed"
shot splash
_after=$(tr -d '\r' < "$SER" | sed -n '/LOADING/,$p' | sed 1d |
    grep -a '[[:alnum:]]' | head -3)
[ -z "$_after" ] ||
    _why="${_why:+$_why; }shot too late: the kernel had started ($_after)"
"$W/qmp" "$W/qmp.sock" cont >/dev/null || die "qmp cont failed"
verdict splash "swminstall's splash, green on black"

# The boot is quiet: the first screen is the page media-init draws, up
# while it asks for an address; nothing clears it after.
until_serial 'swm-install: acquiring address' 90
shot page
verdict page "the page, green on black"

until_serial 'swm-install: network: [^;]* on [[:alnum:]]*[[:cntrl:]]*$' 180
sleep 4
shot wizard
grep -aq 'swm-install: the scrotwmos installer' "$SER" ||
    _why="${_why:+$_why; }media-init never started"
wizard_up
verdict wizard "the banner and the wizard, green, the wizard up"

# Ctrl-C at the wizard's first question: a shell, nothing written.  man
# swmtool's pager (more) takes its keys: Space turns the page (the screen
# changes), q ends it, and the shell's exit starts the wizard again.
"$W/qmp" "$W/qmp.sock" key ctrl c >/dev/null || die "qmp key ctrl c failed"
until_serial 'swm-install: stopped: nothing was written' 30
sleep 1
"$W/qmp" "$W/qmp.sock" type "man swmtool" >/dev/null || die "qmp type failed"
sleep 3
shot man1
"$W/qmp" "$W/qmp.sock" key spc >/dev/null || die "qmp key spc failed"
sleep 2
shot man2
cmp -s "$W/man1.ppm" "$W/man2.ppm" &&
    _why="${_why:+$_why; }Space did not turn the man page"
"$W/qmp" "$W/qmp.sock" key q >/dev/null || die "qmp key q failed"
sleep 1
"$W/qmp" "$W/qmp.sock" type "exit" >/dev/null || die "qmp type failed"
_t=0
until [ "$(grep -ac 'swm-install: wizard: started' "$SER")" = 2 ] ||
    [ "$_t" -ge 300 ]; do
	sleep 0.1
	_t=$(( _t + 1 ))
done
[ "$(grep -ac 'swm-install: wizard: started' "$SER")" = 2 ] ||
    _why="${_why:+$_why; }q or exit did not reach the pager and the shell"
verdict man "Ctrl-C, a shell; man swmtool pages on Space, ends on q"

# The power button (ACPI, as the machine's) powers the installer off.
"$W/qmp" "$W/qmp.sock" powerdown >/dev/null || die "qmp powerdown failed"
_t=0
while kill -0 "$QPID" 2>/dev/null && [ "$_t" -lt 30 ]; do
	sleep 1
	_t=$(( _t + 1 ))
done
_why=
if kill -0 "$QPID" 2>/dev/null; then
	_why="still up 30 s after the power button"
elif ! grep -aq 'swm-install: the power button: powering off' "$SER"; then
	_why="off, but not by the watcher"
fi
verdict power "the power button powered it off"
stop

# The network again on Enter: the cable pulled from the first moment.
SER="$OUTDIR/serial-retry"
boot -S
_t=0
until [ -S "$W/qmp.sock" ]; do
	kill -0 "$QPID" 2>/dev/null || die "qemu exited before its QMP socket"
	[ "$_t" -lt 100 ] || die "no QMP socket in 10 s"
	sleep 0.1
	_t=$(( _t + 1 ))
done
"$W/qmp" "$W/qmp.sock" set_link nic0 off >/dev/null ||
    die "qmp set_link off failed"
"$W/qmp" "$W/qmp.sock" cont >/dev/null || die "qmp cont failed"
# dhcpcd waits 60 s for a lease.
until_serial 'swm-install: no address' 180
# The cable plugged, and Enter once media-init waits for it.
"$W/qmp" "$W/qmp.sock" set_link nic0 on >/dev/null ||
    die "qmp set_link on failed"
sleep 2
"$W/qmp" "$W/qmp.sock" key ret >/dev/null || die "qmp key ret failed"
until_serial 'swm-install: network: [^;]* on [[:alnum:]]*[[:cntrl:]]*$' 180
sleep 4
_why=
[ "$(grep -ac 'swm-install: acquiring address' "$SER")" = 2 ] ||
    _why="the network was not asked for twice"
wizard_up
verdict retry "no address with the link down; on Enter, the mirror"
stop

echo "shot-install-media: shots in $OUTDIR"
[ "$fails" -eq 0 ]
