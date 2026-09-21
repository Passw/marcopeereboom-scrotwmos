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
# mk-installer.sh -- build the scrotwmos live installer image.
#
# The live installer is a RAM initramfs.  Booted (kernel + this initramfs),
# its /init is installer-init: it reads the plan (fw_cfg/cmdline) and runs
# `swmtool install` against the target disk.  Everything the install needs is
# inside:
#   - the live toolset swmtool runs in the live env: sfdisk (util-linux),
#     mkfs.vfat (dosfstools), mkfs.xfs (xfsprogs), mount, mkdir/cp/ln/chroot/
#     env/sync/tee (coreutils), xbps-install/xbps-query (xbps), udevd/modprobe.
#     (grub, useradd etc. run inside the TARGET chroot, from base-system+grub.)
#   - swmtool + bits.sh + the built scrotwmos tree bits.sh stages.
#   - the static dom0 swm-wl + our no-wacom libinput, staged into the target
#     by bits.sh (no wlroots/mesa in the installed dom0).
#   - /repo: a local xbps repo holding the target payload closure
#     (base-system, grub-x86_64-efi, terminus-font, xkeyboard-config), so the
#     install needs no mirror.
#
# usage: sudo sh mk-installer.sh
# env:   OUT     initramfs to write   (default ~/installer.initramfs.gz)
#        BUILD   scrotwmos build dir  (default <repo>/build)
#        MIRROR  xbps repo            (default repo-default.voidlinux.org/current)
#        CACHE   local xbps cache     (default /var/cache/xbps)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
OUT=${OUT:-$_home/installer.initramfs.gz}
OUTKERNEL=${OUTKERNEL:-$_home/installer.vmlinuz}
BUILD=${BUILD:-$REPO/build}
MIRROR=${MIRROR:-https://repo-default.voidlinux.org/current}
CACHE=${CACHE:-/var/cache/xbps}
LIVE=$(mktemp -d /var/tmp/swm-installer.XXXXXX)	# /var/tmp: disk, not the small tmpfs /tmp
_dry=						# the /repo-resolver root (made later); cleaned on exit too

[ "$(id -u)" -eq 0 ] || { echo "mk-installer: run as root" >&2; exit 1; }
SWMTOOL=$BUILD/installer/swmtool
[ -x "$SWMTOOL" ] || { echo "mk-installer: no swmtool at $SWMTOOL (make)" >&2; exit 1; }
[ -x "$BUILD/bin/swm-wl/dom0/swm-wl" ] || { echo "mk-installer: no static swm-wl (make -C bin/swm-wl static)" >&2; exit 1; }

cleanup() { rm -rf "$LIVE" ${_dry:+"$_dry"}; }
trap cleanup EXIT INT TERM

echo "mk-installer: live rootfs -> $LIVE"
install -d "$LIVE/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$LIVE/var/db/xbps/keys/" 2>/dev/null || true

# Keep the fat out even if a dependency would pull it: firmware is ~1.2G of
# driver blobs (linux-firmware-network alone is 438M) that a qemu/virtio guest
# and the thin appliance dom0 never touch.  The kernel package depends on the
# firmware metapackage, so without this firewall the `linux` line below drags
# it all in.  Same conf, same reason as mk-dom0-base.sh.  (A real-hardware
# image adds back only its own NIC/GPU firmware.)  This ignorepkg conf lives at
# ROOT/etc/xbps.d and is read for every -r ROOT install below.
firmware_firewall() {	# $1 = root to protect
	install -d "$1/etc/xbps.d"
	cat > "$1/etc/xbps.d/00-appliance-lean.conf" <<'CONF'
ignorepkg=linux-firmware
ignorepkg=linux-firmware-network
ignorepkg=linux-firmware-amd
ignorepkg=linux-firmware-intel
ignorepkg=linux-firmware-nvidia
ignorepkg=linux-firmware-broadcom
ignorepkg=wifi-firmware
ignorepkg=sof-firmware
ignorepkg=alsa-firmware
CONF
}
firmware_firewall "$LIVE"

xbps-rindex -a "$CACHE"/*.xbps >/dev/null 2>&1 || true
REPOS="--repository=$MIRROR --repository=$MIRROR/nonfree --repository=$CACHE"

echo "mk-installer: install the live toolset"
# sed: bits.sh's sqesc() quote-escaper pipes through it; without sed the
# quoted user/keyboard values come out EMPTY (a missing command in a command
# substitution yields nothing), which then breaks privsep's SUDO_UID at boot.
# tar: bits.sh stages the scrotwmos tree with it.  Neither is in coreutils.
# cryptsetup: plan.c forks it IN THE LIVE ENV to luksFormat/open the root when
# the answer sets encrypt=yes; util-linux does not provide it.  Present so the
# encrypted-install path is not a landmine (that path is not exercised by the
# graphical test, which uses encrypt=no).
XBPS_ARCH=x86_64 xbps-install -y -S $REPOS -c "$CACHE" -r "$LIVE" \
    base-files coreutils bash tar sed \
    util-linux dosfstools xfsprogs cryptsetup \
    xbps eudev kmod \
    linux7.2

# usrmerge symlinks + ldconfig/depmod triggers the foreign-root install skips.
XBPS_ARCH=x86_64 xbps-reconfigure -r "$LIVE" -f base-files 2>/dev/null || true
XBPS_ARCH=x86_64 xbps-reconfigure -r "$LIVE" -a 2>/dev/null || true
chroot "$LIVE" /usr/bin/ldconfig 2>/dev/null || true
# depmod so modprobe can resolve virtio_blk/xfs/vfat in the live env.
_krel=$(ls "$LIVE/usr/lib/modules" 2>/dev/null | head -1)
[ -n "$_krel" ] && { chroot "$LIVE" /usr/bin/depmod "$_krel" 2>/dev/null || depmod -b "$LIVE" "$_krel" 2>/dev/null || true; }
# The boot kernel must match these modules -- emit it from the same package.
_vmlinuz=$(ls "$LIVE"/boot/vmlinuz-* 2>/dev/null | head -1)
[ -n "$_vmlinuz" ] && cp "$_vmlinuz" "$OUTKERNEL" && \
    { [ -n "${SUDO_USER:-}" ] && chown "$SUDO_USER" "$OUTKERNEL" 2>/dev/null || true; }

echo "mk-installer: stage swmtool, bits.sh and the exact artifacts bits.sh pulls"
install -d "$LIVE/opt/scrotwmos/src"
# Stage ONLY what the install actually reads -- never the whole tree.  A blind
# tree copy drags in build/regress/ test volumes (multi-GB sparse files that
# overflow cpio's newc size field) and the kernel/wlroots source, bloating the
# RAM initramfs to gigabytes.  The install needs exactly:
#   - swmtool (the engine) and installer/bits.sh (it resolves this at
#     <bin>/../../installer/bits.sh -- see installer/install.c:resolve_bits)
#   - the fixed artifact list bits.sh itself tars into the target (binaries,
#     the signed guest blob + sig + Image, the tree pubkey, kernel-verify.sh)
#   - our no-wacom libinput the static dom0 swm-wl links against
_stage=$LIVE/opt/scrotwmos/src
# resolve the versioned libinput and Image so the glob is not left literal
_libinput=$(cd "$REPO" && ls build/dom0/prefix/lib/libinput.so.10.* 2>/dev/null | head -1)
[ -n "$_libinput" ] || { echo "mk-installer: no build/dom0/prefix/lib/libinput.so.10.* (MKAGENT_FLAVOR=dom0 mkagent.sh)" >&2; exit 1; }
( cd "$REPO" && tar cf - \
    installer/bits.sh \
    build/bin/swm-wl/swm-wl \
    build/bin/swm-wl/dom0/swm-wl \
    build/bin/swm-x11/swm-x11 \
    build/bin/swm-web/swm-web \
    build/bin/scrotwmd/scrotwmd \
    build/bin/scrotwmctl/scrotwmctl \
    build/installer/swmtool \
    build/vmm/swm-vmm \
    build/kernel/index build/kernel/index.sig \
    build/kernel/Image-guest-std-* \
    build/dom0/prefix/lib/"$(basename "$_libinput")" \
    kernel/keys/kernel.pub \
    scripts/kernel-verify.sh \
    scripts/start-swm.sh \
) | tar -C "$_stage" -xf -
install -m 0755 "$REPO/scripts/appliance/installer-init" "$LIVE/init"
# Bake a default plan into the initramfs at /plan.conf.  qemu passes the plan
# via fw_cfg (preferred); a metal boot has no fw_cfg, so GRUB puts swmplan=
# /plan.conf on the cmdline and installer-init reads this baked copy.
PLAN=${PLAN:-$REPO/scripts/appliance/plan-container.conf}
install -m 0644 "$PLAN" "$LIVE/plan.conf"
echo "mk-installer: baked plan $(basename "$PLAN") -> /plan.conf"

echo "mk-installer: build the bundled target repo (base-system + grub + font + keymaps)"
install -d "$LIVE/repo"
# Download-only resolves the full closure into the repo dir; a throwaway root
# holds the transaction db.  Then index it as a local repo.
_dry=$(mktemp -d /var/tmp/swm-dry.XXXXXX)
install -d "$_dry/var/db/xbps/keys"; cp /var/db/xbps/keys/*.plist "$_dry/var/db/xbps/keys/" 2>/dev/null || true
# Same firewall on the closure the TARGET installs from: base-system depends on
# `linux` -> firmware, so without this the bundled repo re-bundles the ~1.2G of
# firmware the target will never use either.
firmware_firewall "$_dry"
# The bundled repo must carry the SAME kernel the target installs (7.2), not
# base-system's LTS `linux` (linux6.18).  Ignore linux/linux6.18 in the closure
# resolver and name linux7.2 explicitly, matching plan.c's target firewall +
# explicit linux7.2 install -- so the offline target install resolves cleanly.
cat >> "$_dry/etc/xbps.d/00-appliance-lean.conf" <<'CONF'
ignorepkg=linux
ignorepkg=linux6.18
CONF
# libffi: the dom0 swm-wl's one runtime lib base-system does not pull (see
# installer/bits.sh RUNDEPS).  cryptsetup: plan.c installs it INTO the target
# for encrypt=yes (dracut's crypt module needs it in the target).  Bundle both
# so the offline install can add them.
XBPS_ARCH=x86_64 xbps-install -y -S $REPOS -c "$LIVE/repo" -r "$_dry" -D \
    base-system linux7.2 linux-base grub-x86_64-efi terminus-font xkeyboard-config libffi cryptsetup
rm -rf "$_dry"
xbps-rindex -a "$LIVE"/repo/*.xbps
echo "mk-installer: repo holds $(ls "$LIVE"/repo/*.xbps 2>/dev/null | wc -l) packages"

echo "mk-installer: packing $OUT"
( cd "$LIVE" && find . -print0 | cpio --null -o -H newc | gzip -1 ) > "$OUT"
gzip -t "$OUT" 2>/dev/null && [ -s "$OUT" ] || { echo "mk-installer: $OUT is empty or not valid gzip" >&2; exit 1; }
[ -n "${SUDO_USER:-}" ] && chown "$SUDO_USER" "$OUT" 2>/dev/null || true
echo "mk-installer: done -> $OUT ($(du -h "$OUT" | cut -f1))"
