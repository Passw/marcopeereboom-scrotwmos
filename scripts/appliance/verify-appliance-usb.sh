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
# verify-appliance-usb.sh -- boot the M7 appliance USB image (mk-appliance-
# usb.sh) in qemu as ONE disk, exactly what gets dd'd to the stick, once per
# slot.  Each boot proves the whole chain for that slot:
#   swmstub: username + password -> unwrap that world's master -> decrypt +
#     verify the UKI named for that username -> open the world's sealed disk
#     key -> the handoff, served to the kernel as an appended initrd; the
#     kernel loads it, and the monitor consumes it with no read, zero or
#     unlink failure;
#   the UKI is the slot's own: its baked bar color is on the bar (so marco
#     and marcob, one master, boot different UKIs);
#   dom0 monitor: opens the LUKS2 swmdata (FDE) with the disk key, then the
#     world's session image with keys_data_key(master, <session>) -- marco
#     and marcob both open "ab", so they hold the same master;
#   the container launches from the decrypted image; foot + gvim spawn;
#   the lock screen: lock, a wrong password is denied, the slot password
#     is granted, and the screen changes each time (shots compared).
# Then one negative boot: a world's username with another world's password
# must fail at the stub ("unlock failed").
#
# The first slot ends with the power button, and the boot log (boot_log = 1)
# is read back off the image's swmdata (read-boot-log.sh, via sudo -n).
#
# Run as the USER; the image is the user's.  The log read-back needs sudo -n.
#
# usage: sh verify-appliance-usb.sh [image] [outdir]
#   env: SWM_WPASS1..4  the slot passwords (marco marcob decoy rescue),
#                       [a-z0-9] only (the lock leg types them)
set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
IMG=${1:-$BUILD/appliance-usb-m7.img}
OUTDIR=${2:-/var/tmp/swmiso/shots/usb-m7}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
DRIVER="$BUILD/regress/qemu_console"
# username:session:bar color -- as mk-appliance-usb.sh bakes them.
SLOTS="marco:ab:2e8bc0 marcob:ab:8b2e2e decoy:decoy:8b7d2e rescue:rescue:2e8b57"
export LD_PRELOAD=

[ "$(id -u)" -ne 0 ] || { echo "verify-appliance-usb: run as the user" >&2; exit 1; }
for f in "$IMG" "$DRIVER" "$OVMF" "$OVMF_VARS"; do
	[ -e "$f" ] || { echo "verify-appliance-usb: missing $f" >&2; exit 1; }
done
_n=1
for _s in $SLOTS; do
	_u=${_s%%:*}
	eval "_p=\${SWM_WPASS$_n:-}"
	case $_p in
	'' | *[!a-z0-9]*)
		echo "verify-appliance-usb: SWM_WPASS$_n ($_u) unset or not [a-z0-9]" >&2
		exit 1 ;;
	esac
	_n=$(( _n + 1 ))
done
mkdir -p "$OUTDIR"
KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"
W=$(mktemp -d /var/tmp/swm-usb-verify.XXXXXX)
trap 'rm -rf "$W"' EXIT INT TERM HUP

fails=0
shot_differs() { cmp -s "$1" "$2"; [ $? -eq 1 ]; }
# The RGB hex of pixel (1275, 8) of a P6 1280x800 shot: the bar, right of
# its text, so the bar color the UKI's dom0.conf baked in.
bar_rgb() {
	[ "$(head -c 16 "$1")" = "$(printf 'P6\n1280 800\n255\n')" ] || return
	dd if="$1" bs=1 skip=$(( 16 + (8 * 1280 + 1275) * 3 )) count=3 \
	    2>/dev/null | od -An -tx1 | tr -d ' \n'
}

# <boot log>: the boot handoff (an appended initrd).  The kernel got an
# initrd (the stub's LoadFile2 is its only source: the signed cmdline has no
# initrd=), unpacked it and freed its pages, with init_on_free on; then the
# monitor consumed it: read, zeroed and unlinked /swm-handoff.  Any other
# "monitor keys:" line is a failure to read, zero or unlink it.  (The EFI
# stub's own "Loaded initrd from LINUX_EFI_INITRD_MEDIA_GUID" line is
# efi_info, below its default loglevel, so it is not on the console.)
# Prints why it failed, or nothing.
handoff_why() {
	_hl="$W/handoff.log"
	_ok='monitor keys: boot handoff consumed$'
	tr -d '\r' < "$1" > "$_hl"
	if ! grep -aq 'RAMDISK: \[mem ' "$_hl" ||
	    ! grep -aq 'Unpacking initramfs\.\.\.' "$_hl"; then
		echo "the kernel got no handoff initrd"
	elif grep -aqE 'Initramfs unpacking failed|Failed to load initrd' \
	    "$_hl"; then
		echo "the kernel failed the handoff initrd"
	elif ! grep -aq 'Freeing initrd memory: ' "$_hl"; then
		echo "the kernel did not free the initrd pages"
	elif ! grep -aq 'mem auto-init: .*heap free:on' "$_hl"; then
		echo "init_on_free is not on"
	elif grep -a 'monitor keys:' "$_hl" | grep -avq "$_ok"; then
		echo "handoff error: $(grep -a 'monitor keys:' "$_hl" |
		    grep -av "$_ok" | head -1)"
	elif ! grep -aq "$_ok" "$_hl"; then
		echo "the monitor did not consume the handoff"
	fi
}

# <user> <session> <bar rgb> <password-env> [powerdown]: boot, unlock,
# launch, lock leg.  With powerdown, end with the power button instead of a
# kill, and prove boot_log left the kernel log on swmdata.
boot_world() {
	_u=$1; _ss=$2; _rgb=$3; _pv=$4; _pd=${5:-}
	if [ -n "$_pd" ]; then
		_end="--keyshot $OUTDIR/$_u.ppm --powerdown"
	else
		_end="--shot $OUTDIR/$_u.ppm"
	fi
	_log="$OUTDIR/$_u-boot.log"
	_desk="$OUTDIR/$_u-desktop.ppm"; _lock="$OUTDIR/$_u-locked.ppm"
	_deny="$OUTDIR/$_u-denied.ppm"; _shot="$OUTDIR/$_u.ppm"
	rm -f "$_desk" "$_lock" "$_deny" "$_shot"
	cp "$OVMF_VARS" "$W/vars.fd"
	echo "verify-appliance-usb[$_u]: booting"
	eval "SWM_TEST_PASS=\$$_pv"
	SWM_TEST_PASS="$SWM_TEST_PASS" SWM_TEST_WRONG="wrong${SWM_TEST_PASS}x" \
	    timeout 420 "$DRIVER" --img "$IMG" --ovmf "$OVMF" \
	    --vars "$W/vars.fd" $KVM --mem 3072 \
	    --expect "username: " --send "$_u" \
	    --expect "password: " --send-env SWM_TEST_PASS \
	    --done "session $_ss: launched" --nogo "launch failed" --timeout 300 \
	    --settle 12 \
	    --key "meta_l shift ret" --key "meta_l shift g" --keyshot "$_desk" \
	    --key "meta_l shift delete" --keyshot "$_lock" \
	    --type-env SWM_TEST_WRONG --keyshot "$_deny" \
	    --type-env SWM_TEST_PASS $_end > "$_log" 2>&1
	_rc=$?
	_why=""
	[ "$_rc" = 0 ] || _why="boot rc=$_rc"
	[ -n "$_why" ] || _why=$(handoff_why "$_log")
	[ -n "$_why" ] || grep -aq 'mounted LABEL=swmdata .*crypt' "$_log" ||
	    _why="swmdata not opened FDE"
	[ -n "$_why" ] || [ "$(bar_rgb "$_desk")" = "$_rgb" ] ||
	    _why="bar $(bar_rgb "$_desk"), not this UKI's $_rgb"
	if [ -z "$_why" ]; then
		_v=$(tr -d '\r' < "$_log" |
		    grep -aE 'monitor: screen unlock (granted|denied( \([a-z ]+\))?)$' |
		    sed 's/.*monitor: screen unlock //' | tr '\n' ',')
		[ "$_v" = "denied,granted," ] || _why="lock verdicts '$_v'"
	fi
	[ -n "$_why" ] || shot_differs "$_desk" "$_lock" ||
	    _why="the locked shot is the desktop"
	[ -n "$_why" ] || shot_differs "$_shot" "$_lock" ||
	    _why="still locked after the grant"
	if [ -z "$_why" ] && [ -n "$_pd" ]; then
		rm -rf "$W/bootlog"
		sudo -n env SWM_WPASS="$SWM_TEST_PASS" sh \
		    "$REPO/scripts/appliance/read-boot-log.sh" "$IMG" "$_u" \
		    "$W/bootlog" > "$W/readlog.out" 2>&1
		if ! cat "$W"/bootlog/boot-*.log 2>/dev/null |
		    grep -aq "session $_ss: launched" ||
		    ! cat "$W"/bootlog/boot-*.log | grep -aq "screen unlock granted"; then
			_why="no boot log with the session and the lock on swmdata"
		else
			cp "$W"/bootlog/boot-*.log "$OUTDIR/"
		fi
	fi
	if [ -n "$_why" ]; then
		echo "verify-appliance-usb[$_u]: FAIL ($_why); log $_log"
		fails=$(( fails + 1 ))
		return
	fi
	if command -v magick >/dev/null 2>&1; then
		for _s in "$_desk" "$_lock" "$_deny" "$_shot"; do
			magick "$_s" "${_s%.ppm}.png" 2>/dev/null
		done
	fi
	echo "verify-appliance-usb[$_u]: PASS -- handoff initrd consumed, its own UKI (bar #$_rgb), FDE swmdata + image '$_ss', lock denied then granted"
}

_n=1
for _sl in $SLOTS; do
	_r=${_sl#*:}
	# The first slot ends with the power button: the boot_log proof.
	boot_world "${_sl%%:*}" "${_r%%:*}" "${_sl##*:}" "SWM_WPASS$_n" \
	    "$([ "$_n" = 1 ] && echo powerdown)"
	_n=$(( _n + 1 ))
done

# A world's name with another world's password: the stub refuses, generically.
cp "$OVMF_VARS" "$W/vars.fd"
echo "verify-appliance-usb[marco+decoy-pass]: booting (must be refused)"
SWM_TEST_PASS="$SWM_WPASS3" timeout 200 "$DRIVER" --img "$IMG" \
    --ovmf "$OVMF" --vars "$W/vars.fd" $KVM \
    --expect "username: " --send marco \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "unlock failed" --nogo "ACCESS GRANTED" --timeout 150 \
    > "$OUTDIR/crossed-boot.log" 2>&1
if [ $? = 0 ]; then
	echo "verify-appliance-usb[crossed]: PASS -- marco + decoy's password refused at the stub"
else
	echo "verify-appliance-usb[crossed]: FAIL -- see $OUTDIR/crossed-boot.log"
	fails=$(( fails + 1 ))
fi

[ "$fails" -eq 0 ] || { echo "verify-appliance-usb: $fails FAILED"; exit 1; }
echo "verify-appliance-usb: ALL PASS; shots in $OUTDIR"
