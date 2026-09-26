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
#   INSTALL OK and power off: the kernel's "reboot: Power down", qemu's
#   exit 0.
# Phase 2: the full verifier (verify-appliance-usb.sh) on the disk it laid
#   down: every slot through the stub, its world, its session, the lock,
#   the IOMMU, the probes, the RAM scan, a wrong password refused.
#
# Files only: the target is a file; no real disk is touched.  The whole run
# is in <outdir>/proof.log; the live system's packages in
# <outdir>/live-packages.txt.
#
# usage: sh scripts/appliance/run-install-proof.sh [outdir]
#   env: MEDIA  the media image (default build/install-media.img)
#        LIVE   its live system, for the package list (default
#               build/media/live beside MEDIA)
#        DISK   the target disk file, made new (default: in the run's
#               temporary directory, removed at the end)
#        KEEP_DISK=1  keep the target disk; its path is said at the end
#        DISK_GB its size (default 16)
#        MIRROR the repo the installer fetches the worlds' packages from
#               (default https://repo-default.voidlinux.org/current)

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
MEDIA="${MEDIA:-$BUILD/install-media.img}"
LIVE="${LIVE:-$(dirname "$MEDIA")/media/live}"
OUTDIR="${1:-$BUILD/install-proof}"
KEEP_DISK="${KEEP_DISK:-0}"
DISK_GB="${DISK_GB:-16}"
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
# The test passwords, in the verifier's slot order.
export SWM_WPASS1=banana12 SWM_WPASS2=cherry12 SWM_WPASS3=decoy123 \
    SWM_WPASS4=rescue12
unset LD_PRELOAD

die() { echo "run-install-proof: $*" >&2; exit 1; }
[ "$(id -u)" -ne 0 ] || die "run as the user"
# Everything both phases need, before the hour phase 1 takes.
for _f in "$MEDIA" "$OVMF" "$OVMF_VARS" "$BUILD/regress/qemu_console" \
    "$BUILD/regress/handoff_scan" "$BUILD/regress/keys_open_disk"; do
	[ -e "$_f" ] || die "missing $_f"
done
[ -e /dev/kvm ] || die "no /dev/kvm (the installs are too slow without)"
sudo -n true 2>/dev/null ||
    die "sudo -n refused (phase 2 reads the ESP and swmdata with it)"
mkdir -p "$OUTDIR"
# Nothing of an earlier run is taken for this one's.
rm -f "$OUTDIR"/boot-*.log "$OUTDIR"/*-boot.log "$OUTDIR"/*.ppm \
    "$OUTDIR"/*.png "$OUTDIR/install.serial" "$OUTDIR/live-packages.txt"
W=$(mktemp -d /var/tmp/swm-install-proof.XXXXXX)
DISK="${DISK:-$W/target.img}"
SERIAL="$OUTDIR/install.serial"
QPID=
TPID=
cleanup() {
	[ -z "$QPID" ] || kill "$QPID" 2>/dev/null || true
	if [ "$KEEP_DISK" = 1 ]; then
		rm -f "$W/plan" "$W/pw" "$W/vars.fd" "$W/log"
		echo "run-install-proof: the target disk is kept: $DISK"
	else
		rm -rf "$W"
	fi
	# The log's tee sees its end once qemu is gone.
	[ -z "$TPID" ] || { exec 1>&3 2>&4; wait "$TPID"; }
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The whole run, to the terminal and to proof.log.
mkfifo "$W/log"
tee "$OUTDIR/proof.log" < "$W/log" &
TPID=$!
exec 3>&1 4>&2 > "$W/log" 2>&1

if [ -d "$LIVE/var/db/xbps" ] && command -v xbps-query > /dev/null; then
	xbps-query -r "$LIVE" -l > "$OUTDIR/live-packages.txt" ||
	    die "xbps-query -r $LIVE failed"
	echo "run-install-proof: the live system: $(wc -l < "$OUTDIR/live-packages.txt") packages ($OUTDIR/live-packages.txt)"
else
	echo "run-install-proof: no live system at $LIVE: no package list"
fi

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
# The worlds' packages from MIRROR, when named: a slow mirror is the
# proof's hour.
[ -z "${MIRROR:-}" ] || sed -i "s|^repo = .*|repo = $MIRROR|" "$W/plan"
( umask 077; printf 'marco %s\nmarcob %s\ndecoy %s\nrescue %s\n' \
    "$SWM_WPASS1" "$SWM_WPASS2" "$SWM_WPASS3" "$SWM_WPASS4" > "$W/pw" )
cp "$OVMF_VARS" "$W/vars.fd"
rm -f "$DISK"
truncate -s "${DISK_GB}G" "$DISK"

echo "run-install-proof: phase 1 -- install onto a blank ${DISK_GB} GiB NVMe disk"
# The install fetches the worlds' packages: allow it an hour.
timeout 3600 qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -smp 4 \
    -m 6G \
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
    -display none -serial file:"$SERIAL" -no-reboot &
QPID=$!
# A failure is said at once, and the installer then waits at a shell: stop
# there.  The plan must be taken by fw_cfg within five minutes, or the
# media fell into the metal path (the wizard), which no one answers.
_t=0
while kill -0 "$QPID" 2>/dev/null; do
	if grep -aq 'swm-install: INSTALL FAILED' "$SERIAL" 2>/dev/null; then
		tail -30 "$SERIAL"
		die "phase 1: INSTALL FAILED (see $SERIAL)"
	fi
	[ "$_t" -lt 300 ] || grep -aq \
	    'swm-install: the plan and the passwords came by fw_cfg' \
	    "$SERIAL" 2>/dev/null || {
		tail -30 "$SERIAL" 2>/dev/null
		die "phase 1: the plan was not taken by fw_cfg in 5 minutes (see $SERIAL)"
	}
	sleep 5
	_t=$(( _t + 5 ))
done
_rc=0
wait "$QPID" || _rc=$?
QPID=
[ "$_rc" -ne 124 ] ||
    die "phase 1: the install did not finish in an hour (see $SERIAL)"
grep -a 'swm-install:' "$SERIAL" | tail -5
grep -aq 'swm-install: INSTALL OK' "$SERIAL" ||
    die "phase 1: no INSTALL OK, qemu exit $_rc (see $SERIAL)"
# And then the power-off, as media-init does it: the kernel powers down
# (sysrq), and qemu ends on it cleanly.
[ "$_rc" -eq 0 ] ||
    die "phase 1: INSTALL OK, but qemu exited $_rc (see $SERIAL)"
grep -aq 'reboot: Power down' "$SERIAL" ||
    die "phase 1: INSTALL OK, but the kernel did not power down (see $SERIAL)"
echo "run-install-proof: phase 1 PASS -- installed"

echo "run-install-proof: phase 2 -- the full verifier on the installed disk"
DISK_BUS=nvme sh "$REPO/scripts/appliance/verify-appliance-usb.sh" "$DISK" \
    "$OUTDIR" ||
    die "phase 2: the verifier failed (see $OUTDIR)"
echo "run-install-proof: PASS -- the media installs, and every world opens"
