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
# mk-byol-tree.sh -- byol's scrotwmos tree, the one list: what swmtool
# fill byol copies under /usr/lib/scrotwmos, laid out as the launcher
# walks it (session_launcher_tree_root: up from its binary to the
# directory holding scripts/kernel-verify.sh).  The glibc compositor and
# scrotwmctl, the static agent, the static swmtool, swm-vmm, and the
# signed guest blob with its index and the tree key, and the guest's
# native-context Mesa and its manifest (each by its index line).  With GFX,
# the static vmm-gfx, so a VM session draws on the GPU: the monitor finds
# it at build/vmm-gfx/vmm-gfx.  make release makes the release's, with
# vmm-gfx; the install suites make their own, without it.
#
# usage: sh scripts/appliance/mk-byol-tree.sh <dir>
#   env: BUILDDIR  the build tree (default build/ in the checkout)
#        GFX       the static vmm-gfx (make musl-dom0); unset, none

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"

die() { echo "mk-byol-tree: $*" >&2; exit 1; }
[ $# -eq 1 ] || die "usage: mk-byol-tree.sh <dir>"
OUT=$1

_guest=$(awk '$1 == "guest-std" { print $4; exit }' "$BUILD/kernel/index" \
    2>/dev/null) || :
[ -n "$_guest" ] || die "no guest-std in $BUILD/kernel/index (make kernel)"
_nctx=$(awk '$1 == "nctx-mesa" { print $4; exit }' "$BUILD/kernel/index")
_nman=$(awk '$1 == "nctx-mesa-manifest" { print $4; exit }' \
    "$BUILD/kernel/index")
[ -n "$_nctx" ] && [ -n "$_nman" ] ||
    die "no nctx-mesa in $BUILD/kernel/index (make nctx-mesa)"
for _f in bin/swm-wl/swm-wl bin/scrotwmctl/scrotwmctl agent/scrotwmd \
    static/swmtool vmm/swm-vmm swmstub/byolstub.efi kernel/index \
    kernel/index.sig "kernel/$_guest" \
    "kernel/$_guest.sig" "kernel/$_nctx" "kernel/$_nman"; do
	[ -s "$BUILD/$_f" ] || die "no $BUILD/$_f (make && make vmm &&" \
	    "make stub && make kernel && make swmtool-static)"
done
[ -z "${GFX:-}" ] || [ -s "$GFX" ] || die "no $GFX (make musl-dom0)"

rm -rf "$OUT"
mkdir -p "$OUT"
install -D -m 0755 "$BUILD/bin/swm-wl/swm-wl" "$OUT/build/bin/swm-wl/swm-wl"
install -D -m 0755 "$BUILD/bin/scrotwmctl/scrotwmctl" \
    "$OUT/build/bin/scrotwmctl/scrotwmctl"
install -D -m 0755 "$BUILD/agent/scrotwmd" "$OUT/build/bin/scrotwmd/scrotwmd"
install -D -m 0755 "$BUILD/static/swmtool" "$OUT/build/static/swmtool"
install -D -m 0755 "$BUILD/vmm/swm-vmm" "$OUT/build/vmm/swm-vmm"
# byol's boot stub: the kernel hook lays it at the ESP's removable path.
install -D -m 0644 "$BUILD/swmstub/byolstub.efi" \
    "$OUT/build/swmstub/byolstub.efi"
[ -z "${GFX:-}" ] ||
    install -D -m 0755 "$GFX" "$OUT/build/vmm-gfx/vmm-gfx"
for _f in index index.sig "$_guest" "$_guest.sig" "$_nctx" "$_nman"; do
	install -D -m 0644 "$BUILD/kernel/$_f" "$OUT/build/kernel/$_f"
done
install -D -m 0644 "$REPO/kernel/keys/kernel.pub" "$OUT/kernel/keys/kernel.pub"
install -D -m 0755 "$REPO/scripts/kernel-verify.sh" \
    "$OUT/scripts/kernel-verify.sh"
# swmtool vm create's sizes, /usr/lib/scrotwmos/vm/recipes/sizes.
for _f in "$REPO"/vm/recipes/sizes/*.yaml; do
	install -D -m 0644 "$_f" "$OUT/vm/recipes/sizes/${_f##*/}"
done
# The tree's version and date, the dom0's (scripts/version.sh): swmtool
# update refuses an older tree than the box's.
install -m 0644 "$BUILD/dom0-version" "$OUT/VERSION"
