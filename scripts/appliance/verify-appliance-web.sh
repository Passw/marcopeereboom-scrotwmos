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
# verify-appliance-web.sh -- the stick image on the real internet, in qemu.
#
# A test of its own, not a leg of verify-appliance-usb.sh: it needs this
# box online, and the proof must not.  The first slot (marco) boots as the
# proof boots it, on qemu's user network (qemu_console --net), which NATs
# out through this box.  In the session:
#   MOD+Shift+F11 looks up en.wikipedia.org through the dom0's resolver
#     file (qemu's 10.0.2.3, which asks this box's resolver) and fetches
#     the Main Page over TLS, into ~/web.probe;
#   MOD+Shift+F12 opens the page in firefox, and the screen is kept for
#     the eye ($OUTDIR/wikipedia.png).
# Then the power button, and ~/web.probe is read back off the world's home
# (read-boot-log.sh).  QEMU's display GPU has no native context: the
# screen VM's band comes up and has the keys, so Esc continues it first,
# as verify-appliance-usb.sh does.  The keys wait for the lease first
# (--until the clients' resolver line: the net VM's, which takes the NIC
# for an A/B world on net_uplink = auto, or the dom0's for the decoy): a
# NIC metal has (--nic e1000e) takes its lease some seconds after the
# session starts.  Then the decoy, a nat VM: in its foot,
# `xbps-fetch` of a page over TLS, and on success a second foot -- a
# window the dom0 logs after the typed line, one alone before it -- the
# guest's resolver (its gateway), the dom0's DNAT to the lease's name
# server and the masquerade, all in one window.  It passes on
# a name that resolved and an HTTP 200 in marco, and that window.
#
# An offline box is a SKIP, said so, never a pass (FAIL_ON_SKIP=1 makes it
# a failure).
#
# Run as the USER, on an image the installer laid down (run-install-proof.sh);
# the read-back needs sudo -n.
#
# usage: sh verify-appliance-web.sh [image] [outdir]
#   env: SWM_WPASS1  the marco slot's password, [a-z0-9]
#        SWM_WPASS3  the decoy slot's password, [a-z0-9]
#        DISK_BUS    usb (default) or nvme: the image is a stick or a disk
#        NIC         the NIC model (qemu_console --nic; default virtio)
#        LAN=1       qemu's user network addressed as a home LAN (--lan)
set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}
IMG=${1:-$BUILD/appliance-usb-m7.img}
OUTDIR=${2:-/var/tmp/swmiso/shots/usb-web}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
DRIVER="$BUILD/regress/qemu_console"
DISK_BUS=${DISK_BUS:-usb}
NIC=${NIC:-virtio-net-pci}
LAN=${LAN:-0}
export LD_PRELOAD=

[ "$(id -u)" -ne 0 ] || { echo "verify-appliance-web: run as the user" >&2; exit 1; }
for f in "$IMG" "$DRIVER" "$OVMF" "$OVMF_VARS"; do
	[ -e "$f" ] || { echo "verify-appliance-web: missing $f" >&2; exit 1; }
done
case ${SWM_WPASS1:-} in
'' | *[!a-z0-9]*)
	echo "verify-appliance-web: SWM_WPASS1 (marco) unset or not [a-z0-9]" >&2
	exit 1 ;;
esac
case ${SWM_WPASS3:-} in
'' | *[!a-z0-9]*)
	echo "verify-appliance-web: SWM_WPASS3 (decoy) unset or not [a-z0-9]" >&2
	exit 1 ;;
esac
if ! getent hosts en.wikipedia.org >/dev/null 2>&1; then
	echo "verify-appliance-web: SKIP -- this box cannot resolve" \
	    "en.wikipedia.org (offline?)"
	[ "${FAIL_ON_SKIP:-0}" = 1 ] && exit 1
	exit 0
fi

case $DISK_BUS in usb | nvme) ;; *)
	echo "verify-appliance-web: DISK_BUS is usb or nvme" >&2; exit 1 ;;
esac
_lease='10\.0\.2\.15/24, router 10\.0\.2\.2'
_lan=""
if [ "$LAN" = 1 ]; then
	_lease='192\.168\.3\.145/24, router 192\.168\.3\.1'
	_lan=--lan
fi

mkdir -p "$OUTDIR"
KVM=""; [ -e /dev/kvm ] || KVM="--no-kvm"
W=$(mktemp -d /var/tmp/swm-web-verify.XXXXXX)
trap 'rm -rf "$W"' EXIT INT TERM HUP
cp "$OVMF_VARS" "$W/vars.fd"
_log="$OUTDIR/marco-boot.log"
_shot="$OUTDIR/wikipedia.ppm"
rm -f "$_shot"

echo "verify-appliance-web: booting marco on qemu's user network" \
    "($NIC${_lan:+, a home LAN})"
SWM_TEST_PASS="$SWM_WPASS1" timeout 420 "$DRIVER" --img "$IMG" \
    --$DISK_BUS-disk --net --nic "$NIC" $_lan --ovmf "$OVMF" \
    --vars "$W/vars.fd" $KVM --viommu --mem 3072 \
    --expect "username: " --send marco \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "session ab: launched" --nogo "launch failed" --timeout 300 \
    --until "No screen VM this boot" --key esc \
    --until "net: dns: clients to " \
    --key "meta_l shift f11" --wait 25 \
    --key "meta_l shift f12" --wait 45 --keyshot "$_shot" \
    --powerdown > "$_log" 2>&1
_rc=$?

_why=""
[ "$_rc" = 0 ] || _why="boot rc=$_rc"
[ -n "$_why" ] || tr -d '\r' < "$_log" |
    grep -aqE "(monitor|net): dhcp: [a-z0-9]+ $_lease" ||
    _why="no DHCP lease, the dom0's or the net VM's"
if [ -z "$_why" ]; then
	# The password rides the environment through sudo, never its argv.
	SWM_WPASS="$SWM_WPASS1" READ_HOME=1 \
	    sudo -n --preserve-env=SWM_WPASS,READ_HOME sh \
	    "$REPO/scripts/appliance/read-boot-log.sh" "$IMG" marco \
	    "$W/bootlog" > "$W/readlog.out" 2>&1 ||
	    { sed 's/^/    readlog: /' "$W/readlog.out"
	      _why="read-boot-log failed"; }
fi
_probe="$W/bootlog/web.probe"
if [ -z "$_why" ]; then
	if [ ! -s "$_probe" ]; then
		_why="no web probe from the session"
	elif ! grep -qE '^[0-9a-fA-F.:]+[[:space:]].*en\.wikipedia\.org' "$_probe"; then
		_why="the session could not resolve en.wikipedia.org"
	elif ! grep -qx 200 "$_probe"; then
		_why="the session did not get the page (HTTP 200) over TLS"
	fi
	[ -z "$_why" ] || sed 's/^/    web: /' "$_probe" 2>/dev/null
fi
[ -s "$_shot" ] && command -v magick >/dev/null 2>&1 &&
    magick "$_shot" "${_shot%.ppm}.png" 2>/dev/null

if [ -n "$_why" ]; then
	echo "verify-appliance-web: FAIL ($_why); log $_log"
	exit 1
fi
cp "$_probe" "$OUTDIR/web.probe"

# The decoy: the probe typed into its first foot (surface 1).
_dlog="$OUTDIR/decoy-boot.log"
_dshot="$OUTDIR/decoy-fetch.ppm"
rm -f "$_dshot"
cp "$OVMF_VARS" "$W/vars.fd"
echo "verify-appliance-web: booting the decoy, a nat VM"
_fetch="cd /tmp; xbps-fetch https://en.wikipedia.org/wiki/wikipedia"
SWM_TEST_PASS="$SWM_WPASS3" SWM_TEST_FETCH="$_fetch && foot" \
    timeout 420 "$DRIVER" --img "$IMG" \
    --$DISK_BUS-disk --net --nic "$NIC" $_lan --ovmf "$OVMF" \
    --vars "$W/vars.fd" $KVM --viommu --mem 3072 \
    --expect "username: " --send decoy \
    --expect "password: " --send-env SWM_TEST_PASS \
    --done "session decoy: launched" --nogo "launch failed" --timeout 300 \
    --until "No screen VM this boot" --key esc \
    --until "monitor: dhcp: nat clients' resolver" \
    --key "meta_l shift ret" --wait 8 --type-env SWM_TEST_FETCH --wait 30 \
    --keyshot "$_dshot" --powerdown > "$_dlog" 2>&1
_rc=$?
[ -s "$_dshot" ] && command -v magick >/dev/null 2>&1 &&
    magick "$_dshot" "${_dshot%.ppm}.png" 2>/dev/null
[ "$_rc" = 0 ] || _why="decoy boot rc=$_rc"
[ -n "$_why" ] || tr -d '\r' < "$_dlog" |
    grep -aqE 'resolv: 100\.[0-9.]+: bound' ||
    _why="the decoy's resolver is not its gateway"
# One window (the first foot) before the typed line, one more after it.
[ -n "$_why" ] || tr -d '\r' < "$_dlog" | awk '
    /qemu_console: typed SWM_TEST_FETCH/ { t = 1; next }
    /init: session decoy: surface [0-9]+ created/ { if (t) a++; else b++ }
    END { exit !(t && b == 1 && a >= 1) }' ||
    _why="the decoy fetched no page over TLS (no second foot)"
if [ -n "$_why" ]; then
	echo "verify-appliance-web: FAIL ($_why); log $_dlog"
	exit 1
fi
echo "verify-appliance-web: PASS -- the dom0's lease, en.wikipedia.org" \
    "resolved through its resolver file, the Main Page over TLS (200);" \
    "firefox on it in $OUTDIR; the decoy VM resolved through its" \
    "gateway and fetched a page over TLS"
