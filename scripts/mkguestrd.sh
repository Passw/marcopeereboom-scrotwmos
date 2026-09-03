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
# console node, the mount points, the kernel version the archive is
# for in /modules.kernel, and the modules our devices need with
# everything modules.dep says they need, listed in load order in
# /modules.list for the agent to insert before it looks for a device.
# A distro compresses its modules when it packages them and its kmod
# unpacks them in userspace; the kernel itself may not speak the
# format (Void: zstd files, a gzip-only kernel).  So every module
# goes in plain, unpacked here by the tool for its format, and the
# agent inserts it as it is.
#
# Operator tooling, like mkkernel: it runs where the kernel's modules
# are and it writes an archive.  dom0 never runs it; the appliance
# never carries it.  The cpio is written here rather than by cpio(1)
# because the console node cannot be made without root and newc is
# thirteen fields of hex.  The archive is bound to one kernel version;
# the host's kernel and this archive are made as a pair.
#
# usage: mkguestrd.sh <kernel-version> <agent> <out.cpio> [basedir]
#
# basedir is the tree /lib/modules lives under, the root by default;
# the test hands a fake one.

set -eu

USAGE="usage: $0 <kernel-version> <agent> <out.cpio> [basedir]"
KVER="${1:?$USAGE}"
AGENT="${2:?$USAGE}"
OUT="${3:?$USAGE}"
BASE="${4:-}"
MODDIR="$BASE/lib/modules/$KVER"
WANT="virtio_mmio virtio_blk virtio_console xfs"

die() {
	echo "mkguestrd: $*" >&2
	exit 1
}

[ -f "$MODDIR/modules.dep" ] || die "no $MODDIR/modules.dep"
[ -x "$AGENT" ] || die "no agent at $AGENT"

# Nothing half-written survives a failure: the archive is built under
# a temporary name and renamed once it is complete, and the scratch
# file goes with it.
TMP=""
TMPOUT="$OUT.tmp"
trap 'rm -f "$TMP" "$TMPOUT"' EXIT

# ── the module closure, in load order ──────────────────────────────
#
# kmod resolves it from modules.dep and prints one line per module,
# dependencies first: "insmod <file> [options]" for a file, "builtin
# <name>" for one the kernel carries.  Its exit status is the only
# word on whether a module exists at all; one it cannot resolve ends
# the build here, named.  Each module once, in that order; an empty
# closure is a kernel with all four built in, the best case.

LIST=""
add() {
	case " $LIST " in *" $1 "*) return ;; esac
	LIST="$LIST $1"
}
for m in $WANT; do
	_deps=$(modprobe ${BASE:+-d "$BASE"} -S "$KVER" --show-depends "$m") ||
	    die "cannot resolve $m for $KVER"
	for f in $(echo "$_deps" | sed -n 's/^insmod \([^ ]*\).*/\1/p'); do
		add "${f#"$MODDIR"/}"
	done
done

# ── unpacking ──────────────────────────────────────────────────────
#
# The formats a distro packs modules in, each unpacked by its own
# tool; anything else is refused before a byte is written.

plain() {
	case "$1" in
	*.ko) echo "$1" ;;
	*.ko.zst) echo "${1%.zst}" ;;
	*.ko.xz) echo "${1%.xz}" ;;
	*.ko.gz) echo "${1%.gz}" ;;
	esac
}
unpack() {
	case "$1" in
	*.ko) cat "$1" ;;
	*.ko.zst) zstd -q -d -c "$1" ;;
	*.ko.xz) xz -d -c "$1" ;;
	*.ko.gz) gzip -d -c "$1" ;;
	esac
}
for m in $LIST; do
	case "$m" in
	*.ko) ;;
	*.ko.zst) command -v zstd > /dev/null 2>&1 || die "$m needs zstd" ;;
	*.ko.xz) command -v xz > /dev/null 2>&1 || die "$m needs xz" ;;
	*.ko.gz) command -v gzip > /dev/null 2>&1 || die "$m needs gzip" ;;
	*) die "$m: not a module format I unpack" ;;
	esac
	[ -r "$MODDIR/$m" ] || die "cannot read $MODDIR/$m"
done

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
# file <name> <source> <mode>
file() {
	_size=$(wc -c < "$2")
	entry "$1" "$3" "$_size" 0 0 1
	cat "$2"
	pad4 "$_size"
}
TMP=$(mktemp)
{
	dir dev
	entry dev/console $((020600)) 0 5 1 1
	dir proc
	dir mnt
	file init "$AGENT" $((0100755))

	echo "$KVER" > "$TMP"
	file modules.kernel "$TMP" $((0100644))
	for m in $LIST; do
		echo "/lib/modules/$KVER/$(plain "$m")"
	done > "$TMP"
	file modules.list "$TMP" $((0100644))

	dir lib
	dir "lib/modules"
	dir "lib/modules/$KVER"
	SEEN=""
	for m in $LIST; do
		_d=$(dirname "$m")
		_p="lib/modules/$KVER"
		[ "$_d" = . ] || for _c in $(echo "$_d" | tr / ' '); do
			_p="$_p/$_c"
			case " $SEEN " in *" $_p "*) ;; *)
				dir "$_p"
				SEEN="$SEEN $_p" ;;
			esac
		done
		unpack "$MODDIR/$m" > "$TMP"
		file "lib/modules/$KVER/$(plain "$m")" "$TMP" $((0100644))
	done

	entry 'TRAILER!!!' 0 0 0 0 1
} > "$TMPOUT"
mv "$TMPOUT" "$OUT"

echo "mkguestrd: $OUT: $(wc -c < "$OUT") bytes for $KVER, modules:$LIST"
