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
# kernel-verify.sh -- verify a kernel blob against the signed index.
#
# The trust chain: tree pubkey -> signify(index) -> sha256(blob).
# Anything that does not check out exits nonzero, loudly.  swm-vmm
# runs this before it boots a blob, over the index it holds open,
# then holds the bytes it maps against the index's digest itself:
# this script is the operator's check of a blob directory; the
# loader's is of what actually boots.
#
# Usage:
#     ./kernel-verify.sh <flavor> [blobdir [index]]
#     ./kernel-verify.sh -c <archive>
#
# index defaults to blobdir/index.  "-" means the index arrives on
# stdin: swm-vmm feeds the bytes it holds in memory, so what this
# script signs off on is exactly what the VMM then parses, whatever
# happens to the file afterwards.  (signify opens its message with
# O_NOFOLLOW, so a /proc/self/fd name would not do.)
#
# The archive of the guest's native-context Mesa (the nctx-mesa line,
# doc/design-vm-guest-gpu.md) is unpacked by the guest's kernel over
# the blob's own initramfs, where an entry named init would be PID 1,
# and through any link a name runs into.  So it is listed too, from its
# zstd stream, and refused unless it is one newc archive and zeros, its
# first entry the directory nctx-mesa and every other under it, none
# named init, each a regular file or a directory, never a link, none
# setuid or setgid, and neither the file nor the stream past
# NCTX_MESA_MAX.  -c lists an archive alone, as the build does before
# it signs one.
#

set -e

die() {
	echo "kernel-verify: $*" >&2
	exit 1
}

# What the archive may unpack to, and its file's own size: 64 MiB.
NCTX_MESA_MAX=67108864

# Why the archive $1 may not be unpacked over a guest's initramfs, or
# nothing.  The guest's kernel unpacks every newc archive in the stream,
# one after another, skipping the zeros between them; GNU cpio lists the
# first alone.  So the stream is held to NCTX_MESA_MAX whole, and every
# byte past the first archive's trailer must be a zero.  Where that
# trailer ends is counted from the listing, as the kernel reads newc: a
# header of 110 bytes and the name with its NUL, then the data, each
# padded to 4.  A listing that does not add up to the stream leaves a
# byte that is not a zero past that count, and is refused.  The
# listing is GNU cpio's, numeric: mode, links, uid, gid, size, three of
# date, the name; a name with a space in it is refused, as it would
# split.
archive_why() {
	_n=$(wc -c < "$1" 2> /dev/null) || { echo "cannot read it"; return; }
	[ "$_n" -le "$NCTX_MESA_MAX" ] || { echo "$_n bytes, past" \
	    "NCTX_MESA_MAX ($NCTX_MESA_MAX)"; return; }
	zstd -tq < "$1" 2> /dev/null || { echo "not a zstd stream"; return; }
	_n=$(zstd -dcq < "$1" | head -c $((NCTX_MESA_MAX + 1)) | wc -c)
	[ "$_n" -le "$NCTX_MESA_MAX" ] || { echo "unpacks past" \
	    "NCTX_MESA_MAX ($NCTX_MESA_MAX)"; return; }
	[ "$(zstd -dcq < "$1" | head -c 6)" = 070701 ] ||
	    { echo "not a newc cpio archive"; return; }
	_l=$(zstd -dcq < "$1" | cpio -itvn --quiet 2> /dev/null) ||
	    { echo "not a cpio archive"; return; }
	_e=$(printf '%s\n' "$_l" | LC_ALL=C awk '
	function bad(s) {
		if (!why)
			why = s
	}
	function pad4(x) {
		return (x + 3 - (x + 3) % 4)
	}
	why { next }
	NF == 0 { next }
	{
		t = substr($1, 1, 1)
		name = $9
		if (t != "-" && t != "d")
			bad("not a file or a directory: " $0)
		else if (NF != 9)
			bad("a name with a space: " $0)
		if (why)
			next
		if (!entries && (name != "nctx-mesa" || t != "d"))
			bad("its first entry is not the directory nctx-mesa: " \
			    name)
		else if (entries && index(name, "nctx-mesa/") != 1)
			bad("not under nctx-mesa/: " name)
		if (t == "-" && $2 != 1)
			bad("a hard link: " name)
		if (substr($1, 4, 1) ~ /[sS]/ || substr($1, 7, 1) ~ /[sS]/)
			bad("setuid or setgid: " name)
		n = split(name, c, "/")
		for (i = 1; i <= n; i++)
			if (c[i] == "" || c[i] == "." || c[i] == "..")
				bad("not a plain name: " name)
		if (c[n] == "init")
			bad("an entry named init: " name)
		end += pad4(110 + length(name) + 1) + pad4($5)
		entries++
	}
	END {
		if (!why && !entries)
			why = "no entry"
		if (why)
			print why
		else
			print end + pad4(110 + length("TRAILER!!!") + 1)
	}')
	case $_e in
	''|*[!0-9]*)
		echo "$_e"
		return
		;;
	esac
	[ "$_e" -le "$_n" ] && [ "$(zstd -dcq < "$1" | tail -c +$((_e + 1)) |
	    tr -d '\0' | wc -c)" -eq 0 ] ||
	    echo "bytes past its trailer that are not zeros"
}

if [ "${1:-}" = -c ]; then
	[ $# -eq 2 ] || die "usage: kernel-verify.sh -c <archive>"
	WHY=$(archive_why "$2")
	[ -z "$WHY" ] || die "$2 refused: $WHY"
	echo "kernel-verify: $2 ok (an archive for nctx-mesa)"
	exit 0
fi

FLAVOR="${1:?usage: kernel-verify.sh <flavor> [blobdir [index]]}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${2:-$ROOT/build/kernel}"
INDEX="${3:-$OUT/index}"
PUB="$ROOT/kernel/keys/kernel.pub"

if [ "$INDEX" = - ]; then
	INDEX=$(mktemp) || die "cannot make a temporary file"
	trap 'rm -f "$INDEX"' EXIT
	cat > "$INDEX"
fi

[ -f "$PUB" ] || die "no tree pubkey at $PUB"
[ -f "$INDEX" ] || die "no index at $INDEX"
[ -f "$OUT/index.sig" ] || die "no index signature"

signify -V -q -p "$PUB" -x "$OUT/index.sig" -m "$INDEX" || \
    die "index signature INVALID"

LINE=$(grep "^$FLAVOR " "$INDEX" | head -1) || true
[ -n "$LINE" ] || die "flavor $FLAVOR not in index"

set -- $LINE
[ $# -eq 4 ] || die "malformed index entry: $LINE"
VER="$2"
SHA="$3"
BLOB="$4"

[ -f "$OUT/$BLOB" ] || die "blob $BLOB missing"
GOT=$(sha256sum "$OUT/$BLOB" | cut -d' ' -f1)
[ "$GOT" = "$SHA" ] || die "blob $BLOB hash MISMATCH (tampered?)"

if [ "$FLAVOR" = nctx-mesa ]; then
	WHY=$(archive_why "$OUT/$BLOB")
	[ -z "$WHY" ] || die "$BLOB refused: $WHY"
fi

echo "kernel-verify: $FLAVOR $VER ok ($BLOB)"
