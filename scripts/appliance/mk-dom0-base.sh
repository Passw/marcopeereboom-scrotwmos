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
# mk-dom0-base.sh -- lay the dom0 root the run-mode demo boots.
#
# The compositor comes from ONE place: the `scrotwmos` xbps package (the
# fully-static musl swm-wl + its config + the bar fonts).  This script does
# not stage a swm-wl by hand -- it xbps-installs the package, exactly as the
# UKI (mkkernel -f host) and the disk installer do.  Everything else here is
# the initramfs-as-OS *scaffolding* the demo's dom0-init shell needs before
# it execs the compositor: a shell, coreutils, mount/switch_root, modprobe,
# udev, ip, and the modular Void kernel this demo boots (-kernel/-initrd).
# All musl -- there is no glibc in this root.
#
# The real appliance (the UKI / disk install) runs swm-wl as PID 1 with no
# shell scaffolding; this root is the demo harness's equivalent so run-mode
# can drive the full app suite (foot/gvim/firefox/chromium) with networking
# and screenshot it.  Same compositor package, either way.
#
# usage: sudo sh scripts/appliance/mk-dom0-base.sh
# env:   OUT     target root dir      (default ~/dom0root)
#        KOUT    kernel copied out    (default ~/dom0.vmlinuz -- what run-mode boots)
#        PKGREPO local scrotwmos repo (default <repo>/build/pkg)
#        MIRROR  Void musl mirror     (default repo-fastly.voidlinux.org/current/musl)
#        CACHE   local xbps cache     (default /var/cache/xbps-musl)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
# A blank _home would collapse OUT/KOUT to / and rm -rf a root path -- refuse.
[ -n "$_home" ] || { echo "mk-dom0-base: cannot resolve home for ${SUDO_USER:-$USER}" >&2; exit 1; }
ARCH=x86_64-musl
OUT=${OUT:-$_home/dom0root}
KOUT=${KOUT:-$_home/dom0.vmlinuz}
PKGREPO=${PKGREPO:-${BUILDDIR:-$REPO/build}/pkg}
MIRROR=${MIRROR:-https://repo-fastly.voidlinux.org/current/musl}
CACHE=${CACHE:-/var/cache/xbps-musl}

[ "$(id -u)" -eq 0 ] || { echo "mk-dom0-base: run as root" >&2; exit 1; }

# The compositor is the package -- refuse to build a root without it, and
# refuse a glibc-linked payload (the package builder guarantees static musl,
# but check here too: this root must contain no glibc at all).
# Exactly one package, or refuse: a lexical `ls | head -1` sorts 0.559 before
# 0.560 and would bake a STALE payload into the signed UKI while a newer one
# sits beside it.  mk-scrotwmos-pkg rm's older versions, so >1 here means that
# invariant broke -- fail rather than guess.
set -- "$PKGREPO"/scrotwmos-*.x86_64-musl.xbps
[ -e "$1" ] || { echo "mk-dom0-base: no scrotwmos package in $PKGREPO (sh scripts/appliance/mk-scrotwmos-pkg.sh)" >&2; exit 1; }
[ "$#" -eq 1 ] || { echo "mk-dom0-base: $# scrotwmos packages in $PKGREPO -- expected exactly one; rebuild with mk-scrotwmos-pkg (it rm's old versions)" >&2; exit 1; }
PKG=$1

echo "mk-dom0-base: fresh musl target root -> $OUT"
rm -rf "$OUT"; mkdir -p "$OUT" "$CACHE"

# Trust the Void repo keys (foreign-root install: an empty target has none).
install -d "$OUT/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$OUT/var/db/xbps/keys/" ||
    { echo "mk-dom0-base: no repo key copied from /var/db/xbps/keys: xbps would trust whatever key the mirror serves" >&2; exit 1; }

# Keep firmware out: useless under qemu/virtio and ~700M.
install -d "$OUT/etc/xbps.d"
cat > "$OUT/etc/xbps.d/00-appliance-lean.conf" <<'CONF'
ignorepkg=linux-firmware
ignorepkg=linux-firmware-network
ignorepkg=linux-firmware-amd
ignorepkg=linux-firmware-intel
ignorepkg=linux-firmware-nvidia
ignorepkg=linux-firmware-broadcom
ignorepkg=sof-firmware
ignorepkg=alsa-firmware
CONF

REPOS="--repository=$MIRROR --repository=$MIRROR/nonfree --repository=$PKGREPO"

# The scaffolding the dom0-init shell needs (all musl), plus the compositor
# package.  base-files gives the fs layout; bash+coreutils the init shell and
# cp -a/sleep 0.1; util-linux mount+switch_root; kmod modprobe/depmod; eudev
# coldplug; iproute2 the container's `ip`; linux the kernel + modules this
# demo boots.  xkeyboard-config is the xkb data the static xkbcommon falls
# back to (the demo does not precompile a keymap; the UKI does).
echo "mk-dom0-base: installing the musl scaffolding + the scrotwmos package"
XBPS_ARCH=$ARCH xbps-install -y -S $REPOS -c "$CACHE" -r "$OUT" \
    base-files musl bash coreutils util-linux kmod eudev iproute2 \
    xkeyboard-config linux scrotwmos

echo "mk-dom0-base: run the triggers a foreign-root install skips"
# ldconfig: musl uses no ld.so.cache, but base-files ships the trigger; run it
# harmlessly.  depmod: modprobe needs modules.dep to load virtio_net (=m).
XBPS_ARCH=$ARCH xbps-reconfigure -r "$OUT" -f musl 2>/dev/null || true
# Exactly one module tree, or refuse -- a lexical head -1 could depmod (and
# below, ship) the wrong release, the same stale-payload trap the package glob
# guards against.  `linux` installs exactly one kernel into a fresh root.
set -- "$OUT"/usr/lib/modules/*
[ -d "$1" ] || { echo "mk-dom0-base: no kernel modules installed" >&2; exit 1; }
[ "$#" -eq 1 ] || { echo "mk-dom0-base: $# module trees in $OUT/usr/lib/modules -- expected exactly one" >&2; exit 1; }
_krel=${1##*/}
chroot "$OUT" /usr/bin/depmod "$_krel" 2>/dev/null || depmod -b "$OUT" "$_krel" 2>/dev/null || true
# depmod is a hard boot prerequisite (modprobe virtio_net needs modules.dep);
# assert it was produced rather than trust the || true above.
[ -s "$OUT/usr/lib/modules/$_krel/modules.dep" ] || \
    { echo "mk-dom0-base: depmod produced no modules.dep for $_krel" >&2; exit 1; }

# /bin/sh -> the shell dom0-init runs under (base-files may not symlink it).
[ -e "$OUT/bin/sh" ] || ln -sf bash "$OUT/bin/sh"

# The demo compositor is NOT PID 1 (dom0-init is), so swm-wl's privsep drops
# to SUDO_UID=1000 -- the `marco` account.  base-files does not ship it; add
# it (uid/gid 1000) so getpwuid(3) resolves the user swm-wl runs as.
grep -q '^marco:' "$OUT/etc/passwd" 2>/dev/null || \
    printf 'marco:x:1000:1000:dom0:/home/user:/bin/sh\n' >> "$OUT/etc/passwd"
grep -q '^marco:' "$OUT/etc/group" 2>/dev/null || \
    printf 'marco:x:1000:\n' >> "$OUT/etc/group"

# The compositor must be the fully-static musl binary the package shipped --
# assert no glibc slipped into this root through any dependency.
WL="$OUT/usr/local/bin/swm-wl"
[ -x "$WL" ] || { echo "mk-dom0-base: scrotwmos package left no swm-wl at $WL" >&2; exit 1; }
_ni=$(readelf -l "$WL" 2>/dev/null | grep -c INTERP || true)
[ "$_ni" = 0 ] || { echo "mk-dom0-base: swm-wl is NOT static (INTERP=$_ni)" >&2; exit 1; }
if find "$OUT" -name 'ld-linux*.so*' -o -name 'libc.so.6' 2>/dev/null | grep -q .; then
	echo "mk-dom0-base: glibc found in the dom0 root -- musl only" >&2
	find "$OUT" -name 'ld-linux*.so*' -o -name 'libc.so.6' >&2
	exit 1
fi

# The kernel run-mode boots (-kernel): the image for the EXACT release we
# depmod'd, never a glob fallback that could copy a kernel != the module tree
# in this root.  Stamp the release beside it ($KOUT.krel) so the initramfs
# builders (mk-dom0-initramfs / mk-mode-initramfs) can assert the modules they
# pack match this kernel -- closing the kernel<->module skew at build time.
_kimg="$OUT/boot/vmlinuz-$_krel"
[ -f "$_kimg" ] || { echo "mk-dom0-base: no kernel image $_kimg for the installed module tree" >&2; exit 1; }
cp "$_kimg" "$KOUT"
printf '%s\n' "$_krel" > "$KOUT.krel"

[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER" "$OUT" "$KOUT" 2>/dev/null || true

echo "mk-dom0-base: done"
echo "  root   -> $OUT       ($(du -sh "$OUT" | cut -f1), musl, swm-wl from $(basename "$PKG"))"
echo "  kernel -> $KOUT      ($_krel)"
