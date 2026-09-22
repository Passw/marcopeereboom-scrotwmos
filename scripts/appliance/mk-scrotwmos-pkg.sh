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
# mk-scrotwmos-pkg.sh -- build the `scrotwmos` xbps package: the dom0
# compositor payload, so every consumer pulls ONE pinned package.
#
# The dom0 is the fully-static musl swm-wl (no .so, no loader).  This packages
# it + the default dom0 config + the DATA it reads at runtime (xkb keymaps and
# one bar font), extracted straight into the package -- NO dependencies.
# Depending on xkeyboard-config/terminus-font would drag fontconfig, the whole
# X11/xcb library zoo, xkbcomp and a loader (~38M), none of which the static
# compositor uses; bundling only the data keeps the package (and the UKI it
# feeds) lean.  One self-contained package drives every path:
#   - the UKI initramfs-as-OS  (mkkernel -f host: extract the package)
#   - the disk install         (plan.c / bits.sh: xbps-install)
#   - updates                  (xbps-install -u scrotwmos)
#
# XXX bake the xkb keymap and
# the font into swm-wl as .h so the package is just the one binary.
#
# usage: sh scripts/appliance/mk-scrotwmos-pkg.sh
#   env: MUSLBUILD  the musl build dir (default ~/musl-dev/muslbuild)
#        OUTREPO    the local xbps repo to drop the package in
#                   (default: build/pkg under the checkout)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
MUSLBUILD=${MUSLBUILD:-$_home/musl-dev/muslbuild}
OUTREPO=${OUTREPO:-$REPO/build/pkg}
ARCH=x86_64-musl

command -v xbps-create >/dev/null 2>&1 || { echo "mk-scrotwmos-pkg: no xbps-create" >&2; exit 1; }
command -v xbps-rindex >/dev/null 2>&1 || { echo "mk-scrotwmos-pkg: no xbps-rindex" >&2; exit 1; }

WL=$MUSLBUILD/bin/swm-wl/dom0/swm-wl
[ -x "$WL" ] || { echo "mk-scrotwmos-pkg: no musl swm-wl at $WL (sudo sh scripts/appliance/mk-musl-swmwl.sh)" >&2; exit 1; }
# The payload must be the fully-static binary -- no loader, no .so -- or the
# UKI cannot run it.  Refuse anything dynamic here, at packaging time.
_ni=$(readelf -l "$WL" 2>/dev/null | grep -c INTERP || true)
_nn=$(readelf -d "$WL" 2>/dev/null | grep -c NEEDED || true)
[ "$_ni" = 0 ] && [ "$_nn" = 0 ] || { echo "mk-scrotwmos-pkg: swm-wl is NOT fully static (INTERP=$_ni DT_NEEDED=$_nn)" >&2; exit 1; }

# Monotonic version from the commit count, so a newer build always wins an
# xbps version compare (that is what makes `xbps-install -u` an update).
VER=0.$(cd "$REPO" && git rev-list --count HEAD 2>/dev/null || echo 0)
PKGVER="scrotwmos-${VER}_1"

# Stage the package root.
DEST=$(mktemp -d /var/tmp/scrotwmos-pkg.XXXXXX)
CACHE=$(mktemp -d /var/tmp/scrotwmos-cache.XXXXXX)
trap 'rm -rf "$DEST" "$CACHE"' EXIT INT TERM HUP
install -D -m 0755 "$WL" "$DEST/usr/local/bin/swm-wl"
# Strip: the dom0 binary is the TCB and the bulk of the image; it ships with
# no debug info (the unstripped build stays in the musl root for debugging).
strip --strip-all "$DEST/usr/local/bin/swm-wl"

# Bundle the DATA swm-wl reads at runtime straight into our package, instead
# of depending on xkeyboard-config + terminus-font -- those drag fontconfig,
# the whole X11/xcb library zoo, xkbcomp and a loader, none of which the
# fully-static compositor uses.  Download their .xbps (zstd+tar) and extract
# only the files we need; no rundeps, so the package is self-contained and the
# same shape drives updates.  (End goal: bake these into swm-wl as .h and drop
# even this data.)
MIRROR=${MIRROR:-https://repo-default.voidlinux.org/current}
MMIRROR=$MIRROR/musl
# Download-only into a PRIVATE fake-root, so xbps writes its repo metadata
# under $CACHE (not root-owned /var/db/xbps) and uses only the musl repos we
# name (not the host's glibc default repos).
install -d "$CACHE/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$CACHE/var/db/xbps/keys/" 2>/dev/null || true
XBPS_ARCH=$ARCH xbps-install -y -S -r "$CACHE" -c "$CACHE/pkgs" -D \
    -R "$MMIRROR" -R "$MMIRROR/nonfree" xkeyboard-config terminus-font >/dev/null ||
    { echo "mk-scrotwmos-pkg: could not fetch xkeyboard-config/terminus-font" >&2; exit 1; }
_xkb=$(ls "$CACHE"/pkgs/xkeyboard-config-*.xbps 2>/dev/null | head -1)
_ter=$(ls "$CACHE"/pkgs/terminus-font-*.xbps 2>/dev/null | head -1)
[ -n "$_xkb" ] && [ -n "$_ter" ] || { echo "mk-scrotwmos-pkg: data .xbps not in cache" >&2; exit 1; }
# xkb keymap data (libxkbcommon compiles from it at runtime).  The data lives
# at /usr/share/xkeyboard-config-N with /usr/share/X11/xkb a symlink to it, so
# take the whole ./usr/share (both, version-agnostic) and prune docs.
zstd -dcq "$_xkb" | tar -C "$DEST" -xf - ./usr/share ||
    { echo "mk-scrotwmos-pkg: no xkb data in xkeyboard-config" >&2; exit 1; }
# Keep only the keymap data.  Drop xkeyboard-config's UI translations
# (usr/share/locale, ~7M of .mo for every language) and the rules *.xml/*.lst
# layout DESCRIPTIONS (for GUI pickers) -- libxkbcommon compiles from the
# rules/<name> files + symbols/keycodes/types/compat, none of that.
rm -rf "$DEST/usr/share/licenses" "$DEST/usr/share/man" "$DEST/usr/share/doc" \
    "$DEST/usr/share/locale" "$DEST/usr/share/pkgconfig"
rm -f "$DEST"/usr/share/xkeyboard-config-*/rules/*.xml \
    "$DEST"/usr/share/xkeyboard-config-*/rules/*.lst
[ -e "$DEST/usr/share/X11/xkb/symbols/us" ] ||
    { echo "mk-scrotwmos-pkg: xkb data did not resolve (symlink target missing)" >&2; exit 1; }
# One bar font: Terminus 16 (dom0.conf bar_font).
zstd -dcq "$_ter" | tar -C "$DEST" -xf - ./usr/share/fonts/terminus/ter-u16n.otb ||
    { echo "mk-scrotwmos-pkg: no ter-u16n.otb in terminus-font" >&2; exit 1; }

# The default dom0 config (session = host: the compositor comes up and renders
# the bar).  A config file, so xbps preserves an operator's edits on update.
install -d -m 0755 "$DEST/etc/scrotwmos"
cat > "$DEST/etc/scrotwmos/dom0.conf" <<'CONF'
# scrotwmos dom0 -- shipped by the scrotwmos package (session = host).
# A bare host workspace: the compositor comes up and renders the bar.
# Regenerate with session=container to name container/vm sessions.
modkey			= Mod1
session_default		= host
bar_font		= Terminus:pixelsize=16
CONF

install -d "$OUTREPO"
( cd "$DEST" && xbps-create -A "$ARCH" -n "$PKGVER" \
    -m "Marco Peereboom <marco@peereboom.us>" \
    -s "scrotwmos dom0 compositor (fully-static swm-wl, self-contained)" \
    -F "/etc/scrotwmos/dom0.conf" \
    . )
# One scrotwmos in the repo: drop older versions so consumers (mkkernel's
# glob, xbps-install) never pick a stale one, then reindex.
rm -f "$OUTREPO"/scrotwmos-*.xbps
mv "$DEST/${PKGVER}.${ARCH}.xbps" "$OUTREPO/"
XBPS_ARCH=$ARCH xbps-rindex -c "$OUTREPO"
XBPS_ARCH=$ARCH xbps-rindex -a "$OUTREPO/${PKGVER}.${ARCH}.xbps"
echo "mk-scrotwmos-pkg: built $OUTREPO/${PKGVER}.${ARCH}.xbps"
