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
# mk-dom0-base.sh -- lay the *thin* dom0 base ("void-base-scrotwm").
#
# This is the appliance's OS layer (doc/appliance-os.md Layer 1) built the
# lean way: the STATIC swm-wl compositor (bin/swm-wl, MKAGENT_FLAVOR=dom0 +
# `make static`) plus only the runtime closure it actually needs.  It does
# NOT install the wlroots0.20 package, which is what dragged mesa, vulkan,
# lua54 and fontconfig into the 625M base -- the static compositor renders
# with pixman + DRM dumb buffers and reads Terminus through a static
# freetype, so none of that is present here.
#
# Top-level requests (xbps resolves the closure):
#   base-files          fs layout (/lib /bin /sbin symlinks, /etc skeleton)
#   glibc               libc/ld/libm (the compositor is glibc-linked today)
#   eudev               udevd/udevadm + libudev.so.1 (coldplug, input tags)
#   libffi bzip2        libffi.so.7 / libbz2.so.1 (swm-wl DT_NEEDED)
#   xkeyboard-config    the xkb keymap data (xkbcommon is static in swm-wl)
#   terminus-font       the one bitmap font the bar reads directly
#   linux               kernel + modules
# Staged on top: the static swm-wl and our no-wacom libinput.so.10.
#
# usage: sudo sh mk-dom0-base.sh
# env:   OUT       target root dir     (default ~/dom0base)
#        BUILD     scrotwmos build dir (default <repo>/build)
#        MIRROR    xbps repo           (default repo-default.voidlinux.org/current)
#        CACHE     local xbps cache    (default /var/cache/xbps)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
# ARCH selects the libc: x86_64 = glibc, x86_64-musl = musl.  The libc package,
# the mirror path and the swm-wl/libinput staged all follow from it.
ARCH=${ARCH:-x86_64}
case "$ARCH" in
x86_64)		LIBC_PKG=glibc; _mdir=""; _obj=$REPO/build ;;
x86_64-musl)	LIBC_PKG=musl;  _mdir="/musl"; _obj=$_home/musl-dev/muslbuild ;;
*)		echo "mk-dom0-base: unknown ARCH $ARCH" >&2; exit 1 ;;
esac
OUT=${OUT:-$_home/dom0base-$ARCH}
BUILD=${BUILD:-$_obj}
MIRROR=${MIRROR:-https://repo-default.voidlinux.org/current$_mdir}
CACHE=${CACHE:-/var/cache/xbps}

[ "$(id -u)" -eq 0 ] || { echo "mk-dom0-base: run as root" >&2; exit 1; }
SWMWL=${SWMWL:-$BUILD/bin/swm-wl/dom0/swm-wl}
LIBINPUT=${LIBINPUT:-$(ls "$BUILD"/dom0/prefix/lib/libinput.so.10.* 2>/dev/null | head -1)}
[ -x "$SWMWL" ]   || { echo "mk-dom0-base: no static swm-wl at $SWMWL -- build it: MKAGENT_FLAVOR=dom0 sh scripts/mkagent.sh && make -C bin/swm-wl static" >&2; exit 1; }
[ -n "$LIBINPUT" ] || { echo "mk-dom0-base: no dom0 libinput under $BUILD/dom0/prefix/lib" >&2; exit 1; }

echo "mk-dom0-base: fresh target root -> $OUT"
rm -rf "$OUT"; mkdir -p "$OUT"

# Trust the Void repo keys (foreign-root install: an empty target has none).
install -d "$OUT/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$OUT/var/db/xbps/keys/" 2>/dev/null || true

# Keep the fat out even if a dependency would pull it: firmware is useless
# under qemu/virtio and is ~700M.  (A real-hardware image adds its GPU's.)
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

xbps-rindex -a "$CACHE"/*.xbps >/dev/null 2>&1 || true
REPOS="--repository=$MIRROR --repository=$MIRROR/nonfree --repository=$CACHE"

echo "mk-dom0-base: installing the thin dom0 closure (no wlroots/mesa/vulkan/lua/fontconfig)"
XBPS_ARCH=$ARCH xbps-install -y -S $REPOS -c "$CACHE" -r "$OUT" \
    base-files $LIBC_PKG eudev libffi bzip2 \
    xkeyboard-config terminus-font \
    linux

echo "mk-dom0-base: run the triggers a foreign-root install skips"
# ldconfig: without /etc/ld.so.cache every lib "cannot open shared object".
XBPS_ARCH=$ARCH xbps-reconfigure -r "$OUT" -f $LIBC_PKG 2>/dev/null || true
chroot "$OUT" /usr/bin/ldconfig 2>/dev/null || ldconfig -r "$OUT" 2>/dev/null || true
# depmod: modprobe needs modules.dep to load virtio_gpu (=m).
_krel=$(ls "$OUT/usr/lib/modules" 2>/dev/null | head -1)
[ -n "$_krel" ] && { chroot "$OUT" /usr/bin/depmod "$_krel" 2>/dev/null || depmod -b "$OUT" "$_krel" 2>/dev/null || true; }

echo "mk-dom0-base: stage the static compositor + our no-wacom libinput"
install -d "$OUT/usr/local/bin"
install -m 0755 "$SWMWL" "$OUT/usr/local/bin/swm-wl"
# our libinput.so.10 (no wacom/glib); swm-wl's DT_NEEDED is libinput.so.10
_lib=$(basename "$LIBINPUT")
install -m 0755 "$LIBINPUT" "$OUT/usr/lib/$_lib"
ln -sf "$_lib" "$OUT/usr/lib/libinput.so.10"
chroot "$OUT" /usr/bin/ldconfig 2>/dev/null || ldconfig -r "$OUT" 2>/dev/null || true

[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER" "$OUT" 2>/dev/null || true

echo "mk-dom0-base: done -> $OUT"
echo "=== size ==="
du -sh "$OUT"
echo "=== package count ==="
XBPS_ARCH=$ARCH xbps-query -r "$OUT" -l 2>/dev/null | wc -l
echo "=== biggest pieces ==="
du -sh "$OUT"/usr/lib/modules "$OUT"/usr/lib "$OUT"/usr/bin 2>/dev/null | sort -rh | head
