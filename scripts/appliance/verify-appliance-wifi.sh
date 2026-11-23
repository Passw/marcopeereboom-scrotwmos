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
# verify-appliance-wifi.sh -- the net VM's Wi-Fi on the host's own card,
# in qemu.
#
# The host's Wi-Fi card (WIFI_HOST, alone in its IOMMU group) is lent to
# the boot by VFIO (regress/hostdev.sh) and given back after.  The
# installed disk boots with it and no wired NIC, so the net VM's PID 1
# starts its supplicant on the card.  One leg a run:
#   firmware: the card's firmware, which the install never picked: this
#     host's devices picked again by swmtool firmware refresh, as rescue
#     runs it on metal (installing.md), on the disk's ESP for marco's
#     world (marco and marcob); the net VM is given that set.
#   approve: F9 approves the card's "no ROM image" (the install never saw
#     it) on its row, with the world's password, the row opened kept
#     ($OUTDIR/f9-approve.ppm); the record is the world's, and the
#     running net VM ends and the next one is given it.
#   scan: the card given whole to the net VM, its supplicant started and
#     never ended; F5's screen is kept
#     ($OUTDIR/f5-scan.ppm): the caller reads the network's row off it,
#     as no log names a network; then F9 ($OUTDIR/f9.ppm).
#   join: F5, to WIFI_ROW, Enter, on a hidden row the name typed from the
#     file WIFI_NAME, Enter, the passphrase typed from the file WIFI_PASS
#     (never argv, the environment or a log), Enter; then the net VM's
#     lease on the card.
#   beside: the card and qemu's e1000e, the network saved by a join leg:
#     the wired lease first; F5 with the Wi-Fi beside it
#     ($OUTDIR/f5-beside.ppm); the cable out: the uplink the Wi-Fi's,
#     its lease on wifi0 ($OUTDIR/f5-cable-out.ppm); the cable back:
#     the wired one again, its lease; F5's W: the radio off
#     ($OUTDIR/f5-wifi-off.ppm), W again: on, its supplicant started;
#     then U through each uplink mode: Wi-Fi first, the uplink Wi-Fi with
#     the cable in ($OUTDIR/f5-wifi-first.ppm); wired only; Wi-Fi only;
#     both, multihome: wired carries ($OUTDIR/f5-both.ppm), the cable
#     out and Wi-Fi carries on its own lease, with no new one
#     ($OUTDIR/f5-both-out.ppm), the cable in and wired again; then
#     wired first again, as the world's settings started.
#   stick: the install media booted with the card and no wired NIC; its
#     network step: wifi, the network's number WIFI_NUM (read off
#     $OUTDIR/stick-list.ppm, or a scan leg's list), the passphrase from
#     WIFI_PASS; then the media's lease on the radio.  [image] is the
#     media, build/install-media.img by default, copied: never written.
#
# Needs qemu_console, KVM, OVMF, the installed disk of the install proof
# (make install-proof PHASE2=0), sudo -n for the card's lending, and
# a box whose card is alone in its group.  Not in check-all: make
# check-appliance-wifi runs each leg, a target (mk/proof.mk), each on the
# disk the leg before it left.
#
# usage: sh verify-appliance-wifi.sh firmware|approve|scan|join|beside|stick [image]
#            [outdir]
#   env: SWM_WPASS1  the marco slot's password, [a-z0-9]
#        SWM_WPASS2  firmware: the marcob slot's, [a-z0-9]
#        WIFI_HOST   the card (default 0000:03:00.0, a Rocket Lake desktop's QCA9377)
#        WIFI_WIRED  1: qemu's e1000e beside the card (the beside leg's
#                    always); the card is then 0000:02:00.0, approved
#                    apart: run approve with it first
#        WIFI_ROW    join: the network's row in F5's list, from 0, or
#                    from the end, -1 the last network (above the
#                    Other row); a weak network that
#                    comes and goes above it moves it (count from the
#                    side with none), and $OUTDIR/f5-joined.ppm names
#                    the network saved
#        WIFI_NUM    stick: the network's number in the wizard's list
#        WIFI_PASS   join, stick: the file whose first line is the
#                    passphrase
#        WIFI_NAME   join, a hidden row: the file whose first line is
#                    the network's name
set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
LEG=${1:-}
IMG=${2:-/var/tmp/swm-trunk-nic-disk.img}
[ "$LEG" != stick ] || IMG=${2:-$BUILD/install-media.img}
OUTDIR=${3:-/var/tmp/swmiso/shots/wifi}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
DRIVER="$BUILD/regress/qemu_console"
WIFI_HOST=${WIFI_HOST:-0000:03:00.0}
# The card in the boot: behind qemu_console's --hostdev root port, the
# only one with no --net.  With the wired NIC too (WIFI_WIRED=1, and the
# beside leg, which needs it) the NIC's port comes first, 0000:01:00.0
# as the install saw it, and the card is 0000:02:00.0: a device of its
# own to F9, so its approve leg runs with WIFI_WIRED=1 as well.
CARD=0000:01:00.0
[ "$LEG" = beside ] && WIFI_WIRED=1
[ "${WIFI_WIRED:-0}" != 1 ] || CARD=0000:02:00.0
export LD_PRELOAD=

die() {
	echo "verify-appliance-wifi: $*" >&2
	exit 1
}

# What the join's boot log measures: the lease after F5's save ($2 ms), the
# trunk's DMA pin of its RAM, the net VM's free memory as its supplicant
# starts, each kernel's "Run /init" (the dom0's first, then each guest's on
# its own clock).
measure() {
	echo "  measured: the lease ${2:-?} ms after F5's save"
	awk '
	    /vfio: guest RAM mapped for DMA/ {
		sub(/.*vfio: /, ""); print "  measured: the trunk: " $0 }
	    /net: memory available/ {
		sub(/.*net: /, ""); print "  measured: the net VM: " $0 }
	    /Run \/init as init process/ {
		n = split($0, f, "[][]"); v = f[n - 1]; gsub(/ /, "", v)
		t = t sep v; sep = ", " }
	    END { print "  measured: Run /init at " t \
		" s (the dom0, then each guest)" }' \
	    "$1"
}

[ "$(id -u)" -ne 0 ] || die "run as the user"
for f in "$IMG" "$DRIVER" "$OVMF" "$OVMF_VARS"; do
	[ -e "$f" ] || die "missing $f"
done
[ "$LEG" = stick ] || case ${SWM_WPASS1:-} in
'' | *[!a-z0-9]*) die "SWM_WPASS1 (marco) unset or not [a-z0-9]" ;;
esac
case $LEG in
approve | scan | beside) ;;
firmware)
	case ${SWM_WPASS2:-} in
	'' | *[!a-z0-9]*) die "firmware: SWM_WPASS2 (marcob) unset or not [a-z0-9]" ;;
	esac
	;;
join)
	case ${WIFI_ROW:-} in
	'' | - | -*[!0-9]* | [!-]*[!0-9]* | [!-0-9]*)
		die "join: WIFI_ROW unset or not a number" ;;
	-0) die "join: WIFI_ROW from the end starts at -1" ;;
	esac
	[ -r "${WIFI_PASS:-}" ] || die "join: WIFI_PASS is no readable file"
	[ -z "${WIFI_NAME:-}" ] || [ -r "$WIFI_NAME" ] ||
	    die "join: WIFI_NAME is no readable file"
	;;
stick)
	case ${WIFI_NUM:-} in
	'' | *[!0-9]*) die "stick: WIFI_NUM unset or not a number" ;;
	esac
	[ -r "${WIFI_PASS:-}" ] || die "stick: WIFI_PASS is no readable file"
	;;
*)	die "usage: verify-appliance-wifi.sh firmware|approve|scan|join|stick [image] [outdir]" ;;
esac

mkdir -p "$OUTDIR"
W=$(mktemp -d /var/tmp/swm-wifi-verify.XXXXXX)

# The refresh as root on the disk's ESP (its first partition), this
# host's /sys the machine, by the swmtool the media and rescue ship (the
# tree's has no device table: it picks no device's firmware); the
# world's passwords in a file of W's, gone with it.
if [ "$LEG" = firmware ]; then
	trap 'sudo -n rm -f "$W/pw"; rm -rf "$W"' EXIT
	trap 'exit 1' INT TERM HUP
	_log="$OUTDIR/firmware.log"
	# swmtool takes a file of its own user's, root's here: written by
	# root from stdin, never an argument.
	printf 'marco %s\nmarcob %s\n' "$SWM_WPASS1" "$SWM_WPASS2" |
	    sudo -n sh -c 'umask 077; cat > "$1"' sh "$W/pw" ||
	    die "firmware: no passwords file"
	# The ESP mounts at W's efi (SWM_EFI, the hook on a loop device).
	mkdir "$W/efi"
	sudo -n sh -c '
	    l=$(losetup -fP --show "$1") || exit 1
	    SWM_EFI=$4 "$2" firmware refresh --passwords "$3" --esp "${l}p1"
	    rc=$?
	    losetup -d "$l"
	    exit $rc' sh "$IMG" "$BUILD/static/swmtool" "$W/pw" "$W/efi" \
	    > "$_log" 2>&1
	_rc=$?
	_why=""
	[ "$_rc" = 0 ] || _why="rc=$_rc"
	[ -n "$_why" ] || ! grep -q "has no device table" "$_log" ||
	    _why="no device table: no device's firmware"
	[ -n "$_why" ] ||
	    grep -q "takes the new firmware\|takes it already" "$_log" ||
	    _why="the world takes no firmware"
	if [ -n "$_why" ]; then
		echo "verify-appliance-wifi[firmware]: FAIL ($_why); log $_log"
		exit 1
	fi
	echo "verify-appliance-wifi[firmware]: PASS; log $_log"
	exit 0
fi
. "$REPO/regress/hostdev.sh"
trap 'hostdev_back; rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
hostdev_take "$WIFI_HOST" || die "$WIFI_HOST: not lent"
cp "$OVMF_VARS" "$W/vars.fd"
_log="$OUTDIR/$LEG-boot.log"

# The stick: the media booted with the card and no wired NIC; its first
# question, the keyboard: us by Enter; then the task: dom0; its network
# step asks wired, wifi or none: wifi, the network's number WIFI_NUM, the
# passphrase typed from WIFI_PASS, on the screen's keyboard; DHCP at the
# address question; then the media's lease on the radio.  The list is on
# the screen alone ($OUTDIR/stick-list.ppm): no log names a network.
if [ "$LEG" = stick ]; then
	cp --reflink=auto --sparse=always "$IMG" "$W/media.img" ||
	    die "stick: no copy of $IMG"
	set --
	_n=$WIFI_NUM
	while [ -n "$_n" ]; do
		set -- "$@" --key "${_n%"${_n#?}"}"
		_n=${_n#?}
	done
	echo "verify-appliance-wifi[stick]: booting the media with $WIFI_HOST"
	timeout --foreground 900 "$DRIVER" --img "$W/media.img" --usb-disk \
	    --no-nic --hostdev "$WIFI_HOST" --ovmf "$OVMF" --vars "$W/vars.fd" \
	    --mem 4096 --done "swm-install: keyboards: " \
	    --timeout 300 --wait 2 --key ret \
	    --until-next "swm-install: install: update/dom0/byol" \
	    --wait 2 --key d --key o --key m --key 0 --key ret \
	    --until-next "swm-install: network: wired/wifi/none" \
	    --wait 2 --key w --key i --key f --key i --key ret \
	    --until "swm-install: Wi-Fi: " --until-next " networks" --wait 2 \
	    --keyshot "$OUTDIR/stick-list.ppm" "$@" --key ret --wait 2 \
	    --type-file "$WIFI_PASS" --key ret \
	    --until-next "swm-install: Wi-Fi: joined" \
	    --until-next "swm-install: network: address or dhcp" --wait 1 \
	    --key ret \
	    --until-next " on wl" --powerdown > "$_log" 2>&1
	_rc=$?
	tr -d '\r' < "$_log" > "$W/log"
	_why=""
	[ "$_rc" = 0 ] || _why="boot rc=$_rc"
	[ -n "$_why" ] || grep -aq "swm-install: Wi-Fi: joined" "$W/log" ||
	    _why="not joined"
	[ -n "$_why" ] || grep -aqE \
	    'swm-install: network: [0-9.]+/[0-9]+ on wl' "$W/log" ||
	    _why="no lease on the radio"
	[ -s "$OUTDIR/stick-list.ppm" ] && command -v magick > /dev/null 2>&1 &&
	    magick "$OUTDIR/stick-list.ppm" "$OUTDIR/stick-list.png" 2> /dev/null
	if [ -n "$_why" ]; then
		echo "verify-appliance-wifi[stick]: FAIL ($_why); log $_log"
		exit 1
	fi
	echo "verify-appliance-wifi[stick]: PASS; log $_log"
	exit 0
fi

# The leg's keys, after the session is up and the keyboard is the USB one.
set --
case $LEG in
approve)
	# F9 opens on its first row that waits, the card's: Enter opens it
	# (kept: $OUTDIR/f9-approve.ppm), Enter asks, the world's password
	# and Enter approve its ROM.
	set -- --key "meta_l f9" --wait 3 \
	    --key ret --wait 2 --keyshot "$OUTDIR/f9-approve.ppm" \
	    --key ret --wait 1 --type-env SWM_TEST_PASS \
	    --until "trunk: $CARD given whole" --wait 5
	;;
scan)
	set -- --until "trunk: $CARD given whole" --wait 30 \
	    --key "meta_l f5" --wait 5 --keyshot "$OUTDIR/f5-scan.ppm" \
	    --key "meta_l f9" --wait 5 --keyshot "$OUTDIR/f9.ppm"
	;;
join)
	set -- --until "trunk: $CARD given whole" --wait 30 \
	    --key "meta_l f5" --wait 5
	# A row from the end: past F5's last row (Down stops there; the
	# list is F5_WIFI_ROWS long at most, 49), then Up: -1 the last
	# network, above the Other row.
	case $WIFI_ROW in
	-*)	_n=49; _k=up; _end=$((-WIFI_ROW)) ;;
	*)	_n=0; _k=down; _end=$WIFI_ROW ;;
	esac
	_i=0
	while [ "$_i" -lt "$_n" ]; do
		set -- "$@" --key down
		_i=$((_i + 1))
	done
	_i=0
	while [ "$_i" -lt "$_end" ]; do
		set -- "$@" --key "$_k"
		_i=$((_i + 1))
	done
	# A hidden row asks the network's name before its passphrase.
	set -- "$@" --key ret --wait 1
	[ -z "${WIFI_NAME:-}" ] ||
	    set -- "$@" --type-file "$WIFI_NAME" --wait 1
	# --until, not --until-next: the lease can come while the passphrase
	# step still drains the console, before a next step's start.
	set -- "$@" --type-file "$WIFI_PASS" \
	    --until "trunk: the uplink holds a lease" \
	    --keyshot "$OUTDIR/f5-joined.ppm"
	;;
beside)
	# Each step's line in the net VM's own words; --until-next, so a
	# line is this step's, not one before it.
	set -- --until "trunk: $CARD given whole" \
	    --until "trunk: the uplink holds a lease" --wait 40 \
	    --key "meta_l f5" --wait 3 --keyshot "$OUTDIR/f5-beside.ppm" \
	    --cable-out --until-next "net: uplink: Wi-Fi (wifi0)" \
	    --until-next "net: dhcp: wifi0 " --wait 2 \
	    --keyshot "$OUTDIR/f5-cable-out.ppm" \
	    --cable-in --until-next "net: uplink: wired (" \
	    --until-next "net: dhcp: e" --wait 2 \
	    --key w --until "net: wifi: the radio off" --wait 2 \
	    --keyshot "$OUTDIR/f5-wifi-off.ppm" \
	    --key w --until "net: wifi: the radio on" \
	    --until-next "net: wifi: the supplicant started" --wait 2 \
	    --key u --until "net: uplink: Wi-Fi first" \
	    --until-next "net: uplink: Wi-Fi (wifi0)" \
	    --until-next "net: dhcp: wifi0 " --wait 2 \
	    --keyshot "$OUTDIR/f5-wifi-first.ppm" \
	    --key u --until "net: uplink: wired only" \
	    --until-next "net: uplink: wired (" \
	    --key u --until "net: uplink: Wi-Fi only" \
	    --until-next "net: uplink: Wi-Fi (wifi0)" \
	    --key u --until "net: uplink: both" \
	    --until-next "net: uplink: wired (" --wait 3 \
	    --keyshot "$OUTDIR/f5-both.ppm" \
	    --cable-out --until-next "net: uplink: Wi-Fi (wifi0), the other" \
	    --wait 2 --keyshot "$OUTDIR/f5-both-out.ppm" \
	    --cable-in --until-next "net: uplink: wired (" \
	    --key u --wait 3
	;;
esac

_nic="--no-nic"
[ "${WIFI_WIRED:-0}" != 1 ] || _nic="--net --nic e1000e"
echo "verify-appliance-wifi[$LEG]: booting with $WIFI_HOST"
# shellcheck disable=SC2086
SWM_TEST_PASS="$SWM_WPASS1" timeout --foreground 1800 "$DRIVER" \
    --img "$IMG" --nvme-disk $_nic --hostdev "$WIFI_HOST" --viommu \
    --aw-bits 39 --ovmf "$OVMF" --vars "$W/vars.fd" --mem 6144 --usb-kbd \
    --expect "username: " --send marco \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "session ab: launched" --nogo "launch failed" --timeout 300 \
    --settle 12 --until "new keyboard 'QEMU QEMU USB Keyboard'" \
    --key esc "$@" --powerdown > "$_log" 2>&1
_rc=$?

tr -d '\r' < "$_log" > "$W/log"
_why=""
[ "$_rc" = 0 ] || _why="boot rc=$_rc"
case $LEG in
approve)
	[ -n "$_why" ] || grep -aq "gpu: $CARD: approved in F9, recorded" \
	    "$W/log" || _why="F9 did not approve $CARD"
	# The trunk up before the approval: ended, the next one takes it.
	[ -n "$_why" ] || grep -aq "trunk: $CARD given whole" "$W/log" ||
	    _why="the approved card was not given to the net VM"
	;;
scan)
	[ -n "$_why" ] || grep -aq "trunk: $CARD given whole" "$W/log" ||
	    _why="the net VM was not given $CARD"
	[ -n "$_why" ] || grep -aq "net: wifi: the supplicant started" "$W/log" ||
	    _why="no supplicant"
	[ -n "$_why" ] || ! grep -aq "net: wifi: the supplicant ended" \
	    "$W/log" || _why="the supplicant ended"
	[ -n "$_why" ] || [ -s "$OUTDIR/f5-scan.ppm" ] || _why="no F5 shot"
	;;
join)
	[ -n "$_why" ] || grep -aq "qemu_console: typed $WIFI_PASS" \
	    "$W/log" || _why="the passphrase was not typed"
	[ -n "$_why" ] || grep -aqE 'net: dhcp: wifi0 [0-9.]+/[0-9]+, ' \
	    "$W/log" ||
	    _why="no lease on the card (the network saved: f5-joined.ppm)"
	# F5's save sends the choice at once, on the last scan: the lease
	# a carrier tick, a DHCP backoff and the server's answer after it,
	# not a scan interval (some 30 s on the QCA9377).  A lease before
	# the save is a disk whose world has the network saved already: the
	# leg needs one where it is new (firmware, approve, scan, join).  The
	# dom0's lines alone ("] init: "), never qemu_console's that quote one.
	_ms=$(awk -F'[][]' '
	    /\] init: trunk: the uplink holds a lease/ && s == "" { b = 1 }
	    /\] init: monitor: wifi: the networks saved/ { s = $2 }
	    s != "" && /\] init: trunk: the uplink holds a lease/ {
		l = $2; exit }
	    END { if (b) print "saved"
		else if (s != "" && l != "") printf "%d", (l - s) * 1000 }' \
	    "$W/log")
	[ -n "$_why" ] || [ "$_ms" != saved ] ||
	    _why="a lease before F5's save: the network was saved already"
	[ -n "$_why" ] || [ "${_ms:-99999}" -le 15000 ] ||
	    _why="the lease ${_ms:-never} ms after the save, not 15000"
	measure "$W/log" "${_ms%saved}"
	;;
beside)
	# In order, each after the last: the net VM's lines alone.
	for _l in "trunk: $CARD given whole" \
	    "qemu_console: the cable out" "net: uplink: Wi-Fi (wifi0)" \
	    "net: dhcp: wifi0 " "qemu_console: the cable in" \
	    "net: uplink: wired (" "net: dhcp: e" "net: wifi: the radio off" \
	    "net: wifi: the radio on" "net: wifi: the supplicant started" \
	    "net: uplink: Wi-Fi first" "net: uplink: Wi-Fi (wifi0)" \
	    "net: dhcp: wifi0 " "net: uplink: wired only" \
	    "net: uplink: wired (" "net: uplink: Wi-Fi only" \
	    "net: uplink: Wi-Fi (wifi0)" "net: uplink: both" \
	    "net: uplink: wired (" "qemu_console: the cable out" \
	    "net: uplink: Wi-Fi (wifi0), the other leased" \
	    "qemu_console: the cable in" "net: uplink: wired (" \
	    "net: uplink: wired first"; do
		[ -n "$_why" ] && break
		_at=$(grep -anF "$_l" "$W/log" |
		    awk -F: -v a="${_at:-0}" '$1 > a { print $1; exit }')
		[ -n "$_at" ] || _why="no \"$_l\" after the step before"
	done
	# Multihome's failover on the lease Wi-Fi held: no new one first.
	_o=$(grep -anF "qemu_console: the cable out" "$W/log" | tail -1 |
	    cut -d: -f1)
	_s=$(grep -anF "net: uplink: Wi-Fi (wifi0), the other leased" \
	    "$W/log" | head -1 | cut -d: -f1)
	[ -n "$_why" ] || ! sed -n "${_o},${_s}p" "$W/log" |
	    grep -aqF "net: dhcp: wifi0 " ||
	    _why="multihome waited for a new Wi-Fi lease"
	# Nor did the monitor see the uplink without a lease, cable out.
	_i=$(grep -anF "qemu_console: the cable in" "$W/log" | tail -1 |
	    cut -d: -f1)
	[ -n "$_why" ] || ! sed -n "${_o},${_i}p" "$W/log" |
	    grep -aqF "trunk: the uplink has no lease" ||
	    _why="multihome's uplink was without a lease, cable out"
	;;
esac
for _s in "$OUTDIR"/f5-*.ppm; do
	[ -s "$_s" ] && command -v magick > /dev/null 2>&1 &&
	    magick "$_s" "${_s%.ppm}.png" 2> /dev/null
done
if [ -n "$_why" ]; then
	echo "verify-appliance-wifi[$LEG]: FAIL ($_why); log $_log"
	exit 1
fi
echo "verify-appliance-wifi[$LEG]: PASS; log $_log"
