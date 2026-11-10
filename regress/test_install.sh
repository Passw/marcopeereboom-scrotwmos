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
# it, encrypts the root and fills it (swmtool fill byol: the Void base
# with a kernel, the userland, scrotwmos from the release's byol tree) --
# the whole real, destructive path.  Then the image is opened and mounted
# back and read like a schema: the ESP carries byol's boot stub, a kernel
# for it and its keys, the root a kernel and an initramfs, fstab names
# the label, the login user (bash) and
# its group exist, the rescue set is there, and the scrotwmos tree and
# its swm-wl service (the glibc compositor, the keyboard on its launch
# env) are in place, swmtool on the PATH (the tree's static one), dhcpcd
# on and VT 2's getty off.
#
# Test box only: it needs root (partition, mkfs, loop, chroot), the Void
# install tools, and a reachable repo for xbps.  Every one of those is a
# skip when absent, so it does not run on a plain dev box.  A booting-
# under-qemu leg is the next step; this proves the bytes on the disk.
#
# usage: sh test_install.sh
#   env: MIRROR  the repo the install fetches from (default the
#                installer's, repo-fastly.voidlinux.org)

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"
USER_NAME=installtest
KBD=us
HOSTNAME=installbox
PW="install test password"
MAPPER=swminstalltest

. "$ROOT/regress/tally.sh"
PLAN=20

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
# byol's tree, the one list (mk-byol-tree.sh): its binaries built.
for _b in bin/swm-wl/swm-wl bin/scrotwmctl/scrotwmctl agent/scrotwmd \
    static/swmtool vmm/swm-vmm; do
	[ -x "$ROOT/build/$_b" ] ||
	    skip "no built $_b (make && make vmm && make swmtool-static)"
done
[ -f "$ROOT/build/kernel/index" ] || skip "no guest blob (make kernel)"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
for t in losetup sfdisk mkfs.vfat mkfs.xfs xbps-install chroot cryptsetup; do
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
	[ ! -e "/dev/mapper/$MAPPER" ] ||
	    sudo -n cryptsetup close "$MAPPER" 2>/dev/null || true
	# The install's own mapper, if it died with it open.
	# Every partition's, not one number: the root is p3, after the swap.
	if [ -n "$LOOP" ]; then
		for _m in /dev/mapper/swmroot-"${LOOP#/dev/}"p*; do
			[ -e "$_m" ] && sudo -n cryptsetup close \
			    "${_m#/dev/mapper/}" 2>/dev/null
		done
	fi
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

# byol's tree, made here as the release makes it, never in the checkout's
# build/.  One that fails stops the suite: an install from whatever is
# lying around would prove the wrong binary.
sh "$ROOT/scripts/appliance/mk-byol-tree.sh" "$WORK/release/byol" ||
    { fail "mk-byol-tree.sh failed"; exit 1; }

# An 8 GiB sparse image, on a partition-scanning loop device.
truncate -s 8G "$IMG"
LOOP=$(sudo -n losetup -fP --show "$IMG") || {
	skip_note "losetup failed" "$PLAN"
	tally_done
}

# Build the answer file naming the loop device explicitly (it is blank).
# byol by name: an unset base is dom0, which takes worlds.  No hash, as
# the wizard writes it: install makes the login's from byol's one
# password, handed to it by env.  A swap of 1G, filled.
cat > "$WORK/answer" <<EOF
base = byol
keyboard = $KBD
disk = $LOOP
hostname = $HOSTNAME
user = $USER_NAME
timezone = UTC
swap = 1G
EOF
[ -z "${MIRROR:-}" ] || echo "repo = $MIRROR" >> "$WORK/answer"

# The kernel's word first: the loop held as active swap -- an exclusive
# claim that neither the mounts file nor sysfs holders show -- is refused
# at the gate, and nothing runs on it.
_held=""
if sudo -n mkswap "$LOOP" > /dev/null 2>&1 &&
    sudo -n swapon "$LOOP" 2>/dev/null; then
	_held=1
	sudo -n env SWM_LUKS_PASSPHRASE="$PW" SWM_TARGET="$TARGET" \
	    SWM_RELEASE="$WORK/release" "$SWMTOOL" install "$WORK/answer" \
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

if sudo -n env SWM_LUKS_PASSPHRASE="$PW" SWM_TARGET="$TARGET" \
    SWM_RELEASE="$WORK/release" "$SWMTOOL" install "$WORK/answer" \
    > "$LOG" 2>&1; then
	pass "swmtool install ran to completion"
else
	sed 's/^/    /' "$LOG" | tail -40
	fail "swmtool install failed"
	skip_note "install did not complete; skipping the on-disk checks" 17
	tally_done
fi

# Open and mount the installed image back for inspection: the password
# opens the root (partition 3, past the swap), as the stub's keys do at
# boot.
printf '%s' "$PW" | sudo -n cryptsetup open --key-file - "${LOOP}p3" \
    "$MAPPER" 2>/dev/null
sudo -n mount "/dev/mapper/$MAPPER" "$CHECK" 2>/dev/null
sudo -n mkdir -p "$CHECK/boot/efi"
sudo -n mount "${LOOP}p1" "$CHECK/boot/efi" 2>/dev/null

# --- read the disk like a schema ---

sudo -n cmp -s "$CHECK/boot/efi/EFI/BOOT/BOOTX64.EFI" \
    "$CHECK/usr/lib/scrotwmos/build/swmstub/byolstub.efi" \
	&& pass "the ESP carries byol's stub (EFI/BOOT/BOOTX64.EFI)" \
	|| fail "no byol stub at the ESP's removable path"

_v=$(sudo -n sed -n 1p "$CHECK/boot/efi/EFI/scrotwmos/kernels" 2>/dev/null)
[ -n "$_v" ] &&
    sudo -n test -s "$CHECK/boot/efi/EFI/scrotwmos/$_v/vmlinuz" &&
    sudo -n test -s "$CHECK/boot/efi/EFI/scrotwmos/$_v/initrd" &&
    sudo -n test -s "$CHECK/boot/efi/EFI/scrotwmos/keys.wrap" &&
    ! sudo -n test -e "$CHECK/boot/grub" \
	&& pass "the stub's kernel and keys are on the ESP, no GRUB" \
	|| fail "the stub has no kernel or keys, or GRUB is there"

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

sudo -n grep -q "^$USER_NAME:\\\$6\\\$rounds=1000000\\\$" "$CHECK/etc/shadow" \
    2>/dev/null &&
    sudo -n grep -q "^swmswap  PARTUUID=.*  /dev/urandom  swap," \
    "$CHECK/etc/crypttab" 2>/dev/null &&
    sudo -n grep -q "^/dev/mapper/swmswap  none  swap" "$CHECK/etc/fstab" \
    2>/dev/null \
	&& pass "install made the login's hash at cost; the swap, a new key each boot" \
	|| fail "no login hash at cost, or no swap"

sudo -n grep -q "^$USER_NAME:.*:/bin/bash$" "$CHECK/etc/passwd" 2>/dev/null \
	&& pass "the login user exists, its shell bash" \
	|| fail "the login user is missing, or not on bash"

sudo -n grep -q "^kvm:.*[:,]$USER_NAME" "$CHECK/etc/group" 2>/dev/null \
	&& pass "the user is in the kvm group" \
	|| fail "the user is not in the kvm group"

sudo -n test -L "$CHECK/etc/localtime" \
	&& pass "the timezone (localtime) is set" \
	|| fail "the timezone is not set"

sudo -n test -x "$CHECK/usr/lib/scrotwmos/build/bin/swm-wl/swm-wl" \
	&& sudo -n test -f "$CHECK/usr/lib/scrotwmos/scripts/kernel-verify.sh" \
	&& pass "the scrotwmos tree is provisioned" \
	|| fail "the scrotwmos tree is missing"

[ "$(sudo -n readlink "$CHECK/usr/local/bin/swm-wl")" = \
    /usr/lib/scrotwmos/build/bin/swm-wl/swm-wl ] \
	&& pass "swm-wl is the glibc compositor, not the dom0's" \
	|| fail "swm-wl links elsewhere"

[ "$(sudo -n readlink "$CHECK/usr/local/bin/swmtool")" = \
    /usr/lib/scrotwmos/build/static/swmtool ] \
	&& "$CHECK/usr/lib/scrotwmos/build/static/swmtool" help > /dev/null \
	&& pass "swmtool is the static one from the tree, and runs" \
	|| fail "no swmtool on the PATH, or it does not run"

sudo -n sh -c 'for b in cryptsetup ddrescue nvme parted tmux; do
	[ -x "$1/usr/bin/$b" ] || exit 1; done' _ "$CHECK" \
	&& pass "the rescue and shell sets are installed" \
	|| fail "a rescue or shell package is missing"

sudo -n test -f "$CHECK/etc/sv/swm-wl/run" \
	&& pass "the swm-wl runit service is installed" \
	|| fail "the swm-wl service is missing"

sudo -n grep -q "XKB_DEFAULT_LAYOUT" "$CHECK/etc/sv/swm-wl/run" 2>/dev/null \
	&& sudo -n grep -q "SWM_KEYBOARD='$KBD'" "$CHECK/etc/sv/swm-wl/run" \
	    2>/dev/null \
	&& pass "the keyboard rides onto the compositor's launch env" \
	|| fail "the keyboard did not reach the service"

[ "$(sudo -n readlink "$CHECK/etc/runit/runsvdir/default/dhcpcd")" = \
    /etc/sv/dhcpcd ] && ! sudo -n test -L \
    "$CHECK/etc/runit/runsvdir/default/agetty-tty2" \
    && sudo -n test -f "$CHECK/etc/sv/agetty-tty2/down" \
	&& pass "dhcpcd is on, VT 2's getty off" \
	|| fail "dhcpcd off, or a getty on VT 2"

sudo -n test -s "$CHECK/etc/scrotwmos/install-manifest.txt" \
	&& pass "the package manifest was recorded (reproducibility)" \
	|| fail "no package manifest recorded"

tally_done
