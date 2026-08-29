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
# Anything that does not check out exits nonzero, loudly.  This is
# the same check the loader performs before booting a guest.
#
# Usage:
#     ./kernel-verify.sh <flavor> [blobdir]
#

set -e

die() {
	echo "kernel-verify: $*" >&2
	exit 1
}

FLAVOR="${1:?usage: kernel-verify.sh <flavor> [blobdir]}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${2:-$ROOT/build/kernel}"
PUB="$ROOT/kernel/keys/kernel.pub"

[ -f "$PUB" ] || die "no tree pubkey at $PUB"
[ -f "$OUT/index" ] || die "no index at $OUT/index"
[ -f "$OUT/index.sig" ] || die "no index signature"

signify -V -q -p "$PUB" -x "$OUT/index.sig" -m "$OUT/index" || \
    die "index signature INVALID"

LINE=$(grep "^$FLAVOR " "$OUT/index" | head -1) || true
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
