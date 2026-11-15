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
# nothing; or fails after it wrote, and leaves nothing that boots.  The
# media boots as run-install-proof.sh boots it (a USB stick on xHCI, a
# blank NVMe target, the plan by fw_cfg), and each leg must end in
# "swm-install: INSTALL FAILED" for its own reason, the machine still up 20
# seconds later (-no-reboot: a reboot or a poweroff would end qemu), and
# every byte of the target still zero:
#   no-network  a NIC with nothing behind it (a hub port of its own): no
#               DHCP lease, "no network";
#   no-pass     a plan by fw_cfg but no passwords file: swmtool refuses;
#   no-disk     a plan naming a disk the machine does not have
#               (/dev/nvme1n1): swmtool refuses it;
# but for one leg, whose target must be written and not boot:
#   no-repo     a plan whose repo has its index and no package: a
#               server of the leg's own (qemu's guestfwd, a shell per
#               connection) answers 10.0.2.100's x86_64-repodata with
#               MIRROR's and anything else 404, so the network and the
#               mirror media-init asks (the plan's) pass,
#               and the fill fails after the disk was partitioned.  swmtool
#               install exits 1, and the ESP has no \EFI\BOOT\BOOTX64.EFI
#               (the stub is written last).
# The legs take qemu's user network but no-network's: the installer asks
# the mirror before it reads the plan.
#
# Files only: the target is a file; no real disk is touched.  no-repo
# reads the target's ESP through a read-only loop device (sudo -n).
#
# usage: sh scripts/appliance/run-install-negative.sh [outdir]
#   env: MEDIA  the media image (default build/install-media.img)
#        MIRROR the repo no-repo's index is fetched from (default the
#               plan's, repo-fastly)

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
MEDIA="${MEDIA:-$BUILD/install-media.img}"
MIRROR="${MIRROR:-https://repo-fastly.voidlinux.org/current}"
OUTDIR="${1:-$BUILD/install-negative}"
DISK_GB=8
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
unset LD_PRELOAD

die() { echo "run-install-negative: $*" >&2; exit 1; }
[ "$(id -u)" -ne 0 ] || die "run as the user"
for _f in "$MEDIA" "$OVMF" "$OVMF_VARS"; do
	[ -e "$_f" ] || die "missing $_f"
done
[ -e /dev/kvm ] || die "no /dev/kvm"
sudo -n true 2>/dev/null ||
    die "sudo -n refused (no-repo reads the target's ESP with it)"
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
repo = https://repo-fastly.voidlinux.org/current
world[ab] = ab
world_users[ab] = marco,marcob
world[decoy] = decoy
world_users[decoy] = decoy
world[rescue] = rescue
world_users[rescue] = rescue
EOF
sed 's|^disk = .*|disk = /dev/nvme1n1|' "$W/plan" > "$W/plan.nodisk"
sed 's|^repo = .*|repo = http://10.0.2.100/current|' "$W/plan" \
    > "$W/plan.norepo"
# no-repo's server: the index alone, read whole, and 404 for the rest.
curl -sf -o "$W/x86_64-repodata" "$MIRROR/x86_64-repodata" ||
    die "no index from $MIRROR"
cat > "$W/serve" <<EOF
read -r _m _p _v
while read -r _h; do
	[ -n "\$(printf %s "\$_h" | tr -d '\\r')" ] || break
done
case \$_p in
*/x86_64-repodata)
	printf 'HTTP/1.0 200 OK\\r\\nContent-Length: %s\\r\\n\\r\\n' \\
	    "\$(stat -c %s "$W/x86_64-repodata")"
	cat "$W/x86_64-repodata" ;;
*)	printf 'HTTP/1.0 404 Not Found\\r\\nContent-Length: 0\\r\\n\\r\\n' ;;
esac
EOF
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

# <leg> <netdev> <plan> <passwords or ''> [written]: boot the media
# against a blank target until it says INSTALL FAILED; then it must still
# be up 20 seconds later, and the target all zeros (with written: not).
# Why not in _why, or nothing, and what the target is in _tail; the
# serial in $OUTDIR/<leg>.serial.
boot_leg() {
	_why=
	_tail=
	_ser="$OUTDIR/$1.serial"
	cp "$OVMF_VARS" "$W/vars.fd"
	rm -f "$W/target.img"
	truncate -s "${DISK_GB}G" "$W/target.img"
	timeout 900 qemu-system-x86_64 -enable-kvm -machine q35 -cpu host \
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
		# no-repo seals and writes every slot's image (four of 229
		# MB) before the fill fails: 172 s on a Meteor Lake laptop.
		if [ "$_t" -ge 600 ]; then
			stop
			_why="no INSTALL FAILED in 10 minutes"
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
	_z=0
	cmp -s -n "$(stat -c %s "$W/target.img")" "$W/target.img" /dev/zero ||
	    _z=$?
	case ${5:-}:$_z in
	:0)		_tail="the target all zeros" ;;
	written:1)	_tail="the target written" ;;
	:1)		_why="the target disk was written" ;;
	written:0)	_why="the install wrote nothing to the target" ;;
	*)		_why="cannot compare the target with zeros" ;;
	esac
}

# <image>: what partition 1, the ESP, holds, read-only: "loader" (the
# removable-media loader, \EFI\BOOT\BOOTX64.EFI), "no-loader", or
# "no-fat" (no FAT file system to hold one).  Anything else is an error.
esp_loader() {
	sudo -n sh -eu -s -- "$1" <<'EOS'
L=$(losetup -f --show -r -P "$1")
M=$(mktemp -d /var/tmp/swm-neg-espro.XXXXXX)
trap 'umount "$M" 2>/dev/null || :; rmdir "$M" || :; losetup -d "$L"' EXIT
n=0
while [ ! -e "${L}p1" ] && [ "$n" -lt 50 ]; do sleep 0.1; n=$((n + 1)); done
if ! mount -o ro -t vfat "${L}p1" "$M" 2>/dev/null; then
	echo no-fat
elif [ -e "$M/EFI/BOOT/BOOTX64.EFI" ]; then
	echo loader
else
	echo no-loader
fi
EOS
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
		echo "run-install-negative[$_leg]: PASS -- $(grep -a 'swm-install: INSTALL FAILED' "$OUTDIR/$_leg.serial" | head -1 | tr -d '\r'); up 20 s later, $_tail"
	fi
}

echo "run-install-negative[no-network]: booting (a NIC with nothing behind it)"
boot_leg no-network "hubport,id=n0,hubid=0" "$W/plan" "$W/pw"
verdict no-network "swm-install: INSTALL FAILED: no network"

echo "run-install-negative[no-pass]: booting (a plan, no passwords file)"
boot_leg no-pass "user,id=n0" "$W/plan" ""
verdict no-pass \
    "swmtool: no --passwords file (--batch never asks)" \
    "swm-install: INSTALL FAILED: swmtool install exited 3"

echo "run-install-negative[no-disk]: booting (a plan naming /dev/nvme1n1)"
boot_leg no-disk "user,id=n0" "$W/plan.nodisk" "$W/pw"
verdict no-disk \
    "/dev/nvme1n1 is not a whole disk this machine has" \
    "swm-install: INSTALL FAILED: swmtool install exited 3"

echo "run-install-negative[no-repo]: booting (its repo has its index alone)"
boot_leg no-repo "user,id=n0,guestfwd=tcp:10.0.2.100:80-cmd:sh $W/serve" \
    "$W/plan.norepo" "$W/pw" written
if [ -z "$_why" ]; then
	_esp=$(esp_loader "$W/target.img") || _esp=
	case $_esp in
	no-loader)
		_tail="$_tail, its ESP made and no loader on it" ;;
	no-fat)	_why="no ESP: the install stopped before the fill" ;;
	loader)	_why="the ESP has the loader: the failed install boots" ;;
	*)	_why="cannot read the target's ESP" ;;
	esac
fi
verdict no-repo "swm-install: INSTALL FAILED: swmtool install exited 1"

[ "$fails" -eq 0 ] || die "$fails FAILED"
echo "run-install-negative: ALL PASS"
