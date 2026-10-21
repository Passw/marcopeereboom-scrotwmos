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
# nvidia-graft.sh -- NVIDIA's open GPU kernel driver grafted into a
# kernel source tree, to be built in (doc/design-vfio-copyout.md,
# with kernel/patches/0011's DRM_NVIDIA_OPEN).
#
#   nvidia-graft.sh <tarball> <version> <ksrc>
#
# The tarball is open-gpu-kernel-modules at <version>, already held to
# its pin (kernel/nvidia/upstream) by the Makefile.  In a directory of
# its own: extracted; kernel/nvidia/patches applied in name order, each
# with exactly one "Check: <file> <text>" line whose text must then be
# in the file, as the kernel's patches are held; its version.mk must say
# <version>.  NVIDIA's own makefiles build the two core objects,
# nv-kernel.o and nv-modeset-kernel.o, stamped as the kernel is (no
# user, host or clock).  kernel-open is copied to
# <ksrc>/drivers/gpu/nvidia-open with every link resolved, without its
# module makefile, dkms.conf, nvidia-uvm or nvidia-peermem.  In
# nv-modeset-kernel.o, the globals it shares with nv-kernel.o, and its
# own xz decoder (xz_*, which lib/xz defines), are made local: the two
# objects, linked once into vmlinux, would define them twice.  Then
# Module.symvers beside it: every EXPORT_SYMBOL* of <ksrc>, for
# conftest.sh's export checks (kernel/nvidia/patches/0002).  A step that
# fails leaves no nvidia-open behind.
set -eu
export LC_ALL=C
TAR=${1:?tarball}
VER=${2:?version}
KSRC=${3:?kernel source}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
DST=$KSRC/drivers/gpu/nvidia-open
W=$(mktemp -d "${TMPDIR:-/tmp}/nvidia-graft.XXXXXX")
trap 'rm -rf "$W"' EXIT
trap 'rm -rf "$DST"; exit 1' INT TERM HUP

fail() { echo "nvidia-graft: $*" >&2; rm -rf "$DST"; exit 1; }

tar -C "$W" -xmzf "$TAR"
N=$W/open-gpu-kernel-modules-$VER
[ -d "$N" ] || fail "the tarball holds no open-gpu-kernel-modules-$VER"
for p in "$ROOT"/kernel/nvidia/patches/*.patch; do
	patch -p1 -N -s -F0 --no-backup-if-mismatch -d "$N" < "$p" ||
	    fail "$(basename "$p") does not apply to $VER"
	[ "$(grep -c '^Check: ' "$p")" = 1 ] ||
	    fail "$(basename "$p") has not one Check line"
	f=$(sed -n 's/^Check: \([^ ]*\) .*/\1/p' "$p")
	t=$(sed -n 's/^Check: [^ ]* //p' "$p")
	[ -n "$t" ] && grep -qF -- "$t" "$N/$f" ||
	    fail "$(basename "$p"): its Check line is not in $f"
	echo "nvidia-graft: patched with $(basename "$p")"
done
v=$(sed -n 's/^NVIDIA_VERSION = //p' "$N/version.mk")
[ "$v" = "$VER" ] || fail "version.mk says '$v', the pin $VER"

# The core objects, by NVIDIA's makefiles, stamped as the kernel is.
make -C "$N" NV_BUILD_USER=swm NV_BUILD_HOST=scrotwmos \
    DATE='echo Thu Jan  1 00:00:00 UTC 1970' \
    kernel-open/nvidia/nv-kernel.o_binary \
    kernel-open/nvidia-modeset/nv-modeset-kernel.o_binary \
    > "$W/core.log" 2>&1 ||
    { tail -20 "$W/core.log" >&2; fail "the core objects did not build"; }

rm -rf "$DST"
cp -RL "$N/kernel-open" "$DST"
rm -rf "$DST/Makefile" "$DST/dkms.conf" "$DST/nvidia-uvm" \
    "$DST/nvidia-peermem"

# What nv-modeset-kernel.o must not define globally once linked in.
K=$DST/nvidia/nv-kernel.o_binary
M=$DST/nvidia-modeset/nv-modeset-kernel.o_binary
defined() { nm "$1" | awk '$2 ~ /^[TDRB]$/ { print $3 }' | sort -u; }
defined "$K" > "$W/k.syms"
defined "$M" > "$W/m.syms"
{ comm -12 "$W/k.syms" "$W/m.syms"; grep '^xz_' "$W/m.syms" || :; } |
    sort -u > "$W/local.syms"
[ -s "$W/local.syms" ] && objcopy --localize-symbols="$W/local.syms" "$M"
echo "nvidia-graft: $(wc -l < "$W/local.syms") of nv-modeset-kernel.o's" \
    "globals made local"

# Every exported symbol of the kernel's source, as Module.symvers says
# one: conftest.sh reads only the name and the export's kind.
(cd "$KSRC" && grep -rhoE --include='*.c' --include='*.h' \
    'EXPORT_SYMBOL(_GPL|_NS|_NS_GPL)?\( *[A-Za-z_][A-Za-z0-9_]*' . |
    awk -F'(' '{ gsub(/ /, "", $2); t = $1; sub(/_NS/, "", t);
    print $2 "\t" t }' | LC_ALL=C sort -u |
    awk -F'\t' '{ printf "0x00000000\t%s\tvmlinux\t%s\t\n", $1, $2 }') \
    > "$DST/Module.symvers"
echo "$VER" > "$DST/VERSION"
echo "nvidia-graft: $VER at drivers/gpu/nvidia-open" \
    "($(wc -l < "$DST/Module.symvers") exported symbols listed)"
