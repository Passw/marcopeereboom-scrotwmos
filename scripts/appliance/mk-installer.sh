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
#        MIRROR  xbps repo            (default repo-fastly.voidlinux.org/current)
#        CACHE   local xbps cache     (default /var/cache/xbps)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
OUT=${OUT:-$_home/installer.initramfs.gz}
OUTKERNEL=${OUTKERNEL:-$_home/installer.vmlinuz}
BUILD=${BUILD:-$REPO/build}
MIRROR=${MIRROR:-https://repo-fastly.voidlinux.org/current}
CACHE=${CACHE:-/var/cache/xbps}
# dom0 is a musl target (byol=glibc, dom0=musl).  TARGET_ARCH drives the
# bundled repo and which swm-wl/libinput get staged.  The LIVE installer
# itself stays glibc x86_64 -- it just runs xbps against a musl target.
TARGET_ARCH=${TARGET_ARCH:-x86_64-musl}
case "$TARGET_ARCH" in
x86_64)		TGT_LIBC=glibc; TGT_MIRROR=$MIRROR; MUSLBUILD= ;;
x86_64-musl)	TGT_LIBC=musl;  TGT_MIRROR=$MIRROR/musl
		MUSLBUILD=$_home/musl-dev/muslbuild ;;
*)		echo "mk-installer: unknown TARGET_ARCH $TARGET_ARCH" >&2; exit 1 ;;
esac
LIVE=$(mktemp -d /var/tmp/swm-installer.XXXXXX)	# /var/tmp: disk, not the small tmpfs /tmp
_dry=						# the /repo-resolver root (made later); cleaned on exit too

[ "$(id -u)" -eq 0 ] || { echo "mk-installer: run as root" >&2; exit 1; }
SWMTOOL=$BUILD/installer/swmtool
[ -x "$SWMTOOL" ] || { echo "mk-installer: no swmtool at $SWMTOOL (make)" >&2; exit 1; }
# dom0 is musl: the compositor is the fully-static MUSL swm-wl (mk-musl-swmwl.sh),
# not a glibc build.  Require that; a glibc/byol target uses the dynamic swm-wl.
if [ -n "$MUSLBUILD" ]; then
	[ -x "$MUSLBUILD/bin/swm-wl/dom0/swm-wl" ] || { echo "mk-installer: no musl static swm-wl at $MUSLBUILD/bin/swm-wl/dom0/swm-wl (sudo sh scripts/appliance/mk-musl-swmwl.sh)" >&2; exit 1; }
else
	[ -x "$BUILD/bin/swm-wl/swm-wl" ] || { echo "mk-installer: no swm-wl (make)" >&2; exit 1; }
fi

cleanup() { rm -rf "$LIVE" ${_dry:+"$_dry"}; }
trap cleanup EXIT INT TERM HUP

echo "mk-installer: live rootfs -> $LIVE"
install -d "$LIVE/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$LIVE/var/db/xbps/keys/" ||
    { echo "mk-installer: no repo key copied from /var/db/xbps/keys: xbps would trust whatever key the mirror serves" >&2; exit 1; }

# Keep the fat out even if a dependency would pull it: firmware is ~1.2G of
# driver blobs (linux-firmware-network alone is 438M) that a qemu/virtio guest
# and the thin appliance dom0 never touch.  The kernel package depends on the
# firmware metapackage, so without this firewall the `linux` line below drags
# it all in.  (A real-hardware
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
#   - the fully-static MUSL dom0 compositor (staged directly below)
_stage=$LIVE/opt/scrotwmos/src
# The session/byol binaries + kernel artifacts from the glibc build/ tree.
# NO libinput.so and NO glibc dom0 swm-wl: the dom0 compositor is one
# fully-static musl binary with libinput/libudev/libffi linked in, staged
# straight from the musl build below.
( cd "$REPO" && tar cf - \
    installer/bits.sh \
    build/bin/swm-wl/swm-wl \
    build/bin/swm-x11/swm-x11 \
    build/bin/swm-web/swm-web \
    build/bin/scrotwmd/scrotwmd \
    build/bin/scrotwmctl/scrotwmctl \
    build/installer/swmtool \
    build/vmm/swm-vmm \
    build/kernel/index build/kernel/index.sig \
    build/kernel/Image-guest-std-* \
    kernel/keys/kernel.pub \
    scripts/kernel-verify.sh \
    scripts/start-swm.sh \
) | tar -C "$_stage" -xf -
# The dom0 compositor: the fully-static MUSL swm-wl (no ld-musl, no .so).
# Staged directly -- there is no glibc dom0 build any more -- and checked
# static here so a dynamic binary never reaches the desert.
if [ -n "$MUSLBUILD" ]; then
	_mwl=$MUSLBUILD/bin/swm-wl/dom0/swm-wl
	[ -x "$_mwl" ] || { echo "mk-installer: no musl swm-wl at $_mwl (sudo sh scripts/appliance/mk-musl-swmwl.sh)" >&2; exit 1; }
	_ni=$(readelf -l "$_mwl" 2>/dev/null | grep -c INTERP || true)
	_nn=$(readelf -d "$_mwl" 2>/dev/null | grep -c NEEDED || true)
	[ "$_ni" = 0 ] && [ "$_nn" = 0 ] || { echo "mk-installer: musl dom0 swm-wl is NOT fully static (INTERP=$_ni DT_NEEDED=$_nn)" >&2; exit 1; }
	install -D -m 0755 "$_mwl" "$_stage/build/bin/swm-wl/dom0/swm-wl"
	echo "mk-installer: staged the fully-static musl dom0 swm-wl"
else
	# glibc/byol target: no musl dom0; stage the glibc dom0 build if built.
	[ -x "$BUILD/bin/swm-wl/dom0/swm-wl" ] &&
	    install -D -m 0755 "$BUILD/bin/swm-wl/dom0/swm-wl" \
	        "$_stage/build/bin/swm-wl/dom0/swm-wl"
fi
install -m 0755 "$REPO/scripts/appliance/installer-init" "$LIVE/init"
# Bake a default plan into the initramfs at /plan.conf.  qemu passes the plan
# via fw_cfg (preferred); a metal boot has no fw_cfg, so GRUB puts swmplan=
# /plan.conf on the cmdline and installer-init reads this baked copy.
PLAN=${PLAN:-$REPO/scripts/appliance/plan-container.conf}
install -m 0644 "$PLAN" "$LIVE/plan.conf"
echo "mk-installer: baked plan $(basename "$PLAN") -> /plan.conf"

echo "mk-installer: build the bundled target repo ($TARGET_ARCH desert closure)"
install -d "$LIVE/repo"
# Download-only resolves the full closure into the repo dir; a throwaway root
# holds the transaction db.  Then index it as a local repo.  The closure is
# the TARGET's arch ($TARGET_ARCH) from the target mirror, not the host's.
_dry=$(mktemp -d /var/tmp/swm-dry.XXXXXX)
install -d "$_dry/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$_dry/var/db/xbps/keys/" ||
    { echo "mk-installer: no repo key copied from /var/db/xbps/keys: xbps would trust whatever key the mirror serves" >&2; exit 1; }
firmware_firewall "$_dry"
# Kernel pinned to 7.2 (not the LTS `linux`/linux6.18), matching plan.c's
# target firewall + explicit linux7.2, so the offline target install resolves.
cat >> "$_dry/etc/xbps.d/00-appliance-lean.conf" <<'CONF'
ignorepkg=linux
ignorepkg=linux6.18
CONF
# The exact desert plan.c installs (dom0), resolved from the target mirror at
# the target arch, plus cryptsetup for the encrypt=yes path.  A superset would
# also work, but resolving the precise desert keeps the bundle honest and lean.
# No $CACHE here: it holds the host's glibc packages, all "unmatched arch"
# under XBPS_ARCH=$TARGET_ARCH -- a dead repo that only reads as if it helps.
TGT_REPOS="--repository=$TGT_MIRROR --repository=$TGT_MIRROR/nonfree"
XBPS_ARCH=$TARGET_ARCH xbps-install -y -S $TGT_REPOS -c "$LIVE/repo" -r "$_dry" -D \
    "$TGT_LIBC" base-files runit-void eudev xkeyboard-config terminus-font \
    coreutils kbd util-linux xfsprogs dosfstools sed grep tar gzip kmod xbps \
    bash findutils tzdata linux7.2 linux-base grub-x86_64-efi cryptsetup
rm -rf "$_dry"
# rindex MUST be told the target arch: on a glibc host it otherwise indexes
# to x86_64-repodata and ignores every x86_64-musl package as "unmatched
# arch", leaving the bundle with .xbps files but no musl index -- the target
# install then finds nothing and fails at the base step.
XBPS_ARCH=$TARGET_ARCH xbps-rindex -a "$LIVE"/repo/*.xbps
[ -f "$LIVE/repo/$TARGET_ARCH-repodata" ] || \
    { echo "mk-installer: $TARGET_ARCH-repodata not built -- rindex arch wrong" >&2; exit 1; }
echo "mk-installer: repo holds $(ls "$LIVE"/repo/*.xbps 2>/dev/null | wc -l) packages ($TARGET_ARCH)"

echo "mk-installer: packing $OUT"
( cd "$LIVE" && find . -print0 | cpio --null -o -H newc | gzip -1 ) > "$OUT"
gzip -t "$OUT" 2>/dev/null && [ -s "$OUT" ] || { echo "mk-installer: $OUT is empty or not valid gzip" >&2; exit 1; }
[ -n "${SUDO_USER:-}" ] && chown "$SUDO_USER" "$OUT" 2>/dev/null || true
echo "mk-installer: done -> $OUT ($(du -h "$OUT" | cut -f1))"
