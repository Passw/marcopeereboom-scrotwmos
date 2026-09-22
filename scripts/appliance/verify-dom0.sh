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
# verify-dom0.sh -- the appliance's end-to-end gate, scripted so we stop
# hand-running it.  Installs the dom0 from the live installer image into a
# blank qemu disk, boots it, brings up the container, presses the ACPI power
# button, and then mounts the installed disk and ASSERTS the desert
# invariants.  Exits non-zero on the first broken invariant.
#
# The closure is proven by a real install + boot: a package
# missing from the desert is silent at install and a panic at boot, so this
# gate must run whenever the desert or the installer changes.
#
# Prereqs (build them first; this script only verifies):
#   make && make vmm && make kernel           # glibc bits + guest blob
#   sudo sh scripts/appliance/mk-musl-root.sh  # musl prefix (libudev-zero)
#   sudo sh scripts/appliance/mk-musl-swmwl.sh # fully-static musl dom0 swm-wl
#   sudo sh scripts/appliance/mk-installer.sh  # -> ~/installer.*
#
# usage: sudo sh scripts/appliance/verify-dom0.sh
#   env: KERNEL/INITRD  installer image (default ~/installer.vmlinuz[.gz])
#        WORKVOL        container source volume (default ~/work.img)
#        ARCH           target libc: x86_64-musl (default) | x86_64
set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
KERNEL=${KERNEL:-$_home/installer.vmlinuz}
INITRD=${INITRD:-$_home/installer.initramfs.gz}
PLAN=${PLAN:-$REPO/scripts/appliance/plan-container.conf}
WORKVOL=${WORKVOL:-$_home/work.img}
ARCH=${ARCH:-x86_64-musl}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
W=${W:-/var/tmp/swmiso/verify-dom0}
QMP=/var/tmp/swmiso/qmp

[ "$(id -u)" -eq 0 ] || { echo "verify-dom0: run as root (loop mount for the post-mortem)" >&2; exit 1; }
for f in "$KERNEL" "$INITRD" "$WORKVOL" "$OVMF" "$OVMF_VARS"; do
	[ -f "$f" ] || { echo "verify-dom0: missing $f" >&2; exit 1; }
done
mkdir -p "$W"
cc -o "$QMP" "$REPO/scripts/appliance/qmp.c" 2>/dev/null || { echo "verify-dom0: cannot build qmp helper" >&2; exit 1; }

TGT="$W/target.img"; P1="$W/p1.log"; P2="$W/p2.log"; SOCK="$W/qmp.sock"
fails=0
Q=""; LO=""; M=""		# kernel state the trap must release
say()  { echo "verify-dom0: $*"; }
ck()   { if [ "$2" = "$3" ]; then echo "  ok   : $1"; else echo "  FAIL : $1 (got '$3', want '$2')"; fails=$((fails+1)); fi; }
# Tear qemu down SIGTERM-first, then SIGKILL after a grace so a wedged guest
# cannot hang the gate forever holding RAM and a loop device.
qkill() {
	[ -n "$Q" ] || return 0
	kill "$Q" 2>/dev/null
	_i=0; while [ $_i -lt 10 ]; do kill -0 "$Q" 2>/dev/null || break; sleep 1; _i=$((_i+1)); done
	kill -9 "$Q" 2>/dev/null; wait "$Q" 2>/dev/null; Q=""
}
# Release EVERYTHING on every exit path (early exit, failed assertion, Ctrl-C):
# a runaway qemu or a leaked loop device wedges the next run and the box.
cleanup() {
	qkill
	[ -n "$M" ] && mountpoint -q "$M" 2>/dev/null && umount "$M" 2>/dev/null
	[ -n "$M" ] && rmdir "$M" 2>/dev/null
	[ -n "$LO" ] && losetup -d "$LO" 2>/dev/null
	return 0
}
trap cleanup EXIT INT TERM HUP

say "phase 1: install ($ARCH dom0) from $INITRD"
rm -f "$TGT"; fallocate -l 10G "$TGT"; : > "$P1"
qemu-system-x86_64 -enable-kvm -cpu host -m 8192 -smp 4 \
    -kernel "$KERNEL" -initrd "$INITRD" -append "console=ttyS0,115200 rw" \
    -drive file="$TGT",format=raw,if=virtio \
    -drive if=none,id=cvol,file="$WORKVOL",format=raw,readonly=on \
    -device qemu-xhci,id=cx -device usb-storage,bus=cx.0,drive=cvol,removable=on \
    -fw_cfg name=opt/swmplan,file="$PLAN" -no-reboot \
    -serial file:"$P1" -display none -name swm-installer &
Q=$!; i=0; rc=timeout
while [ $i -lt 360 ]; do
	grep -qa 'INSTALL COMPLETE' "$P1" && { rc=ok; break; }
	grep -qa 'INSTALL FAILED' "$P1" && { rc=fail; break; }
	kill -0 $Q 2>/dev/null || { rc=exited; break; }
	sleep 2; i=$((i+1))
done
qkill
if [ "$rc" != ok ]; then say "PHASE 1 $rc"; tail -25 "$P1"; exit 1; fi
say "install complete"

say "phase 2: boot dom0 -> container, press the power button"
PV="$W/vars.fd"; cp "$OVMF_VARS" "$PV"; rm -f "$SOCK"; : > "$P2"
qemu-system-x86_64 -enable-kvm -M q35 -cpu host -m 6144 -smp 4 \
    -drive if=pflash,unit=0,format=raw,readonly=on,file="$OVMF" \
    -drive if=pflash,unit=1,format=raw,file="$PV" \
    -drive file="$TGT",format=raw,if=virtio \
    -vga none -device virtio-gpu-pci \
    -device virtio-keyboard-pci -device virtio-tablet-pci \
    -serial file:"$P2" -vnc 127.0.0.1:5 -qmp unix:"$SOCK",server,nowait \
    -name swm-dom0 &
Q=$!
i=0; while [ $i -lt 90 ]; do grep -qa 'scrotwmos' "$P2" 2>/dev/null && [ -S "$SOCK" ] && break; grep -qaiE 'panic|No bootable' "$P2" && break; kill -0 $Q 2>/dev/null || break; sleep 2; i=$((i+1)); done
sleep 18
"$QMP" "$SOCK" key meta_l p 2>/dev/null; sleep 3; "$QMP" "$SOCK" type foot 2>/dev/null; sleep 1; "$QMP" "$SOCK" key ret 2>/dev/null; sleep 6
# Screenshot the running MUSL dom0 + its container app off the framebuffer.
SHOTDIR=${SHOTDIR:-/var/tmp/swmiso/shots/dom0-musl}; mkdir -p "$SHOTDIR"
"$QMP" "$SOCK" shot "$SHOTDIR/dom0-musl.ppm" 2>/dev/null && say "screenshot -> $SHOTDIR/dom0-musl.ppm"
command -v magick >/dev/null 2>&1 && magick "$SHOTDIR/dom0-musl.ppm" "$SHOTDIR/dom0-musl.png" 2>/dev/null || true
say "pressing the ACPI power button"
"$QMP" "$SOCK" powerdown 2>/dev/null
poff=still-running; i=0
while [ $i -lt 30 ]; do kill -0 $Q 2>/dev/null || { poff=off; break; }; sleep 1; i=$((i+1)); done
qkill

say "assertions"
# Positive evidence, not absence: an empty serial log must FAIL, not pass a
# "no panic" check vacuously.
ck "dom0 booted (serial shows scrotwmos)" yes "$(grep -qa 'scrotwmos' "$P2" && echo yes || echo no)"
ck "no kernel panic" no "$(grep -qai 'Kernel panic' "$P2" && echo yes || echo no)"
ck "power button shut the box down" off "$poff"
ck "clean power-down in serial" yes "$(grep -qa 'reboot: Power down' "$P2" && echo yes || echo no)"

# Post-mortem: mount the installed dom0 and read it like a schema.
M=$(mktemp -d); LO=$(losetup -f --show -P "$TGT")
if mount -o ro,nouuid "${LO}p2" "$M" 2>/dev/null; then
	svcs=$(ls "$M/etc/runit/runsvdir/default/" 2>/dev/null | sort | tr '\n' ' ')
	ck "only swm-wl + udevd enabled" "swm-wl udevd " "$svcs"
	ck "_swm system account present" yes "$(grep -q '^_swm:' "$M/etc/passwd" && echo yes || echo no)"
	ck "no shadow (no login user)" yes "$([ -e "$M/usr/bin/useradd" ] && echo no || echo yes)"
	ck "no dhcpcd (no net daemon)" yes "$([ -e "$M/usr/bin/dhcpcd" ] && echo no || echo yes)"
	ck "no sshd" yes "$([ -e "$M/usr/bin/sshd" ] && echo no || echo yes)"
	ck "exactly one kvm group" 1 "$(grep -c '^kvm:' "$M/etc/group" 2>/dev/null)"
	ck "localtime resolves (tzdata)" yes "$([ -e "$M/usr/share/zoneinfo/UTC" ] && echo yes || echo no)"
	ck "initramfs built" yes "$(ls "$M"/boot/initramfs-* >/dev/null 2>&1 && echo yes || echo no)"
	ck "container foot present" yes "$([ -e "$M/var/lib/scrotwmos/rootfs/usr/bin/foot" ] && echo yes || echo no)"
	if [ "$ARCH" = x86_64-musl ]; then
		ck "libc is musl" yes "$([ -e "$M/lib/ld-musl-x86_64.so.1" ] && echo yes || echo no)"
		ck "no glibc loader" yes "$([ -e "$M/lib64/ld-linux-x86-64.so.2" ] && echo no || echo yes)"
		# /usr/local/bin/swm-wl is an ABSOLUTE symlink into the target's
		# own tree; from the host mount it dangles, so resolve it under $M.
		_wl=$(readlink "$M/usr/local/bin/swm-wl" 2>/dev/null)
		# Guard existence first: readelf on a missing path prints nothing,
		# grep -c yields 0, and a "count is 0" assert would then pass an
		# ABSENT binary as "static".  Assert it is a real ELF, then check.
		ck "swm-wl is present and ELF" yes "$([ -n "$_wl" ] && readelf -h "$M$_wl" >/dev/null 2>&1 && echo yes || echo no)"
		# Fully static (no ELF interpreter, no DT_NEEDED): the dom0
		# compositor is the TCB and links libudev-zero, not the dynamic
		# libudev -- so it carries no loader and no .so (the
		# Trust Model: "no dynamic linker").
		ck "swm-wl has no ELF interpreter (static)" 0 "$(readelf -l "$M$_wl" 2>/dev/null | grep -c INTERP)"
		ck "swm-wl has no shared-lib deps (static)" 0 "$(readelf -d "$M$_wl" 2>/dev/null | grep -c NEEDED)"
	fi
	umount "$M" 2>/dev/null
else
	say "post-mortem: could not mount ${LO}p2"; fails=$((fails+1))
fi
rmdir "$M" 2>/dev/null; losetup -d "$LO" 2>/dev/null

echo
if [ "$fails" -eq 0 ]; then say "PASS -- all invariants hold"; else say "FAIL -- $fails broken invariant(s)"; fi
exit "$fails"
