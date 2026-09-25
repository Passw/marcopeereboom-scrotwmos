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
# run-install-proof.sh -- the install media, proved in qemu: it installs a
# dom0 with worlds onto a blank disk, and every world of that disk opens.
#
# Phase 1: the media image (mk-install-media.sh) boots under OVMF as a USB
#   stick on xHCI, as it boots from the stick; a blank NVMe disk is the
#   target.  The plan and the passwords file come by fw_cfg (test only):
#   the stick's worlds -- A/B (marco, marcob; shell and firefox), the decoy
#   (a VM), rescue -- on the NVMe disk.  The installer takes qemu's
#   user-network lease and fetches the worlds' packages from the mirror
#   (the one proof that needs the network).  It must say
#   INSTALL OK and power off.
# Phase 2: the full verifier (verify-appliance-usb.sh) on the disk it laid
#   down: every slot through the stub, its world, its session, the lock,
#   the IOMMU, the probes, the RAM scan, a wrong password refused.
#
# Files only: the target is a file; no real disk is touched.
#
# usage: sh scripts/appliance/run-install-proof.sh [outdir]
#   env: MEDIA  the media image (default build/install-media.img)
#        DISK   the target disk file, made new (default /var/tmp/...)
#        DISK_GB its size (default 16)

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
MEDIA="${MEDIA:-$BUILD/install-media.img}"
OUTDIR="${1:-$BUILD/install-proof}"
DISK="${DISK:-/var/tmp/swm-install-proof.img}"
DISK_GB="${DISK_GB:-16}"
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
# The test passwords, in the verifier's slot order.
export SWM_WPASS1=banana12 SWM_WPASS2=cherry12 SWM_WPASS3=decoy123 \
    SWM_WPASS4=rescue12
export LD_PRELOAD=

die() { echo "run-install-proof: $*" >&2; exit 1; }
[ "$(id -u)" -ne 0 ] || die "run as the user"
for _f in "$MEDIA" "$OVMF" "$OVMF_VARS"; do
	[ -e "$_f" ] || die "missing $_f"
done
[ -e /dev/kvm ] || die "no /dev/kvm (the installs are too slow without)"
mkdir -p "$OUTDIR"
W=$(mktemp -d /var/tmp/swm-install-proof.XXXXXX)
QPID=
cleanup() {
	[ -n "$QPID" ] && kill "$QPID" 2>/dev/null
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

cat > "$W/plan" <<'EOF'
base = dom0
keyboard = us
disk = /dev/nvme0n1
timezone = UTC
hostname = orchard
repo = https://repo-default.voidlinux.org/current
allow_hotplug = yes
world[ab] = ab
world_users[ab] = marco,marcob
world_packages[ab] = shell,firefox
world[decoy] = decoy
world_users[decoy] = decoy
world[rescue] = rescue
world_users[rescue] = rescue
EOF
( umask 077; printf 'marco %s\nmarcob %s\ndecoy %s\nrescue %s\n' \
    "$SWM_WPASS1" "$SWM_WPASS2" "$SWM_WPASS3" "$SWM_WPASS4" > "$W/pw" )
cp "$OVMF_VARS" "$W/vars.fd"
rm -f "$DISK"
truncate -s "${DISK_GB}G" "$DISK"

echo "run-install-proof: phase 1 -- install onto a blank ${DISK_GB} GiB NVMe disk"
qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -smp 4 -m 6G \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF" \
    -drive if=pflash,format=raw,file="$W/vars.fd" \
    -device qemu-xhci \
    -drive if=none,id=media,format=raw,readonly=on,file="$MEDIA" \
    -device usb-storage,drive=media,removable=on,bootindex=0 \
    -drive if=none,id=target,format=raw,file="$DISK" \
    -device nvme,drive=target,serial=swmtarget \
    -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
    -fw_cfg name=opt/swmplan,file="$W/plan" \
    -fw_cfg name=opt/swmpass,file="$W/pw" \
    -display none -serial file:"$OUTDIR/install.serial" -no-reboot &
QPID=$!
# The install fetches the worlds' packages: allow it an hour.
_t=0
while kill -0 "$QPID" 2>/dev/null && [ "$_t" -lt 3600 ]; do
	sleep 5
	_t=$(( _t + 5 ))
done
if kill -0 "$QPID" 2>/dev/null; then
	kill "$QPID"
	QPID=
	die "phase 1: the install did not finish in an hour (see $OUTDIR/install.serial)"
fi
QPID=
grep -a 'swm-install:' "$OUTDIR/install.serial" | tail -5
grep -aq 'swm-install: INSTALL OK' "$OUTDIR/install.serial" ||
    die "phase 1: no INSTALL OK (see $OUTDIR/install.serial)"
echo "run-install-proof: phase 1 PASS -- installed"

echo "run-install-proof: phase 2 -- the full verifier on the installed disk"
sh "$REPO/scripts/appliance/verify-appliance-usb.sh" "$DISK" "$OUTDIR" ||
    die "phase 2: the verifier failed (see $OUTDIR)"
echo "run-install-proof: PASS -- the media installs, and every world opens"
