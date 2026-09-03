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
#
# index defaults to blobdir/index.  "-" means the index arrives on
# stdin: swm-vmm feeds the bytes it holds in memory, so what this
# script signs off on is exactly what the VMM then parses, whatever
# happens to the file afterwards.  (signify opens its message with
# O_NOFOLLOW, so a /proc/self/fd name would not do.)
#

set -e

die() {
	echo "kernel-verify: $*" >&2
	exit 1
}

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

echo "kernel-verify: $FLAVOR $VER ok ($BLOB)"
