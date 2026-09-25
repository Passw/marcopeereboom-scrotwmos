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
# run-install-negative.sh -- the install media refuses, in qemu, and writes
# nothing.  The media boots as run-install-proof.sh boots it (a USB stick on
# xHCI, a blank NVMe target, the plan by fw_cfg), and each leg must end in
# "swm-install: INSTALL FAILED" for its own reason, the machine still up 20
# seconds later (-no-reboot: a reboot or a poweroff would end qemu), and
# every byte of the target still zero:
#   no-network  a NIC with nothing behind it (a hub port of its own): no
#               DHCP lease, "no network";
#   no-pass     a plan by fw_cfg but no passwords file;
#   no-disk     a plan naming a disk the machine does not have
#               (/dev/nvme1n1): swmtool refuses it.
# no-pass and no-disk take qemu's user network: the installer asks the
# mirror before it reads the plan.
#
# Files only: the target is a file; no real disk is touched.
#
# usage: sh scripts/appliance/run-install-negative.sh [outdir]
#   env: MEDIA  the media image (default build/install-media.img)

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
MEDIA="${MEDIA:-$BUILD/install-media.img}"
OUTDIR="${1:-$BUILD/install-negative}"
DISK_GB=8
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
export LD_PRELOAD=

die() { echo "run-install-negative: $*" >&2; exit 1; }
[ "$(id -u)" -ne 0 ] || die "run as the user"
for _f in "$MEDIA" "$OVMF" "$OVMF_VARS"; do
	[ -e "$_f" ] || die "missing $_f"
done
[ -e /dev/kvm ] || die "no /dev/kvm"
mkdir -p "$OUTDIR"
rm -f "$OUTDIR"/*.serial
W=$(mktemp -d /var/tmp/swm-install-negative.XXXXXX)
QPID=
cleanup() {
	[ -z "$QPID" ] || kill "$QPID" 2>/dev/null || true
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The proof's plan, less its worlds' packages; no-disk names another disk.
cat > "$W/plan" <<'EOF'
base = dom0
keyboard = us
disk = /dev/nvme0n1
timezone = UTC
hostname = orchard
repo = https://repo-default.voidlinux.org/current
world[ab] = ab
world_users[ab] = marco,marcob
world[decoy] = decoy
world_users[decoy] = decoy
world[rescue] = rescue
world_users[rescue] = rescue
EOF
sed 's|^disk = .*|disk = /dev/nvme1n1|' "$W/plan" > "$W/plan.nodisk"
( umask 077; printf 'marco %s\nmarcob %s\ndecoy %s\nrescue %s\n' \
    banana12 cherry12 decoy123 rescue12 > "$W/pw" )

fails=0
# The leg's qemu, ended and reaped.
stop() {
	[ -n "$QPID" ] || return 0
	kill "$QPID" 2>/dev/null || true
	wait "$QPID" 2>/dev/null || true
	QPID=
}

# <leg> <netdev> <plan> <passwords or ''>: boot the media against a blank
# target until it says INSTALL FAILED; then it must still be up 20 seconds
# later, and the target all zeros.  Why not in _why, or nothing; the serial
# in $OUTDIR/<leg>.serial.
boot_leg() {
	_why=
	_ser="$OUTDIR/$1.serial"
	cp "$OVMF_VARS" "$W/vars.fd"
	rm -f "$W/target.img"
	truncate -s "${DISK_GB}G" "$W/target.img"
	timeout 300 qemu-system-x86_64 -enable-kvm -machine q35 -cpu host \
	    -smp 2 -m 2G \
	    -drive if=pflash,format=raw,readonly=on,file="$OVMF" \
	    -drive if=pflash,format=raw,file="$W/vars.fd" \
	    -device qemu-xhci \
	    -drive if=none,id=media,format=raw,readonly=on,file="$MEDIA" \
	    -device usb-storage,drive=media,removable=on,bootindex=0 \
	    -drive if=none,id=target,format=raw,file="$W/target.img" \
	    -device nvme,drive=target,serial=swmtarget \
	    -netdev "$2" -device virtio-net-pci,netdev=n0 \
	    -fw_cfg name=opt/swmplan,file="$3" \
	    ${4:+-fw_cfg} ${4:+name=opt/swmpass,file="$4"} \
	    -display none -serial file:"$_ser" -no-reboot &
	QPID=$!
	_t=0
	while ! grep -aq 'swm-install: INSTALL FAILED' "$_ser" 2>/dev/null; do
		if ! kill -0 "$QPID" 2>/dev/null; then
			stop
			_why="qemu exited before INSTALL FAILED"
			return
		fi
		if [ "$_t" -ge 180 ]; then
			stop
			_why="no INSTALL FAILED in 3 minutes"
			return
		fi
		sleep 2
		_t=$(( _t + 2 ))
	done
	sleep 20
	kill -0 "$QPID" 2>/dev/null ||
	    { stop; _why="the machine did not stay up after INSTALL FAILED"
	    return; }
	stop
	cmp -s -n "$(stat -c %s "$W/target.img")" "$W/target.img" /dev/zero ||
	    _why="the target disk was written"
}

# <leg> <pattern>...: the verdict, from boot_leg's _why and each pattern
# on the serial.
verdict() {
	_leg=$1; shift
	for _p; do
		[ -n "$_why" ] || grep -aqF -- "$_p" "$OUTDIR/$_leg.serial" ||
		    _why="the serial does not say '$_p'"
	done
	if [ -n "$_why" ]; then
		tail -20 "$OUTDIR/$_leg.serial" 2>/dev/null | sed 's/^/    /'
		echo "run-install-negative[$_leg]: FAIL ($_why)"
		fails=$(( fails + 1 ))
	else
		echo "run-install-negative[$_leg]: PASS -- $(grep -a 'swm-install: INSTALL FAILED' "$OUTDIR/$_leg.serial" | head -1 | tr -d '\r'); up 20 s later, the target all zeros"
	fi
}

echo "run-install-negative[no-network]: booting (a NIC with nothing behind it)"
boot_leg no-network "hubport,id=n0,hubid=0" "$W/plan" "$W/pw"
verdict no-network "swm-install: INSTALL FAILED: no network"

echo "run-install-negative[no-pass]: booting (a plan, no passwords file)"
boot_leg no-pass "user,id=n0" "$W/plan" ""
verdict no-pass \
    "swm-install: INSTALL FAILED: a plan by fw_cfg but no passwords file"

echo "run-install-negative[no-disk]: booting (a plan naming /dev/nvme1n1)"
boot_leg no-disk "user,id=n0" "$W/plan.nodisk" "$W/pw"
verdict no-disk \
    "/dev/nvme1n1 is not a whole disk this machine has" \
    "swm-install: INSTALL FAILED: swmtool install exited 3"

[ "$fails" -eq 0 ] || die "$fails FAILED"
echo "run-install-negative: ALL PASS"
