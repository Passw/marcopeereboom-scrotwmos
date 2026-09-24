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
# swmtool install, end to end, against a file standing in for a disk.
#
# A blank image on a loop device is the disk; swmtool install partitions
# it, lays a Void base with a kernel and GRUB, and provisions scrotwmos
# through bits.sh -- the whole real, destructive path.  Then the image is
# mounted back and read like a schema: the ESP carries a removable GRUB,
# the root a kernel, an initramfs and grub.cfg, fstab names the label,
# the login user and its group exist, and the scrotwmos tree and its
# swm-wl service (with the keyboard on its launch env) are in place.
#
# Test box only: it needs root (partition, mkfs, loop, chroot), the Void
# install tools, and a reachable repo for xbps.  Every one of those is a
# skip when absent, so it does not run on a plain dev box.  A booting-
# under-qemu leg is the next step; this proves the bytes on the disk.
#
# usage: sh test_install.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"
BITS="$ROOT/installer/bits.sh"
USER_NAME=installtest
KBD=us
HOSTNAME=installbox

. "$ROOT/regress/tally.sh"
PLAN=15

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
. "$ROOT/regress/bits_src.sh"
[ -x "$MUSL_DOM0_WL" ] ||
    skip "no musl dom0 swm-wl (sudo sh scripts/appliance/mk-musl-swmwl.sh)"
[ -x "$ROOT/build/bin/scrotwmd/scrotwmd" ] || skip "no built scrotwmd (make)"
# And byol's own glibc binaries, the ones bits.sh stages past the dom0 set.
for _b in bin/swm-wl/swm-wl bin/swm-x11/swm-x11 bin/swm-web/swm-web \
    bin/scrotwmctl/scrotwmctl installer/swmtool vmm/swm-vmm; do
	[ -x "$ROOT/build/$_b" ] || skip "no built $_b (make && make vmm)"
done
[ -f "$ROOT/build/kernel/index" ] || skip "no guest blob (make kernel)"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
for t in losetup sfdisk mkfs.vfat mkfs.xfs xbps-install grub-install \
    grub-mkconfig chroot; do
	command -v "$t" > /dev/null 2>&1 || skip "no $t"
done
# xbps needs a reachable repo; probe the default mirror's index cheaply.
sudo -n xbps-install -S -n > /dev/null 2>&1 || \
    skip "no reachable xbps repo (network)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/install.XXXXXX")
IMG="$WORK/disk.img"
TARGET="$WORK/target"
CHECK="$WORK/check"
LOG="$WORK/install.log"
LOOP=""
mkdir -p "$TARGET" "$CHECK"

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	# Unmount anything we or the installer left mounted, innermost first.
	# The plan rbinds host /dev, /proc, /sys under $TARGET; if those are
	# still mounted, rm -rf would recurse into them and delete real
	# device nodes.  So refuse to rm while anything under $WORK is still
	# a mountpoint -- leak the temp dir loudly instead of eating /dev.
	sudo -n umount -R "$CHECK" 2>/dev/null || true
	sudo -n umount -R "$TARGET" 2>/dev/null || true
	[ -n "$LOOP" ] && sudo -n losetup -d "$LOOP" 2>/dev/null || true
	if grep -q " $WORK" /proc/mounts 2>/dev/null; then
		echo "test_install: WARNING: mounts remain under $WORK;" \
		    "refusing to rm -rf. Clean up by hand." >&2
		grep " $WORK" /proc/mounts >&2 || true
		return
	fi
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# bits.sh's inputs, staged here and never in the checkout's build/.  A
# stage that fails stops the suite: an install from whatever is lying
# around would prove the wrong binary.
_why=$(bits_src_why "$WORK/src" byol)
[ -z "$_why" ] || { fail "$_why"; exit 1; }

# An 8 GiB sparse image, on a partition-scanning loop device.
truncate -s 8G "$IMG"
LOOP=$(sudo -n losetup -fP --show "$IMG") || {
	skip_note "losetup failed" "$PLAN"
	tally_done
}

# Build the answer file naming the loop device explicitly (it is blank).
# byol by name: this proves the login user, its groups and the byol tree,
# and an unset base is dom0, which has none of them.  The dom0
# install is test_boot.sh's.
cat > "$WORK/answer" <<EOF
base = byol
keyboard = $KBD
disk = $LOOP
hostname = $HOSTNAME
user = $USER_NAME
password_hash = \$6\$rounds=4096\$abcd\$0123456789
timezone = UTC
EOF

# The kernel's word first: the loop held as active swap -- an exclusive
# claim that neither the mounts file nor sysfs holders show -- is refused
# at the gate, and nothing runs on it.
_held=""
if sudo -n mkswap "$LOOP" > /dev/null 2>&1 &&
    sudo -n swapon "$LOOP" 2>/dev/null; then
	_held=1
	sudo -n env SWM_TARGET="$TARGET" SWM_BITS="$BITS" \
	    SCROTWMOS_SRC="$WORK/src" "$SWMTOOL" install "$WORK/answer" \
	    > "$WORK/held.log" 2>&1
	_rc=$?
	sudo -n swapoff "$LOOP" 2>/dev/null || true
	sudo -n wipefs -a "$LOOP" > /dev/null 2>&1 || true
	{ [ $_rc -ne 0 ] &&
	    grep -q "in use (the kernel holds it)" "$WORK/held.log" &&
	    ! grep -q "partition the disk" "$WORK/held.log"; } &&
	    pass "a disk the kernel holds (swap on it) is refused, nothing run" ||
	    { sed 's/^/    /' "$WORK/held.log" | tail -10
	      fail "a held disk was not refused at the kernel's word"; }
fi
[ -n "$_held" ] || skip_note "mkswap/swapon on the loop failed" 1

if sudo -n env SWM_TARGET="$TARGET" SWM_BITS="$BITS" \
    SCROTWMOS_SRC="$WORK/src" "$SWMTOOL" install "$WORK/answer" \
    > "$LOG" 2>&1; then
	pass "swmtool install ran to completion"
else
	sed 's/^/    /' "$LOG" | tail -40
	fail "swmtool install failed"
	skip_note "install did not complete; skipping the on-disk checks" 13
	tally_done
fi

# Mount the installed image back for inspection.
sudo -n mount "${LOOP}p2" "$CHECK" 2>/dev/null
sudo -n mkdir -p "$CHECK/boot/efi"
sudo -n mount "${LOOP}p1" "$CHECK/boot/efi" 2>/dev/null

# --- read the disk like a schema ---

sudo -n test -f "$CHECK/boot/efi/EFI/BOOT/BOOTX64.EFI" \
	&& pass "the ESP carries a removable GRUB (EFI/BOOT/BOOTX64.EFI)" \
	|| fail "no removable GRUB on the ESP"

sudo -n test -f "$CHECK/boot/grub/grub.cfg" \
	&& pass "grub.cfg is on the root" \
	|| fail "no grub.cfg"

if sudo -n sh -c 'ls "$1"/boot/vmlinuz-* >/dev/null 2>&1' _ "$CHECK"; then
	pass "a kernel is installed under /boot"
else
	fail "no kernel under /boot"
fi

if sudo -n sh -c 'ls "$1"/boot/initramfs-* >/dev/null 2>&1' _ "$CHECK"; then
	pass "an initramfs is generated under /boot"
else
	fail "no initramfs under /boot"
fi

sudo -n grep -q 'LABEL=void-root' "$CHECK/etc/fstab" 2>/dev/null \
	&& pass "fstab references the root label" \
	|| fail "fstab does not reference the root label"

sudo -n grep -qx "$HOSTNAME" "$CHECK/etc/hostname" 2>/dev/null \
	&& pass "the hostname is set" \
	|| fail "the hostname is not set"

sudo -n grep -q "^$USER_NAME:" "$CHECK/etc/passwd" 2>/dev/null \
	&& pass "the login user exists" \
	|| fail "the login user is missing"

sudo -n grep -q "^kvm:.*[:,]$USER_NAME" "$CHECK/etc/group" 2>/dev/null \
	&& pass "the user is in the kvm group" \
	|| fail "the user is not in the kvm group"

sudo -n test -L "$CHECK/etc/localtime" \
	&& pass "the timezone (localtime) is set" \
	|| fail "the timezone is not set"

sudo -n test -x "$CHECK/usr/lib/scrotwmos/build/bin/swm-wl/swm-wl" \
	&& pass "the scrotwmos tree is provisioned" \
	|| fail "the scrotwmos tree is missing"

sudo -n test -f "$CHECK/etc/sv/swm-wl/run" \
	&& pass "the swm-wl runit service is installed" \
	|| fail "the swm-wl service is missing"

sudo -n grep -q "XKB_DEFAULT_LAYOUT" "$CHECK/etc/sv/swm-wl/run" 2>/dev/null \
	&& sudo -n grep -q "SWM_KEYBOARD='$KBD'" "$CHECK/etc/sv/swm-wl/run" \
	    2>/dev/null \
	&& pass "the keyboard rides onto the compositor's launch env" \
	|| fail "the keyboard did not reach the service"

sudo -n test -s "$CHECK/etc/scrotwmos/install-manifest.txt" \
	&& pass "the package manifest was recorded (reproducibility)" \
	|| fail "no package manifest recorded"

tally_done
