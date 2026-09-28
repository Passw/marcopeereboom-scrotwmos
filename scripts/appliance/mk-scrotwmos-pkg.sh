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
# For a VM session it also carries the fully-static musl swm-vmm and the
# signed guest-std kernel from `make kernel`, in the tree the launcher
# verifies it in (usr/local/{scripts,kernel/keys,build/kernel}).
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
#        MIRROR     Void mirror base, the musl repo under it
#                   (default https://repo-fastly.voidlinux.org/current)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
MUSLBUILD=${MUSLBUILD:-$_home/musl-dev/muslbuild}
OUTREPO=${OUTREPO:-${BUILDDIR:-$REPO/build}/pkg}	# match mkkernel's $BUILD/pkg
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
# The VMM a VM session runs on (the decoy world's), built beside swm-wl by
# mk-musl-swmwl.sh, and held to the same: fully static.
VMM=$MUSLBUILD/vmm/swm-vmm
[ -x "$VMM" ] || { echo "mk-scrotwmos-pkg: no musl swm-vmm at $VMM (sudo sh scripts/appliance/mk-musl-swmwl.sh)" >&2; exit 1; }
_ni=$(readelf -l "$VMM" 2>/dev/null | grep -c INTERP || true)
_nn=$(readelf -d "$VMM" 2>/dev/null | grep -c NEEDED || true)
[ "$_ni" = 0 ] && [ "$_nn" = 0 ] || { echo "mk-scrotwmos-pkg: swm-vmm is NOT fully static (INTERP=$_ni DT_NEEDED=$_nn)" >&2; exit 1; }
# And the kernels a VM boots: the signed guest-std blob a session boots
# and the net VM's (netvm, the trunk the monitor starts), both from
# `make kernel`, with their signed index and the tree key.  A VM rooted on an
# image takes no session_kernel (privsep.c refuses one): the launcher finds
# the signed blob itself, walking up from its own binary to the first
# directory holding scripts/kernel-verify.sh (session_launcher_tree_root),
# and verifies it there in process -- signify over the index with
# kernel/keys/kernel.pub, the blob against the index's digest (kernel_blob.c)
# -- before it boots it.  So the package lays that tree out under
# /usr/local, above /usr/local/bin/swm-wl.  kernel-verify.sh is the marker
# the walk looks for; the dom0 has no shell to run it.
KBUILD=${BUILDDIR:-$REPO/build}/kernel
GUEST=$(awk '$1 == "guest-std" { print $4; exit }' "$KBUILD/index" 2>/dev/null ||
    :)
[ -n "$GUEST" ] && [ -f "$KBUILD/$GUEST" ] ||
    { echo "mk-scrotwmos-pkg: no guest-std blob in $KBUILD (make kernel)" >&2; exit 1; }
NETVM=$(awk '$1 == "netvm" { print $4; exit }' "$KBUILD/index" 2>/dev/null)
[ -n "$NETVM" ] && [ -f "$KBUILD/$NETVM" ] ||
    { echo "mk-scrotwmos-pkg: no netvm blob in $KBUILD (make kernel)" >&2; exit 1; }

# Monotonic version from the commit count, so a newer build always wins an
# xbps version compare (that is what makes `xbps-install -u` an update).  Fail
# hard if git cannot answer (dubious-ownership under sudo, shallow clone, not a
# repo): swallowing it would ship scrotwmos-0.0, which sorts LOWEST and can
# never be updated over -- silently.
_count=$(cd "$REPO" && git rev-list --count HEAD) ||
    { echo "mk-scrotwmos-pkg: git rev-list failed -- cannot version the package" >&2; exit 1; }
[ -n "$_count" ] || { echo "mk-scrotwmos-pkg: empty commit count" >&2; exit 1; }
PKGVER="scrotwmos-0.${_count}_1"

# Stage the package root.
DEST=$(mktemp -d /var/tmp/scrotwmos-pkg.XXXXXX)
CACHE=$(mktemp -d /var/tmp/scrotwmos-cache.XXXXXX)
trap 'rm -rf "$DEST" "$CACHE"' EXIT INT TERM HUP
install -D -m 0755 "$WL" "$DEST/usr/local/bin/swm-wl"
# Strip: the dom0 binary is the TCB and the bulk of the image; it ships with
# no debug info (the unstripped build stays in the musl root for debugging).
strip --strip-all "$DEST/usr/local/bin/swm-wl"
install -D -m 0755 "$VMM" "$DEST/usr/local/bin/swm-vmm"
strip --strip-all "$DEST/usr/local/bin/swm-vmm"
# The signed-blob tree the launcher resolves (above).  Nothing in it is
# writable by group or other, as the walk demands of its marker.  The
# packed tree is then verified as the launcher will verify it: its own
# key, its own index and signature, its own copy of the blob.
_kt=$DEST/usr/local
install -D -m 0644 "$REPO/scripts/kernel-verify.sh" "$_kt/scripts/kernel-verify.sh"
install -D -m 0644 "$REPO/kernel/keys/kernel.pub" "$_kt/kernel/keys/kernel.pub"
for _f in index index.sig "$GUEST" "$NETVM"; do
	install -D -m 0644 "$KBUILD/$_f" "$_kt/build/kernel/$_f"
done
for _fl in guest-std netvm; do
	sh "$_kt/scripts/kernel-verify.sh" "$_fl" "$_kt/build/kernel" \
	    >/dev/null || { echo "mk-scrotwmos-pkg: the packed $_fl tree" \
	    "does not verify" >&2; exit 1; }
done

# No xkb tree in the package: the dom0 UKI ships ONLY the layout chosen at
# install, compiled once into /etc/scrotwmos/keymap.xkb (mkkernel -f host runs
# mkkeymap), which swm-wl loads directly -- no /usr/share/X11/xkb at runtime.
# So the package carries just the bar font, extracted straight from the
# terminus-font .xbps (zstd+tar), no dependency on it.  (End goal: embed the
# font in swm-wl too and the package is only the binary.)
MIRROR=${MIRROR:-https://repo-fastly.voidlinux.org/current}
MMIRROR=$MIRROR/musl
# Download-only into a PRIVATE fake-root, so xbps writes its repo metadata
# under $CACHE (not root-owned /var/db/xbps) and uses only the musl repos we
# name (not the host's glibc default repos).
install -d "$CACHE/var/db/xbps/keys"
cp /var/db/xbps/keys/*.plist "$CACHE/var/db/xbps/keys/" ||
    { echo "mk-scrotwmos-pkg: no repo key copied from /var/db/xbps/keys: xbps would trust whatever key the mirror serves" >&2; exit 1; }
XBPS_ARCH=$ARCH xbps-install -y -S -r "$CACHE" -c "$CACHE/pkgs" -D \
    -R "$MMIRROR" -R "$MMIRROR/nonfree" terminus-font >/dev/null ||
    { echo "mk-scrotwmos-pkg: could not fetch terminus-font" >&2; exit 1; }
_ter=$(ls "$CACHE"/pkgs/terminus-font-*.xbps 2>/dev/null | head -1)
[ -n "$_ter" ] || { echo "mk-scrotwmos-pkg: terminus-font .xbps not in cache" >&2; exit 1; }
# All Terminus .otb (~720K, every size, normal+bold) so bar_font in dom0.conf
# can pick any pixelsize without a rebuild.  freetype reads the .otb directly;
# the pcf/psf variants (X11/misc, kbd/consolefonts) are not extracted.
zstd -dcq "$_ter" | tar -C "$DEST" -xf - ./usr/share/fonts/terminus ||
    { echo "mk-scrotwmos-pkg: no terminus fonts in terminus-font" >&2; exit 1; }
[ -e "$DEST/usr/share/fonts/terminus/ter-u16n.otb" ] ||
    { echo "mk-scrotwmos-pkg: terminus .otb missing after extract" >&2; exit 1; }

# The default dom0 config: no world, so the compositor comes up, renders the
# bar and spawns nothing (session_default = host, which the dom0 refuses: it
# runs no program of its own).  A config file, so xbps preserves an operator's
# edits on update.
# libinput device quirks: swm-wl links libinput, which loads per-device quirks
# from LIBINPUT_QUIRKS_DIR (the dom0 PID-1 bringup sets it to /usr/share/libinput).
# The static build's compiled default is the build tree (absent on the appliance
# -> "failed to find data files"), so ship the quirks from the musl prefix or
# real hardware input is mishandled.
_liq="$MUSLBUILD/dom0/prefix/share/libinput"
[ -d "$_liq" ] || { echo "mk-scrotwmos-pkg: no libinput quirks at $_liq" >&2; exit 1; }
install -d -m 0755 "$DEST/usr/share/libinput"
cp "$_liq"/*.quirks "$DEST/usr/share/libinput/" ||
    { echo "mk-scrotwmos-pkg: no libinput quirks copied" >&2; exit 1; }

install -d -m 0755 "$DEST/etc/scrotwmos"
cat > "$DEST/etc/scrotwmos/dom0.conf" <<'CONF'
# scrotwmos dom0 -- shipped by the scrotwmos package.  No world: the
# compositor comes up and renders the bar.  host is the placeholder startup
# needs; as PID 1 the dom0 refuses every spawn routed to it.  An installed
# slot's config names its world (container or vm) instead.
modkey			= Mod4
session_default		= host
bar_font		= Terminus:pixelsize=16
# allow_hotplug = 0 (default): the appliance honors only input present at
# power-on; a device inserted while running is refused (the BadUSB vector).
# Set to 1 to accept runtime hotplug (needs a uevent path; off by design).
# allow_hotplug		= 0
CONF

# Two programs and nothing else (dom0-payload.sh), on the tree as it will
# be packed.
. "$REPO/scripts/appliance/dom0-payload.sh"
if ! _why=$(dom0_payload_why "$DEST" package); then
	echo "mk-scrotwmos-pkg: refused: $_why" >&2
	exit 1
fi

install -d "$OUTREPO"
( cd "$DEST" && xbps-create -A "$ARCH" -n "$PKGVER" \
    -m "Marco Peereboom <marco@peereboom.us>" \
    -s "scrotwmos dom0 (fully-static swm-wl and swm-vmm, self-contained)" \
    -F "/etc/scrotwmos/dom0.conf" \
    . )
# One scrotwmos in the repo: drop older versions so consumers (mkkernel's
# glob, xbps-install) never pick a stale one, then reindex.
rm -f "$OUTREPO"/scrotwmos-*.xbps
mv "$DEST/${PKGVER}.${ARCH}.xbps" "$OUTREPO/"
XBPS_ARCH=$ARCH xbps-rindex -c "$OUTREPO"
XBPS_ARCH=$ARCH xbps-rindex -a "$OUTREPO/${PKGVER}.${ARCH}.xbps"
echo "mk-scrotwmos-pkg: built $OUTREPO/${PKGVER}.${ARCH}.xbps"
