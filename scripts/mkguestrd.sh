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
# mkguestrd — the initramfs a host kernel boots our agent from.
#
# A distro kernel is modular: the virtio drivers and the filesystem
# our disk carries are files under /lib/modules, and a guest that
# boots that kernel must bring them, because its disk holds only
# userspace.  This builds the archive: the static agent as /init, a
# console node, the mount points, and the modules our devices need
# with everything modules.dep says they need, listed in load order
# in /modules.list for the agent to insert before it looks for a
# device.  A distro compresses its modules when it packages them and
# its kmod decompresses them in userspace; the kernel itself may not
# speak that format (Void: zstd files, a gzip-only kernel).  So they
# go in plain, decompressed here, and the agent inserts them as they
# are.
#
# Operator tooling, like mkkernel: it runs where the kernel's modules
# are and it writes an archive.  dom0 never runs it; the appliance
# never carries it.  The cpio is written here rather than by cpio(1)
# because the console node cannot be made without root and newc is
# ten fields of hex.
#
# usage: mkguestrd.sh <kernel-version> <agent> <out.cpio>

set -eu

KVER="${1:?usage: $0 <kernel-version> <agent> <out.cpio>}"
AGENT="${2:?usage: $0 <kernel-version> <agent> <out.cpio>}"
OUT="${3:?usage: $0 <kernel-version> <agent> <out.cpio>}"
MODDIR="/lib/modules/$KVER"
WANT="virtio_mmio virtio_blk virtio_console xfs"

[ -f "$MODDIR/modules.dep" ] || {
	echo "mkguestrd: no $MODDIR/modules.dep" >&2; exit 1; }
[ -x "$AGENT" ] || { echo "mkguestrd: no agent at $AGENT" >&2; exit 1; }

# ── the module closure, in load order ──────────────────────────────
#
# kmod resolves it from modules.dep and prints one insmod per module,
# dependencies first; a module the kernel has built in prints as
# builtin and is not a file.  Each module once, in that order.

LIST=""
add() {
	case " $LIST " in *" $1 "*) return ;; esac
	LIST="$LIST $1"
}
for m in $WANT; do
	for f in $(modprobe -S "$KVER" --show-depends "$m" 2>/dev/null |
	    sed -n 's/^insmod //p'); do
		add "${f#"$MODDIR"/}"
	done
done
[ -n "$LIST" ] || { echo "mkguestrd: no modules resolved for: $WANT" >&2;
	exit 1; }

# ── the archive, newc ──────────────────────────────────────────────
#
# Each entry: a 110-byte header of "070701" and thirteen 8-digit hex
# fields, the name with its NUL, padding to four, the data, padding
# to four.  The trailer is an entry named TRAILER!!!.

INO=1
pad4() {
	_n=$(( (4 - $1 % 4) % 4 ))
	[ "$_n" -eq 0 ] || head -c "$_n" /dev/zero
}
# entry <name> <mode> <size> <rmajor> <rminor> <nlink>
entry() {
	printf '070701%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x' \
	    "$INO" "$2" 0 0 "$6" 0 "$3" 0 0 "$4" "$5" $(( ${#1} + 1 )) 0
	printf '%s\0' "$1"
	pad4 $(( 110 + ${#1} + 1 ))
	INO=$((INO + 1))
}
dir() {
	entry "$1" $((040755)) 0 0 0 2
}
file() {
	_size=$(wc -c < "$2")
	entry "$1" "$3" "$_size" 0 0 1
	cat "$2"
	pad4 "$_size"
}
{
	dir dev
	entry dev/console $((020600)) 0 5 1 1
	dir proc
	dir mnt
	file init "$AGENT" $((0100755))

	TMP=$(mktemp)
	for m in $LIST; do
		echo "lib/modules/$KVER/${m%.zst}"
	done > "$TMP"
	file modules.list "$TMP" $((0100644))
	rm -f "$TMP"

	dir lib
	dir "lib/modules"
	dir "lib/modules/$KVER"
	SEEN=""
	for m in $LIST; do
		_d="lib/modules/$KVER/$(dirname "$m")"
		_p=""
		for _c in $(echo "$_d" | tr / ' '); do
			_p="${_p:+$_p/}$_c"
			case " $SEEN " in *" $_p "*) ;; *)
				case "$_p" in lib|lib/modules|"lib/modules/$KVER") ;; *)
					dir "$_p" ;;
				esac
				SEEN="$SEEN $_p" ;;
			esac
		done
		case "$m" in
		*.zst)
			TMP=$(mktemp)
			zstd -q -d -c "$MODDIR/$m" > "$TMP"
			file "lib/modules/$KVER/${m%.zst}" "$TMP" $((0100644))
			rm -f "$TMP"
			;;
		*)
			file "lib/modules/$KVER/$m" "$MODDIR/$m" $((0100644))
			;;
		esac
	done

	entry 'TRAILER!!!' 0 0 0 0 1
} > "$OUT"

echo "mkguestrd: $OUT: $(wc -c < "$OUT") bytes, modules:$LIST"
