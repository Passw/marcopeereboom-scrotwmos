#!/bin/sh
#
# run-install-test.sh -- the installer acceptance test.
#
# Phase 1: boot the live installer (installer.vmlinuz + installer.initramfs.gz)
#   with a BLANK target disk and the plan handed in via qemu fw_cfg.  The
#   installer installs unattended.  We watch the serial for its own completion
#   banner and stop the guest there (a -kernel/-initrd reboot would just re-run
#   the installer; the real reboot-into-disk is phase 2).
# Phase 2: boot the INSTALLED disk under OVMF -- firmware -> GRUB -> kernel ->
#   runit -> swm-wl -- with virtio-gpu + VNC, and a FRESH (empty) OVMF_VARS so
#   this doubles as an NVRAM-loss drill (the removable BOOTX64.EFI must boot
#   with no boot variables).  Verify honestly: the frame is a real desktop, not
#   a blank screen, and we booted the disk (no installer attached).
#
# Files only: the target is a file image; no real disk is ever touched.
#
# usage: sh run-install-test.sh
set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
H=$HOME
KERNEL=${KERNEL:-$H/installer.vmlinuz}
INITRD=${INITRD:-$H/installer.initramfs.gz}
PLAN=${PLAN:-$REPO/scripts/appliance/plan-graphical.conf}
OVMF=${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/qemu/edk2-i386-vars.fd}
WORK=/var/tmp/swmiso/install-test
QMP="$(dirname "$0")/qmp.c"
QMPBIN=/var/tmp/swmiso/qmp

for f in "$KERNEL" "$INITRD" "$PLAN" "$OVMF" "$OVMF_VARS"; do
	[ -e "$f" ] || { echo "run-install-test: missing $f" >&2; exit 1; }
done
mkdir -p "$WORK"
[ -x "$QMPBIN" ] && [ "$QMPBIN" -nt "$QMP" ] || cc -Wall -Wextra -o "$QMPBIN" "$QMP" || exit 1

TARGET="$WORK/target.img"
P1LOG="$WORK/phase1-install.log"
P2LOG="$WORK/phase2-boot.log"
SHOT="$WORK/desktop.ppm"
sudo -n sh -c 'echo 3 > /proc/sys/vm/drop_caches' 2>/dev/null || true

# ── Phase 1: unattended install to a blank disk ─────────────────────────
echo "== phase 1: install =="
rm -f "$TARGET"; fallocate -l 8G "$TARGET"
: > "$P1LOG"
# -no-reboot: the installer ends with `reboot -f` on success; without this the
# guest RESET would re-run the installer and re-wipe the freshly-installed disk,
# racing the harness.  With it, the guest reboot exits qemu cleanly -- the
# installer's own reboot becomes the stop signal (no kill race on the disk).
qemu-system-x86_64 -enable-kvm -cpu host -m 8192 -smp 4 \
    -kernel "$KERNEL" -initrd "$INITRD" \
    -append "console=ttyS0,115200 rw" \
    -drive file="$TARGET",format=raw,if=virtio \
    -fw_cfg name=opt/swmplan,file="$PLAN" \
    -no-reboot \
    -nographic -serial file:"$P1LOG" -display none \
    -name swm-installer &
Q1=$!
trap 'kill $Q1 2>/dev/null; wait $Q1 2>/dev/null' EXIT INT TERM

rc=timeout
i=0
while [ $i -lt 300 ]; do		# 600s: a full OS install + dracut under load
	if grep -qa 'INSTALL COMPLETE' "$P1LOG" 2>/dev/null; then rc=ok; break; fi
	if grep -qa 'INSTALL FAILED'   "$P1LOG" 2>/dev/null; then rc=fail; break; fi
	kill -0 $Q1 2>/dev/null || { rc=died; break; }
	sleep 2; i=$((i + 1))
done
kill $Q1 2>/dev/null; wait $Q1 2>/dev/null; trap - EXIT INT TERM
if [ "$rc" != ok ]; then
	echo "== phase 1 FAILED ($rc) =="; tail -30 "$P1LOG" | sed 's/^/    /'; exit 1
fi
echo "   install reported complete"

# ── Phase 2: boot the INSTALLED disk under OVMF, verify graphics ────────
echo "== phase 2: boot the installed disk (empty NVRAM) + verify =="
PVARS="$WORK/vars.fd"; cp "$OVMF_VARS" "$PVARS"      # fresh vars = NVRAM-loss drill
SOCK="$WORK/p2.sock"; rm -f "$SOCK"; : > "$P2LOG"
qemu-system-x86_64 -enable-kvm -M q35 -cpu host -m 4096 -smp 4 \
    -drive if=pflash,unit=0,format=raw,readonly=on,file="$OVMF" \
    -drive if=pflash,unit=1,format=raw,file="$PVARS" \
    -drive file="$TARGET",format=raw,if=virtio \
    -vga none -device virtio-gpu-pci \
    -device virtio-keyboard-pci -device virtio-tablet-pci \
    -serial file:"$P2LOG" -vnc 127.0.0.1:3 \
    -qmp unix:"$SOCK",server,nowait -name swm-installed &
Q2=$!
trap 'kill $Q2 2>/dev/null; wait $Q2 2>/dev/null' EXIT INT TERM

i=0
while [ $i -lt 90 ]; do
	# The installed dom0 logs its boot to serial; wait for the hostname or a
	# fatal boot failure.  The compositor itself renders to the graphical VT
	# and logs to /var/log/swm-wl.log on the disk (read below) -- it does not
	# print to this serial, so do not wait on a serial compositor marker.
	if grep -qa 'scrotwmos' "$P2LOG" 2>/dev/null && [ -S "$SOCK" ]; then break; fi
	if grep -qaiE 'Kernel panic|No bootable device|BdsDxe: failed' "$P2LOG" 2>/dev/null; then break; fi
	kill -0 $Q2 2>/dev/null || break
	sleep 2; i=$((i + 1))
done

# Capture and verify the frame by polling to a deadline -- no fixed-sleep
# guess (cold DRM+font init varies).  A STALE frame cannot pass: the shot files
# are removed first, each attempt takes a fresh shot, and a failed screendump
# is not swallowed.  The honest compositor-up signal has TWO required parts:
#   (a) TEAL BAR, not a text console.  The scrotwmos bar's background is teal
#       (mean green,blue >> red).  A booted-but-compositor-dead system leaves
#       the kernel fbcon up: white text on black, i.e. mean r==g==b -- which
#       FAILS the teal test.  A black screen (all ~0) fails it too.
#   (b) RENDERED TEXT: a non-trivial fraction of bright pixels in the bar
#       interior (workspace/layout marks + Terminus clock).  A teal bar with no
#       glyphs (font not found) fails this.
# Both together prove compositor + seat + DRM render + font stack, and that the
# frame is the scrotwmos bar specifically -- not fbcon, not GRUB, not black.
PNG="$WORK/desktop.png"
rm -f "$SHOT" "$PNG"
frame_ok=0; mc=""; tf=0; teal=no; txt=no
j=0
while [ $j -lt 45 ]; do		# up to ~90s for the service to start + render
	kill -0 $Q2 2>/dev/null || { echo "   phase-2 qemu exited before a frame" >&2; break; }
	rm -f "$SHOT" "$PNG"
	if "$QMPBIN" "$SOCK" shot "$SHOT" 2>/dev/null && [ -s "$SHOT" ]; then
		magick "$SHOT" "$PNG" 2>/dev/null || convert "$SHOT" "$PNG" 2>/dev/null || true
		mc=$(magick "$PNG" -crop 1280x22+0+1 +repage \
		    -format '%[fx:mean.r] %[fx:mean.g] %[fx:mean.b]' info: 2>/dev/null)
		tf=$(magick "$PNG" -crop 1200x18+40+3 +repage -threshold 55% \
		    -format '%[fx:mean]' info: 2>/dev/null || echo 0)
		teal=$(printf '%s' "$mc" | awk '{print ($2 > 2*$1 && $3 > 2*$1 && $2 > 0.005) ? "yes" : "no"}')
		txt=$(awk -v v="$tf" 'BEGIN{print (v+0 > 0.003) ? "yes" : "no"}')
		[ "$teal" = yes ] && [ "$txt" = yes ] && { frame_ok=1; break; }
	fi
	sleep 2; j=$((j + 1))
done
kill $Q2 2>/dev/null; wait $Q2 2>/dev/null; trap - EXIT INT TERM

# The compositor's on-disk log (/var/log/swm-wl.log) is read for DIAGNOSIS
# only, never as the gate: on success swm-wl keeps running and the phase-2
# power-off loses its buffered stdout, so an empty log here is normal.
WLLOG=$(sudo -n sh -c '
	LO=$(losetup -f --show -P "'"$TARGET"'" 2>/dev/null) || exit 0
	M=$(mktemp -d); mount -o ro,nouuid "${LO}p2" "$M" 2>/dev/null &&
	    cat "$M/var/log/swm-wl.log" 2>/dev/null
	umount "$M" 2>/dev/null; rmdir "$M" 2>/dev/null; losetup -d "$LO" 2>/dev/null
' 2>/dev/null)

# ── honest verdict ──────────────────────────────────────────────────────
echo "== verdict =="
ok=1
# 1. Booted the disk, not the installer: by construction (no initrd in phase 2).
grep -qa 'scrotwmos' "$P2LOG" 2>/dev/null && echo "   [ok] hostname/scrotwmos seen on serial" || { echo "   [FAIL] no hostname on serial -- disk did not boot"; ok=0; }
# 2. The scrotwmos compositor rendered its Terminus bar (see the two-part test
#    above): teal bar background AND rendered glyphs.  This is the frame in
#    hand, freshly captured this run, not a stale file.
if [ "$frame_ok" -eq 1 ]; then
	echo "   [ok] scrotwmos teal bar with Terminus text rendered"
	echo "        color(r g b)=[$mc] text-frac=$tf -> compositor+seat+DRM+font all up"
else
	echo "   [FAIL] no scrotwmos desktop frame (teal=$teal text=$txt color=[$mc] frac=$tf)"
	echo "          a compositor-dead boot leaves fbcon (white-on-black), which fails the teal test"
	ok=0
fi
# 3. Diagnostic only: the compositor log if the power-off happened to flush it.
if [ -n "$WLLOG" ]; then
	echo "   swm-wl.log (diagnostic):"; printf '%s\n' "$WLLOG" | sed 's/^/       /'
	printf '%s' "$WLLOG" | grep -qaiE 'error|failed|cannot open|invalid' && { echo "   [FAIL] swm-wl.log carries an error (see above)"; ok=0; }
fi

echo "   shots: $SHOT / $WORK/desktop.png ; logs: $P1LOG $P2LOG"
[ "$ok" -eq 1 ] && { echo "== ITEM 3: PASS =="; exit 0; } || { echo "== ITEM 3: FAIL =="; tail -20 "$P2LOG" | sed 's/^/    /'; exit 1; }
