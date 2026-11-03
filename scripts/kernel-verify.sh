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
#     ./kernel-verify.sh -c <archive> [nctx-mesa|gpu-fw]
#
# index defaults to blobdir/index.  "-" means the index arrives on
# stdin: swm-vmm feeds the bytes it holds in memory, so what this
# script signs off on is exactly what the VMM then parses, whatever
# happens to the file afterwards.  (signify opens its message with
# O_NOFOLLOW, so a /proc/self/fd name would not do.)
#
# Two archives are unpacked by a guest's kernel over the blob's own
# initramfs, where an entry named init would be PID 1, and through any
# link a name runs into: the guest's native-context Mesa (the nctx-mesa
# line, doc/design-vm-guest-gpu.md) and NVIDIA's GSP firmware for a VM
# with a whole GPU (the gpu-fw line, doc/design-vfio-copyout.md).  So
# each is listed too, from its zstd stream, and refused unless it is one
# newc archive and zeros, none of its entries named init, none setuid or
# setgid, none a hard link, and neither the file nor the stream past its
# bound.  nctx-mesa: its first entry the directory nctx-mesa and every
# other under it, each a regular file or a directory, never a link,
# within NCTX_MESA_MAX.  gpu-fw: the directories gpu-compositor, lib and
# lib/firmware, the compositor on NVIDIA's stack and the compute proof
# as the regular files gpu-compositor/scrotwmd and gpu-compositor/
# gpu-probe, every other entry under lib/firmware/; a link
# only when it is relative and, from its own directory, stays under
# lib/firmware/nvidia/, as linux-firmware's links between chips are, and
# no name of the archive, and no link's target, runs through a link on
# its way: the kernel's unpacker follows a link in a name it writes, and
# a target read through another link is not where its text says; within
# GPU_FW_MAX.  -c lists an archive alone, of the kind named (nctx-mesa
# when none), as the build does before it signs one.
#

set -e

die() {
	echo "kernel-verify: $*" >&2
	exit 1
}

# What each archive may unpack to, and its file's own size: 64 MiB for
# the Mesa overlay; for the firmware, 102935408 bytes of NVIDIA's two
# GSP files at 595.112.07, and a tenth more.
NCTX_MESA_MAX=67108864
GPU_FW_MAX=113228949

# Why the archive $1, of kind $2, may not be unpacked over a guest's
# initramfs, or nothing.  The guest's kernel unpacks every newc archive
# in the stream, one after another, skipping the zeros between them;
# GNU cpio lists the first alone.  So the stream is held to the bound
# whole, and every byte past the first archive's trailer must be a zero.
# Where that trailer ends is counted from the listing, as the kernel
# reads newc: a header of 110 bytes and the name with its NUL, then the
# data, each padded to 4.  A listing that does not add up to the stream
# leaves a byte that is not a zero past that count, and is refused.  The
# listing is GNU cpio's, numeric: mode, links, uid, gid, size, three of
# date, the name, and for a link "->" and its target; a name or a target
# with a space in it is refused, as it would split.
archive_why() {
	case $2 in
	nctx-mesa) _max=$NCTX_MESA_MAX; _maxn=NCTX_MESA_MAX ;;
	gpu-fw) _max=$GPU_FW_MAX; _maxn=GPU_FW_MAX ;;
	*) echo "no archive kind $2"; return ;;
	esac
	_n=$(wc -c < "$1" 2> /dev/null) || { echo "cannot read it"; return; }
	[ "$_n" -le "$_max" ] || { echo "$_n bytes, past" \
	    "$_maxn ($_max)"; return; }
	zstd -tq < "$1" 2> /dev/null || { echo "not a zstd stream"; return; }
	_n=$(zstd -dcq < "$1" | head -c $((_max + 1)) | wc -c)
	[ "$_n" -le "$_max" ] || { echo "unpacks past" \
	    "$_maxn ($_max)"; return; }
	[ "$(zstd -dcq < "$1" | head -c 6)" = 070701 ] ||
	    { echo "not a newc cpio archive"; return; }
	_l=$(zstd -dcq < "$1" | cpio -itvn --quiet 2> /dev/null) ||
	    { echo "not a cpio archive"; return; }
	_e=$(printf '%s\n' "$_l" | LC_ALL=C awk -v kind="$2" '
	function bad(s) {
		if (!why)
			why = s
	}
	function pad4(x) {
		return (x + 3 - (x + 3) % 4)
	}
	# Where the link name, to target, leads from its own directory, or
	# "" when it leaves the archive.
	function leads(name, target,	c, n, p, i, k, out) {
		n = split(name, c, "/")
		k = 0
		for (i = 1; i < n; i++)
			p[++k] = c[i]
		n = split(target, c, "/")
		for (i = 1; i <= n; i++) {
			if (c[i] == "" || c[i] == ".")
				continue
			if (c[i] == "..") {
				if (k == 0)
					return ("")
				k--
			} else
				p[++k] = c[i]
		}
		out = ""
		for (i = 1; i <= k; i++)
			out = out (i > 1 ? "/" : "") p[i]
		return (out)
	}
	# Whether the link name, to target, passes a link on its way: a
	# directory of its path, before the last component, that is one.
	function through(name, target,	c, n, p, i, j, k, path) {
		n = split(name, c, "/")
		k = 0
		for (i = 1; i < n; i++)
			p[++k] = c[i]
		n = split(target, c, "/")
		for (i = 1; i <= n; i++) {
			if (c[i] == "" || c[i] == ".")
				continue
			if (c[i] == "..")
				k--
			else
				p[++k] = c[i]
			if (i == n || k < 1)
				continue
			path = p[1]
			for (j = 2; j <= k; j++)
				path = path "/" p[j]
			if (path in link)
				return (1)
		}
		return (0)
	}
	why { next }
	NF == 0 { next }
	{
		t = substr($1, 1, 1)
		name = $9
		if (t == "l" && kind == "gpu-fw") {
			if (NF != 11 || $10 != "->")
				bad("a name or a target with a space: " $0)
			else if (substr($11, 1, 1) == "/")
				bad("an absolute link: " name)
			else if (index(leads(name, $11), "lib/firmware/nvidia/") \
			    != 1)
				bad("a link out of lib/firmware/nvidia/: " name)
		} else if (t != "-" && t != "d")
			bad("not a file or a directory: " $0)
		else if (NF != 9)
			bad("a name with a space: " $0)
		if (why)
			next
		if (kind == "nctx-mesa") {
			if (!entries && (name != "nctx-mesa" || t != "d"))
				bad("its first entry is not the directory " \
				    "nctx-mesa: " name)
			else if (entries && index(name, "nctx-mesa/") != 1)
				bad("not under nctx-mesa/: " name)
		} else if (name == "gpu-compositor" || name == "lib" ||
		    name == "lib/firmware") {
			if (t != "d")
				bad("not a directory: " name)
		} else if (name == "gpu-compositor/scrotwmd" ||
		    name == "gpu-compositor/gpu-probe") {
			if (t != "-")
				bad("the compositor or the probe not a file: " name)
		} else {
			if (index(name, "lib/firmware/") != 1)
				bad("not under lib/firmware/: " name)
			else if (t == "l" && index(name, "lib/firmware/nvidia/") \
			    != 1)
				bad("a link out of lib/firmware/nvidia/: " name)
		}
		for (p = name; (i = match(p, /\/[^\/]*$/)) > 0; ) {
			p = substr(p, 1, i - 1)
			if (p in link)
				bad("a name through a link: " name)
		}
		if (t == "l") {
			link[name] = 1
			target[name] = $11
		}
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
		for (l in target)
			if (!why && through(l, target[l]))
				bad("a link through a link: " l)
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
	[ $# -eq 2 ] || [ $# -eq 3 ] ||
	    die "usage: kernel-verify.sh -c <archive> [nctx-mesa|gpu-fw]"
	KIND=${3:-nctx-mesa}
	WHY=$(archive_why "$2" "$KIND")
	[ -z "$WHY" ] || die "$2 refused: $WHY"
	echo "kernel-verify: $2 ok (an archive for $KIND)"
	exit 0
fi

FLAVOR="${1:?usage: kernel-verify.sh <flavor> [blobdir [index]]}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${2:-$ROOT/build/kernel}"
INDEX="${3:-$OUT/index}"
PUB="$ROOT/kernel/keys/kernel.pub"

SIG="$INDEX.sig"
if [ "$INDEX" = - ]; then
	INDEX=$(mktemp) || die "cannot make a temporary file"
	trap 'rm -f "$INDEX"' EXIT
	cat > "$INDEX"
	SIG="$OUT/index.sig"
fi

[ -f "$PUB" ] || die "no tree pubkey at $PUB"
[ -f "$INDEX" ] || die "no index at $INDEX"
[ -f "$SIG" ] || die "no index signature"

signify -V -q -p "$PUB" -x "$SIG" -m "$INDEX" || \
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

case $FLAVOR in
nctx-mesa)
	WHY=$(archive_why "$OUT/$BLOB" "$FLAVOR")
	[ -z "$WHY" ] || die "$BLOB refused: $WHY"
	;;
gpu-fw|gpu-fw-*)
	# One GSP archive a chip family (gpu-fw-ga10x, gpu-fw-tu10x): each
	# listed as a gpu-fw archive.
	WHY=$(archive_why "$OUT/$BLOB" gpu-fw)
	[ -z "$WHY" ] || die "$BLOB refused: $WHY"
	;;
esac

echo "kernel-verify: $FLAVOR $VER ok ($BLOB)"
