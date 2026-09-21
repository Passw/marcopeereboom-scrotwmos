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
# demo-install.sh -- WATCH the installer live.
#
# Unlike run-install-test.sh (the pass/fail acceptance test that screenshots
# and exits), this is for a human observing:
#   Phase 1  installs the thin dom0 unattended.
#   Phase 2  boots the INSTALLED disk under OVMF (fresh/empty NVRAM) and leaves
#            it running so you watch the dom0 come up and drive it.
#
# The SERIAL console of both phases is ALWAYS streamed to this terminal.
# Graphics are a toggle:
#   GFX=1  (default) also open a graphical view -- the installer renders to a
#          VGA console you can watch, the dom0 to virtio-gpu.
#   GFX=0  serial only (no window, no VNC).
# The graphical view is either a local qemu window or VNC:
#   VIEW=gtk   a qemu window on your display     (default when $DISPLAY is set)
#   VIEW=vnc   a framebuffer on VNC, LAN-reachable (default when headless)
#
# Files only: the target is a file image; no real disk is ever touched.
#
# usage:  sh scripts/appliance/demo-install.sh
#   env:  GFX=0|1  VIEW=gtk|vnc  VNCDISP=3  BUILD=1 (rebuild image)  KEEP=1 (reuse install)
set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
H=$HOME
KERNEL=${KERNEL:-$H/installer.vmlinuz}
INITRD=${INITRD:-$H/installer.initramfs.gz}
PLAN=${PLAN:-$REPO/scripts/appliance/plan-container.conf}
# The container session's rootfs volume (built by mk-session-volume.sh).  When
# the plan's session=container, the installed dom0's fstab mounts it (LABEL=
# swm-work) at /var/lib/scrotwmos/rootfs, so phase 2 attaches it as a disk.
WORKVOL=${WORKVOL:-$H/work.img}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
GFX=${GFX:-1}
VIEW=${VIEW:-$([ -n "${DISPLAY:-}" ] && echo gtk || echo vnc)}
VNCDISP=${VNCDISP:-3}
WORK=/var/tmp/swmiso/demo-install
TARGET="$WORK/target.img"
P1LOG="$WORK/phase1-install.log"
P2LOG="$WORK/phase2-boot.log"

# Optionally (re)build the installer image first.
if [ "${BUILD:-0}" = 1 ]; then
	echo "== building the installer image (mk-installer.sh) =="
	sudo -n env BUILD="$REPO/build" sh "$REPO/scripts/appliance/mk-installer.sh" || exit 1
fi

for f in "$KERNEL" "$INITRD" "$PLAN" "$OVMF" "$OVMF_VARS"; do
	[ -e "$f" ] || { echo "demo-install: missing $f  (run with BUILD=1 to build the image)" >&2; exit 1; }
done
mkdir -p "$WORK"

# Resolve the graphical view once.  Phase 1 shows the installer on a VGA text
# console; phase 2 (the dom0 compositor) renders to virtio-gpu.  The compositor
# needs a DRM device even when nobody is watching, so phase 2 always has the
# virtio-gpu; GFX only toggles whether a window/VNC is attached.
LANIP=$(ip route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p' | head -1)
[ -n "$LANIP" ] || LANIP=$(hostname -i 2>/dev/null | awk '{print $1}')
[ -n "$LANIP" ] || LANIP=127.0.0.1
if [ "$GFX" = 1 ]; then
	P1GPU="-vga std"; P2GPU="-device virtio-gpu-pci"
	if [ "$VIEW" = gtk ]; then
		DISP="-display gtk"
		echo "== graphics: a qemu window on \$DISPLAY=${DISPLAY:-?} =="
	else
		DISP="-vnc 0.0.0.0:$VNCDISP"
		echo "== graphics: VNC -- from your glass:  vncviewer $LANIP:$VNCDISP  (port $((5900+VNCDISP))) =="
	fi
else
	P1GPU=""; P2GPU="-device virtio-gpu-pci"; DISP="-display none"
	echo "== graphics: OFF (serial only) =="
fi

# ── Phase 1: unattended install ─────────────────────────────────────────
if [ "${KEEP:-0}" = 1 ] && [ -f "$TARGET" ]; then
	echo "== phase 1: SKIPPED (KEEP=1, reusing $TARGET) =="
else
	echo "== phase 1: installing to a blank 8G file-disk =="
	echo "   plan: $PLAN   (serial below; $([ "$GFX" = 1 ] && echo "also in the $VIEW view" || echo "serial only"))"
	rm -f "$TARGET"; fallocate -l 8G "$TARGET"
	: > "$P1LOG"
	# Stream the serial to this terminal (always) while qemu runs; qemu is
	# foreground and blocks until the install finishes, so the tail is stopped
	# right after.  (Do NOT capture this in $() -- a backgrounded tail -f would
	# hold the command-substitution pipe open and hang the script.)
	tail -n +1 -f "$P1LOG" 2>/dev/null & SW=$!

	# When the plan is a container, attach the swm-work volume during the
	# INSTALL so the installer copies the container rootfs onto the target
	# (blkid -L swm-work).  On metal this volume is a USB partition instead.
	# Attach the container source as USB storage (removable), NOT virtio: the
	# installer's disk selection skips removable disks, so `disk = only` still
	# resolves to the one target.  This mirrors metal, where the source is a
	# partition on the (removable) install USB.  blkid -L swm-work finds it.
	SRCVOL=""
	if grep -q '^session[[:space:]]*=[[:space:]]*container' "$PLAN" 2>/dev/null; then
		if [ -f "$WORKVOL" ]; then
			SRCVOL="-drive if=none,id=cvol,file=$WORKVOL,format=raw,readonly=on -device qemu-xhci,id=cx -device usb-storage,bus=cx.0,drive=cvol,removable=on"
			echo "   container source volume: $WORKVOL (USB; copied to the target during install)"
		else
			echo "   WARNING: session=container but no volume at $WORKVOL (build: mk-session-volume.sh)"
		fi
	fi

	# console=tty0 so the install shows on the VGA view; console=ttyS0 for the
	# serial log/terminal.  -no-reboot: the installer's own `reboot -f` on
	# success cleanly exits qemu here (no re-run, no disk re-wipe).
	# shellcheck disable=SC2086
	qemu-system-x86_64 -enable-kvm -cpu host -m 8192 -smp 4 \
	    -kernel "$KERNEL" -initrd "$INITRD" \
	    -append "console=tty0 console=ttyS0,115200 rw" \
	    -drive file="$TARGET",format=raw,if=virtio \
	    $SRCVOL \
	    -fw_cfg name=opt/swmplan,file="$PLAN" \
	    -no-reboot $P1GPU $DISP \
	    -serial file:"$P1LOG" -name swm-installer
	kill "$SW" 2>/dev/null; wait "$SW" 2>/dev/null

	if ! grep -qa 'INSTALL COMPLETE' "$P1LOG" 2>/dev/null; then
		echo "== install did NOT complete -- last of the log: =="
		tail -30 "$P1LOG" | sed 's/^/    /'
		exit 1
	fi
	echo "== phase 1: install complete =="
fi

# ── Phase 2: boot the installed disk, and leave it running ───────────────
echo
echo "== phase 2: booting the INSTALLED disk (fresh/empty NVRAM) =="
[ "$GFX" = 1 ] && [ "$VIEW" = vnc ] && \
	echo "   reconnect your viewer now:  vncviewer $LANIP:$VNCDISP"
echo "   serial below; Ctrl-C stops the guest."
PVARS="$WORK/vars.fd"; cp "$OVMF_VARS" "$PVARS"   # fresh vars = NVRAM-loss drill
: > "$P2LOG"
tail -n +1 -f "$P2LOG" 2>/dev/null & SW=$!
trap 'kill "$SW" 2>/dev/null' EXIT INT TERM

# No container volume here: the installer already COPIED the container rootfs
# onto the target disk during phase 1, so the booted dom0 has it locally (just
# as metal boots off its own disk with no install medium attached).

# Networking: qemu user-mode NAT (guest 10.0.2.15 via 10.0.2.2, DNS 10.0.2.3).
# The dom0's dhcpcd brings eth0 up; a container with session_net=host shares it,
# so browsers reach the outside.  No host config, no root, no tap.
NET="-netdev user,id=net0 -device virtio-net-pci,netdev=net0"

# shellcheck disable=SC2086
qemu-system-x86_64 -enable-kvm -M q35 -cpu host -m 4096 -smp 4 \
    -drive if=pflash,unit=0,format=raw,readonly=on,file="$OVMF" \
    -drive if=pflash,unit=1,format=raw,file="$PVARS" \
    -drive file="$TARGET",format=raw,if=virtio \
    -vga none $P2GPU \
    -device virtio-keyboard-pci -device virtio-tablet-pci \
    $NET \
    $DISP -serial file:"$P2LOG" -name swm-dom0

kill "$SW" 2>/dev/null
