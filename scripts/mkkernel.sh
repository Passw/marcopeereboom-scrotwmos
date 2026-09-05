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
# mkkernel.sh -- build and sign a guest kernel flavor.
#
# Source version and hash are pinned in kernel/upstream.  The result
# is one monolithic Image with the smoke initramfs embedded, a signify
# signature, and a signed index that keeps every prior entry so
# rollback is always one entry away.
#
# Usage:
#     ./mkkernel.sh [-f flavor]
#
# Environment:
#     SCROTWMOS_KEYDIR  signify key directory
#                       (default: ~/.scrotwmos/signify)
#

set -e
umask 022

die() {
	echo "mkkernel: $*" >&2
	exit 1
}

FLAVOR=guest-std
while getopts f: ch; do
	case "$ch" in
	f)	FLAVOR="$OPTARG" ;;
	*)	die "usage: mkkernel.sh [-f flavor]" ;;
	esac
done

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KDIR="$ROOT/kernel"
OUT="$ROOT/build/kernel"
KEYDIR="${SCROTWMOS_KEYDIR:-$HOME/.scrotwmos/signify}"
ARCH="$(uname -m)"

case "$ARCH" in
aarch64)	KARCH=arm64; KIMAGE=Image ;;
x86_64)		KARCH=x86_64; KIMAGE=bzImage ;;
*)		die "unsupported arch: $ARCH" ;;
esac

[ -f "$KDIR/$FLAVOR.fragment" ] || die "no fragment for flavor $FLAVOR"
read -r VER SHA < "$KDIR/upstream" || die "cannot read kernel/upstream"
[ -n "$VER" ] && [ -n "$SHA" ] || die "kernel/upstream malformed"

mkdir -p "$OUT/dl"

# --- fetch, pin-verified ---------------------------------------------------

TARBALL="$OUT/dl/linux-$VER.tar.xz"
if [ ! -f "$TARBALL" ]; then
	MAJOR="${VER%%.*}"
	echo "mkkernel: fetching linux-$VER"
	curl -sL -o "$TARBALL" \
	    "https://cdn.kernel.org/pub/linux/kernel/v${MAJOR}.x/linux-$VER.tar.xz"
fi
GOT=$(sha256sum "$TARBALL" | cut -d' ' -f1)
[ "$GOT" = "$SHA" ] || die "linux-$VER.tar.xz hash mismatch: $GOT"

SRC="$OUT/linux-$VER"
if [ ! -d "$SRC" ]; then
	echo "mkkernel: extracting"
	tar -C "$OUT" -xf "$TARBALL"
fi

# --- smoke initramfs -------------------------------------------------------

cc -static -Wall -Wextra -Werror -I"$ROOT" -o "$OUT/init" "$KDIR/init.c" "$KDIR/fb_cmdline.c" "$KDIR/count.c" "$KDIR/modules.c" "$KDIR/osrelease.c" "$ROOT/lib/libbus/bus_msg.c"
cat > "$OUT/initramfs.list" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
dir /proc 0755 0 0
file /init $OUT/init 0755 0 0
EOF

# --- configure -------------------------------------------------------------

BASE="$KDIR/config.base.$ARCH"
cd "$SRC"
if [ ! -f "$BASE" ]; then
	# First run on this arch: the base is the kernel's defconfig,
	# captured into the tree so later builds are deterministic.
	echo "mkkernel: bootstrapping $BASE from defconfig"
	make ARCH="$KARCH" defconfig >/dev/null
	cp .config "$BASE"
fi
cp "$BASE" .config

cat > "$OUT/local.fragment" <<EOF
CONFIG_INITRAMFS_SOURCE="$OUT/initramfs.list"
EOF

./scripts/kconfig/merge_config.sh -m .config \
    "$KDIR/$FLAVOR.fragment" "$OUT/local.fragment" >/dev/null
make ARCH="$KARCH" olddefconfig >/dev/null

# --- build -----------------------------------------------------------------

echo "mkkernel: building $FLAVOR $VER ($ARCH, $(nproc) jobs)"
make ARCH="$KARCH" -j"$(nproc)" "$KIMAGE" >"$OUT/build.log" 2>&1 || {
	tail -20 "$OUT/build.log" >&2
	die "build failed (full log: $OUT/build.log)"
}

BLOB="Image-$FLAVOR-$VER"
cp "arch/$KARCH/boot/$KIMAGE" "$OUT/$BLOB"

# --- sign ------------------------------------------------------------------

if [ ! -f "$KEYDIR/kernel.sec" ]; then
	echo "mkkernel: generating signify keypair in $KEYDIR"
	mkdir -p "$KEYDIR"
	chmod 700 "$KEYDIR"
	signify -G -n -p "$KEYDIR/kernel.pub" -s "$KEYDIR/kernel.sec"
fi
if [ ! -f "$KDIR/keys/kernel.pub" ]; then
	cp "$KEYDIR/kernel.pub" "$KDIR/keys/kernel.pub"
elif ! cmp -s "$KEYDIR/kernel.pub" "$KDIR/keys/kernel.pub"; then
	die "$KEYDIR/kernel.pub does not match tree key kernel/keys/kernel.pub"
fi

signify -S -s "$KEYDIR/kernel.sec" -m "$OUT/$BLOB" -x "$OUT/$BLOB.sig"

# --- index: newest first, all history kept ---------------------------------

BSHA=$(sha256sum "$OUT/$BLOB" | cut -d' ' -f1)
touch "$OUT/index"
grep -v "^$FLAVOR $VER " "$OUT/index" > "$OUT/index.new" || true
printf '%s %s %s %s\n' "$FLAVOR" "$VER" "$BSHA" "$BLOB" \
    > "$OUT/index.tmp"
cat "$OUT/index.new" >> "$OUT/index.tmp"
mv "$OUT/index.tmp" "$OUT/index"
rm -f "$OUT/index.new"
signify -S -s "$KEYDIR/kernel.sec" -m "$OUT/index" -x "$OUT/index.sig"

# --- verify what was just built --------------------------------------------

sh "$ROOT/scripts/kernel-verify.sh" "$FLAVOR" "$OUT" || \
    die "self-verification failed"

SIZE=$(du -h "$OUT/$BLOB" | cut -f1)
echo "mkkernel: done -- $FLAVOR $VER $ARCH ($SIZE) signed, indexed"
