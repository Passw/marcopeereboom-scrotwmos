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
# The first question is the keyboard (us by Enter), then the task
# (dom0 typed; Enter is update), then the network (wired by Enter), then
# the address.  Then Ctrl-C at the wizard: stopped, nothing written, and
# Enter asks the keyboard and the task again; Ctrl-C at the task, a
# shell, and man swmtool paged by Space and ended by q; the shell's exit
# asks the keyboard and the task again, and the network, up, is not.
# Then the power button (ACPI, by QMP), which must power it off.  Each
# shot must be green on black: green pixels, and no white one (the
# palette took).  The splash must come before media-init said a word, the
# wizard after.  The shots are kept as PNGs.
#
# Then the network's retry, a second boot: the NIC's link is down from
# the first instruction (the guest started paused, the link cut, then
# run).  Ctrl-C at the network question: a shell, as at the wizard's;
# its exit asks the keyboard and the task again.  Then media-init must
# say it has no address and ask the network again, none offered: none,
# and the install is not started (NO NETWORK) but the keyboard and the
# task asked again; with the link up, wired, it must take an address,
# reach the mirror and start the wizard.  Each boot takes DHCP at the
# address question, by Enter.
#
# Then an address typed in, a third boot: one with no prefix refused and
# asked again; the address, its route and a name server not there, the
# mirror not found and the address taken off; the network asked again,
# then the address again with a name server that answers; no lease asked
# for, the wizard started.
#
# Then update with no network, a fourth boot: the keyboard de, loaded
# at once (byol typed by its US keys gives bzol, refused), Enter at
# the task asked again (update), none; swmtool update runs (no wizard)
# and, on a blank disk, finds no partition labelled ESP (the stick's
# FAT is SWMINSTALL): it exits 3, nothing written, before any question
# (upgrade.c esp_of), STOPPED, a shell.
#
# usage: sh scripts/appliance/shot-install-media.sh [outdir] [boot]
#   boot: one boot alone, as make check-appliance-media runs each, a
#         target (mk/proof.mk): shots, retry, static or update.  None:
#         all four.
#   env: MEDIA  the media image (default build/install-media.img)

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
MEDIA="${MEDIA:-$BUILD/install-media.img}"
OUTDIR="${1:-$BUILD/install-media-shots}"
STAGE="${2:-all}"
BOOTS="shots retry static update"
case " all $BOOTS " in
*" $STAGE "*) ;;
*)	echo "shot-install-media: no boot $STAGE" >&2; exit 2 ;;
esac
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
W=$(mktemp -d /var/tmp/swm-media-shot.XXXXXX)
QPID=
cleanup() {
	[ -z "$QPID" ] || kill "$QPID" 2>/dev/null || true
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
QMP="$BUILD/regress/qmp"
[ -x "$QMP" ] || die "missing $QMP (make regress-tools)"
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

# <marker> <n>: Enter at the nth question the serial names.
enter_at() {
	until_count "$1" "$2" 120
	sleep 0.5
	"$QMP" "$W/qmp.sock" key ret >/dev/null || die "qmp key ret failed"
}

# The keyboard, the task and the network questions, as the serial names
# them.
KBDQ='swm-install: keyboards: '
TASK='swm-install: install: update/dom0/byol'
NETQ='swm-install: network: wired/'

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

# <marker> <n> <seconds>: wait for the serial to say it the nth time.
until_count() {
	_t=0
	while _c=$(grep -ac "$1" "$SER" 2>/dev/null); [ "${_c:-0}" -lt "$2" ]; do
		kill -0 "$QPID" 2>/dev/null || die "qemu exited before '$1' $2"
		[ "$_t" -lt "$(( $3 * 10 ))" ] ||
		    die "no '$1' $2 in $3 s (see $SER)"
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
	"$QMP" "$W/qmp.sock" shot "$W/$1.ppm" >/dev/null ||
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

# <marker> <n> <text>: the nth question, answered (type ends with Enter).
answer() {
	until_count "$1" "$2" 120
	sleep 0.5
	"$QMP" "$W/qmp.sock" type "$3" >/dev/null || die "qmp type failed"
}

# <n>: the nth keyboard (Enter: us) and task questions, dom0 the task.
dom0_at() {
	enter_at "$KBDQ" "$1"
	answer "$TASK" "$1" dom0
}

fails=0
leg_shots() {
	SER="$OUTDIR/serial"
	# This boot's serial and shots only: an old one would answer the waits.
	rm -f "$SER" "$OUTDIR"/*.png
	boot
	# swminstall paints the splash, then says LOADING while it reads, verifies
	# and starts the kernel.  The guest is paused there for the shot.  The
	# serial proves the order (the splash, then LOADING, then media-init; the
	# quiet kernel says nothing between); the shot counts only if nothing
	# followed LOADING yet, so it is swminstall's screen, not media-init's.
	until_serial 'LOADING' 60
	"$QMP" "$W/qmp.sock" stop >/dev/null || die "qmp stop failed"
	shot splash
	_after=$(tr -d '\r' < "$SER" | sed -n '/LOADING/,$p' | sed 1d |
	    grep -a '[[:alnum:]]' | head -3)
	[ -z "$_after" ] ||
	    _why="${_why:+$_why; }shot too late: the kernel had started ($_after)"
	"$QMP" "$W/qmp.sock" cont >/dev/null || die "qmp cont failed"
	verdict splash "swminstall's splash, green on black"

	# The boot is quiet: the first screen is the page media-init draws, up
	# while it asks the keyboard, the task, the network and the address;
	# nothing clears it after.  us, dom0, wired and DHCP.
	dom0_at 1
	enter_at "$NETQ" 1
	enter_at 'swm-install: network: address or dhcp' 1
	until_serial 'swm-install: acquiring address' 30
	shot page
	verdict page "the page, green on black"

	until_serial 'swm-install: network: [^;]* on [[:alnum:]]*[[:cntrl:]]*$' 180
	sleep 4
	shot wizard
	grep -aq 'swm-install: scrotwmos installer' "$SER" ||
	    _why="${_why:+$_why; }media-init never started"
	wizard_up
	verdict wizard "the banner and the wizard, green, the wizard up"

	# Ctrl-C at the wizard's first question: stopped, nothing written, and
	# Enter asks the keyboard and the task again.  Ctrl-C at the task: a
	# shell.  man
	# swmtool's pager (more) takes its keys: Space turns the page (the screen
	# changes), q ends it, and the shell's exit starts the wizard again.
	"$QMP" "$W/qmp.sock" key ctrl c >/dev/null || die "qmp key ctrl c failed"
	until_serial 'swm-install: STOPPED: nothing written' 30
	sleep 1
	"$QMP" "$W/qmp.sock" key ret >/dev/null || die "qmp key ret failed"
	enter_at "$KBDQ" 2
	until_count "$TASK" 2 30
	sleep 0.5
	"$QMP" "$W/qmp.sock" key ctrl c >/dev/null || die "qmp key ctrl c failed"
	until_serial 'swm-install: SHELL: exit to restart wizard' 30
	sleep 1
	"$QMP" "$W/qmp.sock" type "man swmtool" >/dev/null || die "qmp type failed"
	sleep 3
	shot man1
	"$QMP" "$W/qmp.sock" key spc >/dev/null || die "qmp key spc failed"
	sleep 2
	shot man2
	cmp -s "$W/man1.ppm" "$W/man2.ppm" &&
	    _why="${_why:+$_why; }Space did not turn the man page"
	"$QMP" "$W/qmp.sock" key q >/dev/null || die "qmp key q failed"
	sleep 1
	"$QMP" "$W/qmp.sock" type "exit" >/dev/null || die "qmp type failed"
	dom0_at 3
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
	"$QMP" "$W/qmp.sock" powerdown >/dev/null || die "qmp powerdown failed"
	_t=0
	while kill -0 "$QPID" 2>/dev/null && [ "$_t" -lt 30 ]; do
		sleep 1
		_t=$(( _t + 1 ))
	done
	_why=
	if kill -0 "$QPID" 2>/dev/null; then
		_why="still up 30 s after the power button"
	elif ! grep -aq 'swm-install: POWER BUTTON: powering off' "$SER"; then
		_why="off, but not by the watcher"
	fi
	verdict power "the power button powered it off"
	stop
}

# The network again on Enter: the cable pulled from the first moment.
leg_retry() {
	SER="$OUTDIR/serial-retry"
	rm -f "$SER"
	boot -S
	_t=0
	until [ -S "$W/qmp.sock" ]; do
		kill -0 "$QPID" 2>/dev/null || die "qemu exited before its QMP socket"
		[ "$_t" -lt 100 ] || die "no QMP socket in 10 s"
		sleep 0.1
		_t=$(( _t + 1 ))
	done
	"$QMP" "$W/qmp.sock" set_link nic0 off >/dev/null ||
	    die "qmp set_link off failed"
	"$QMP" "$W/qmp.sock" cont >/dev/null || die "qmp cont failed"
	# dom0; Ctrl-C at the network question: a shell; its exit, the keyboard and
	# the task again.
	_why=
	dom0_at 1
	until_count "$NETQ" 1 120
	sleep 0.5
	"$QMP" "$W/qmp.sock" key ctrl c >/dev/null || die "qmp key ctrl c failed"
	until_serial 'swm-install: STOPPED: nothing written' 30
	sleep 1
	"$QMP" "$W/qmp.sock" type "exit" >/dev/null || die "qmp type failed"
	dom0_at 2
	# Wired, DHCP, then dhcpcd waits 12 s for a lease (DHCP_WAIT).
	enter_at "$NETQ" 2
	enter_at 'swm-install: network: address or dhcp' 1
	until_serial 'swm-install: no address' 180
	# The network asked again: none; an install needs it: the task again.
	until_count "$NETQ" 3 30
	grep -a "$NETQ" "$SER" | tail -1 | grep -aq '/none' ||
	    _why="none not offered after no address"
	sleep 0.5
	"$QMP" "$W/qmp.sock" type "none" >/dev/null || die "qmp type failed"
	until_serial 'swm-install: NO NETWORK: MIRROR NEEDED' 30
	# The cable plugged; dom0, wired, DHCP again.
	"$QMP" "$W/qmp.sock" set_link nic0 on >/dev/null ||
	    die "qmp set_link on failed"
	dom0_at 3
	enter_at "$NETQ" 4
	enter_at 'swm-install: network: address or dhcp' 2
	until_serial 'swm-install: network: [^;]* on [[:alnum:]]*[[:cntrl:]]*$' 180
	sleep 4
	[ "$(grep -ac 'swm-install: acquiring address' "$SER")" = 2 ] ||
	    _why="${_why:+$_why; }the network was not asked for twice"
	[ "$(grep -ac 'swm-install: STOPPED: nothing written' "$SER")" = 1 ] ||
	    _why="${_why:+$_why; }Ctrl-C at the network gave no shell"
	wizard_up
	verdict retry "Ctrl-C at the network, a shell; no address, none; the mirror"
	stop
}

# An address typed in, qemu's user network's.  One with no prefix first,
# refused and asked again.  Then 10.0.2.15/24, the route 10.0.2.2 and a
# name server that is not there, 10.0.2.99: the mirror's name is not
# found, so the typed name server is the one asked; the address is taken
# off, and Enter asks again.  Then the same address -- put on again, so
# the first was taken off -- with qemu's name server, 10.0.2.3: the
# mirror answers and the wizard starts.  No lease is asked for.
leg_static() {
	SER="$OUTDIR/serial-static"
	rm -f "$SER"
	boot
	dom0_at 1
	enter_at "$NETQ" 1
	answer 'swm-install: network: address or dhcp' 1 10.0.2.15
	answer 'swm-install: network: address or dhcp' 2 10.0.2.15/24
	answer 'swm-install: network: route' 1 10.0.2.2
	answer 'swm-install: network: dns' 1 10.0.2.99
	until_serial 'swm-install: MIRROR: no answer' 180
	enter_at "$NETQ" 2
	answer 'swm-install: network: address or dhcp' 3 10.0.2.15/24
	answer 'swm-install: network: route' 2 10.0.2.2
	answer 'swm-install: network: dns' 2 10.0.2.3
	until_count 'swm-install: network: [^;]* on [[:alnum:]]*[[:cntrl:]]*$' 2 180
	sleep 4
	_why=
	grep -aq 'swm-install: address: 10.0.2.15: a.b.c.d/n' "$SER" ||
	    _why="the address with no prefix was not refused"
	grep -aq 'swm-install: network: 10.0.2.15/24 via 10.0.2.2, dns 10.0.2.99' \
	    "$SER" || _why="${_why:+$_why; }the first typed address was not put on"
	grep -aq 'swm-install: MIRROR: no answer' "$SER" ||
	    _why="${_why:+$_why; }the mirror answered by a name server not there"
	grep -aq 'swm-install: network: 10.0.2.15/24 via 10.0.2.2, dns 10.0.2.3' \
	    "$SER" || _why="${_why:+$_why; }the address was not put on again"
	! grep -aq 'swm-install: address: 10.0.2.15/24 via 10.0.2.2: refused' \
	    "$SER" || _why="${_why:+$_why; }the first address was not taken off"
	! grep -aq 'swm-install: acquiring address' "$SER" ||
	    _why="${_why:+$_why; }a lease was asked for"
	wizard_up
	verdict static "an address typed in, its route and name server; the mirror"
	stop
}

# The keyboard de, the console in it at once: the keys US names byol
# give bzol there (y and z change places), refused, the task asked again;
# Enter there is update, the default.  Then no network: swmtool update
# runs, no wizard; a blank disk has no ESP: exit 3, nothing written,
# before any question; STOPPED, a shell.
leg_update() {
	SER="$OUTDIR/serial-update"
	rm -f "$SER"
	boot
	answer "$KBDQ" 1 de
	answer "$TASK" 1 byol
	enter_at "$TASK" 2
	answer "$NETQ" 1 none
	until_serial 'swm-install: STOPPED: nothing written (exit 3)' 60
	_why=
	grep -aq 'swm-install: keyboard: de' "$SER" ||
	    _why="the keyboard de was not loaded"
	! grep -aq 'swm-install: install: byol' "$SER" ||
	    _why="${_why:+$_why; }byol taken: the console not in de"
	grep -aq 'swm-install: install: update' "$SER" ||
	    _why="${_why:+$_why; }the task was not update"
	grep -aq 'swm-install: update: started' "$SER" ||
	    _why="${_why:+$_why; }swmtool update did not start"
	! grep -aq 'swm-install: acquiring address\|swm-install: wizard: started' \
	    "$SER" || _why="${_why:+$_why; }an address or the wizard was asked"
	verdict update "keyboard de at once; Enter is update; network none: no wizard"
	stop
}

for _s in $BOOTS; do
	[ "$STAGE" = all ] || [ "$STAGE" = "$_s" ] || continue
	leg_$_s
done
echo "shot-install-media: shots in $OUTDIR"
[ "$fails" -eq 0 ]
