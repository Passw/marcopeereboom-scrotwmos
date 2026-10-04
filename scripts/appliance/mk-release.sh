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
# mk-release.sh -- the release directory the installer lays an appliance
# down from (installer/appliance.h): the stub, the one dom0 image signed,
# the keymap that image carries, the session agent, and byol's tree.
#
#   swmstub.efi   the stub, built with the release key
#   dom0.signed   [sig || header || the host kernel with the dom0 OS] (mkkeys
#                 -r; the header's version is release/VERSION, its date
#                 the commit's)
#   keymap        the layout baked into that image (SWM_KEYMAP_LAYOUT)
#   scrotwmd      the static session agent
#   byol/         byol's scrotwmos tree, as swmtool fill byol copies it
#                 (mk-byol-tree.sh)
#
# The key is the TEST key (RELEASE_KEY=test): a real release names its own,
# signed offline, when the signer is wired.  Run as the user (the kernel's
# signify keys are the user's).  The dom0 image needs the scrotwmos package
# current (mkkernel says how to rebuild it when it is not).
#
# usage: sh scripts/appliance/mk-release.sh
#   env: OUT                 the release directory (default build/release)
#        SWM_KEYMAP_LAYOUT   the keyboard layout (default us)

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
OUT="${OUT:-$BUILD/release}"
LAYOUT="${SWM_KEYMAP_LAYOUT:-us}"
export SWM_KEYMAP_LAYOUT="$LAYOUT"

die() { echo "mk-release: $*" >&2; exit 1; }
[ "$(id -u)" -ne 0 ] || die "run as the user (the kernel's signify keys)"
case $LAYOUT in
'' | *[!a-z0-9_-]*)	die "SWM_KEYMAP_LAYOUT '$LAYOUT' is not a layout" ;;
esac

echo "mk-release: the stub, the agent, mkkeys"
make -C "$REPO" RELEASE_KEY=test stub agent >/dev/null
make -C "$REPO/regress" "$BUILD/regress/mkkeys" >/dev/null
echo "mk-release: the dom0 image (mkkernel -f host, layout $LAYOUT)"
sh "$REPO/scripts/mkkernel.sh" -f host >/dev/null
_img=$(awk '$1 == "host" { print $4; exit }' "$BUILD/kernel/index")
[ -n "$_img" ] && [ -f "$BUILD/kernel/$_img" ] || die "no host image indexed"

rm -rf "$OUT"
mkdir -p "$OUT"
install -m 0644 "$BUILD/swmstub/swmstub.efi" "$OUT/swmstub.efi"
install -m 0755 "$BUILD/agent/scrotwmd" "$OUT/scrotwmd"
printf '%s\n' "$LAYOUT" > "$OUT/keymap"
# Its header: the version release/VERSION says (a.b.c, packed as keys.h
# says; mkkeys refuses anything else), the date the commit's; the nonce is
# fresh, so no two signings match.
_ver=$(cat "$REPO/release/VERSION")
_date=$(git -C "$REPO" log -1 --format=%ct) || die "no commit date"
# The test signer's forging switches cleared: a stray export must not
# reach a release.
env -u SWM_IMAGE_ARCH -u SWM_IMAGE_HANDOFF -u MKKEYS_OTHERKEY \
    SWM_IMAGE_VERSION=$_ver SWM_IMAGE_DATE=$_date \
    "$BUILD/regress/mkkeys" -r "$OUT" "$BUILD/kernel/$_img" ||
    die "mkkeys -r failed"
echo "mk-release: byol's tree (mk-byol-tree.sh)"
sh "$REPO/scripts/appliance/mk-byol-tree.sh" "$OUT/byol"
for _f in swmstub.efi dom0.signed keymap scrotwmd \
    byol/scripts/kernel-verify.sh byol/build/bin/swm-wl/swm-wl; do
	[ -s "$OUT/$_f" ] || die "$_f is missing"
done
echo "mk-release: $OUT ($_img, layout $LAYOUT, the TEST key)"
ls -l "$OUT"
