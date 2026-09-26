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
# mk-musl-root.sh -- stand up the musl build root from a clean checkout.
#
# dom0 is musl.  Building it needs a Void musl chroot with a toolchain and
# the static wlroots/libinput prefix mkagent produces.  That root was a
# hand-built, one-machine thing; this scripts its creation end to end so a
# fresh box (or CI) can build the musl dom0 too:
#
#   sudo sh scripts/appliance/mk-musl-root.sh    # this: root + mkagent prefix
#   sudo sh scripts/appliance/mk-musl-swmwl.sh   # the static musl swm-wl
#   sudo sh scripts/appliance/mk-installer.sh    # bundles + stages musl
#   sudo sh scripts/appliance/verify-dom0.sh     # the gate
#
# Idempotent-ish: re-running xbps-install is a no-op on an up-to-date root;
# mkagent rebuilds its prefix only when a pin or option changed.  Pass
# FRESH=1 to wipe and rebuild the root from scratch.
#
# usage: sudo sh scripts/appliance/mk-musl-root.sh
#   env: MUSLROOT  the musl chroot   (default ~/musl-dev)
#        MIRROR    Void mirror base  (default repo-fastly.voidlinux.org/current)
#        FRESH     1 = rm -rf the root first
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
MUSLROOT=${MUSLROOT:-$_home/musl-dev}
MIRROR=${MIRROR:-https://repo-fastly.voidlinux.org/current}
MMIRROR=$MIRROR/musl
BD=/muslbuild				# BUILDDIR inside the chroot (= $MUSLROOT/muslbuild)

# The toolchain + build deps the mkagent musl stack needs (the exact set the
# proven root carries).  wlroots/pixman/freetype/xkbcommon/wayland/libinput
# are built from source by mkagent into the prefix, so only their BUILD deps
# and the compiler toolchain live in the root.  base-files lays the /bin,
# /lib and /sbin links into /usr: without it a fresh root has no /bin/sh
# to chroot into.
# No eudev/eudev-libudev-devel: libudev is libudev-zero, built static into the
# prefix by mkagent.  Dropping the host libudev.pc means libinput/wlroots FAIL
# LOUD if libudev-zero ever fails to install, instead of silently linking the
# dynamic libudev and defeating the static TCB.
PKGS="base-files base-devel bash bison coreutils curl dash \
expat-devel findutils grep gzip hwids libffi-devel meson ninja pkgconf \
python3 sed tar wayland-protocols which xz"

[ "$(id -u)" -eq 0 ] || { echo "mk-musl-root: run as root (chroot + bind mounts)" >&2; exit 1; }

[ "${FRESH:-0}" = 1 ] && { echo "mk-musl-root: FRESH -- wiping $MUSLROOT"; rm -rf "$MUSLROOT"; }

echo "mk-musl-root: musl toolchain root -> $MUSLROOT"
install -d "$MUSLROOT/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$MUSLROOT/var/db/xbps/keys/" ||
    { echo "mk-musl-root: no repo key copied from /var/db/xbps/keys: xbps would trust whatever key the mirror serves" >&2; exit 1; }
# shellcheck disable=SC2086
XBPS_ARCH=x86_64-musl xbps-install -y -S -r "$MUSLROOT" \
    -R "$MMIRROR" -R "$MMIRROR/nonfree" $PKGS
# Foreign-root triggers (skipped by -r) the toolchain needs to run.
XBPS_ARCH=x86_64-musl xbps-reconfigure -r "$MUSLROOT" -f base-files 2>/dev/null || true
chroot "$MUSLROOT" /usr/bin/ldconfig 2>/dev/null || true
[ -x "$MUSLROOT/usr/bin/gcc" ] || { echo "mk-musl-root: gcc missing after install" >&2; exit 1; }
# mkagent fetches its sources from inside the root: the host's resolver,
# or no name resolves there (a fresh root has no /etc/resolv.conf).
install -m 0644 /etc/resolv.conf "$MUSLROOT/etc/resolv.conf"

# Build the static wlroots/libinput prefix with mkagent, INSIDE the musl root
# so it links musl.  Bind the source + kernel fs; trap FIRST so a mid-loop
# mount failure still unwinds (never leak a bind of the live tree).
mounted=""
cleanup() { for m in $mounted; do umount "$m" 2>/dev/null || umount -l "$m" 2>/dev/null || true; done; }
trap cleanup EXIT INT TERM
for pair in "$REPO:/scrotwmos" "/dev:/dev" "/proc:/proc" "/sys:/sys"; do
	src=${pair%:*}; dst="$MUSLROOT${pair#*:}"
	mkdir -p "$dst"
	mountpoint -q "$dst" && { echo "mk-musl-root: $dst already mounted -- clear a stale bind first" >&2; exit 1; }
	mount --bind "$src" "$dst"
	mounted="$dst $mounted"
done

echo "mk-musl-root: building the static musl prefix (mkagent, dom0 flavor)"
chroot "$MUSLROOT" /bin/sh -eu -c '
	cd /scrotwmos
	unset LD_PRELOAD
	MKAGENT_FLAVOR=dom0 BUILDDIR='"$BD"' sh scripts/mkagent.sh
'
[ -x "$MUSLROOT$BD/dom0/prefix/bin/wayland-scanner" ] || \
    { echo "mk-musl-root: mkagent prefix did not build" >&2; exit 1; }
echo "mk-musl-root: done -- musl root + prefix at $MUSLROOT$BD.  Next: mk-musl-swmwl.sh"
