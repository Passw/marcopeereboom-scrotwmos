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
# it + the default dom0 config, with the two DATA packages it reads at runtime
# as dependencies (xkeyboard-config for the xkb keymaps, terminus-font for the
# bar font).  xbps then resolves them for every path that installs the dom0:
#   - the UKI initramfs-as-OS  (mkkernel -f host: xbps-install into a root)
#   - the disk install         (plan.c / bits.sh: xbps-install)
#   - updates                  (xbps-install -u scrotwmos)
#
# XXX bake the xkb keymap and
# the font into swm-wl as .h so the package needs NO data dependencies and the
# UKI is just the one binary.  For now the data rides in as those two deps.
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
trap 'rm -rf "$DEST"' EXIT INT TERM HUP
install -D -m 0755 "$WL" "$DEST/usr/local/bin/swm-wl"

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
    -s "scrotwmos dom0 compositor (fully-static swm-wl)" \
    -D "xkeyboard-config terminus-font" \
    -F "/etc/scrotwmos/dom0.conf" \
    . )
mv "$DEST/${PKGVER}.${ARCH}.xbps" "$OUTREPO/"
XBPS_ARCH=$ARCH xbps-rindex -a "$OUTREPO/${PKGVER}.${ARCH}.xbps"
echo "mk-scrotwmos-pkg: built $OUTREPO/${PKGVER}.${ARCH}.xbps"
