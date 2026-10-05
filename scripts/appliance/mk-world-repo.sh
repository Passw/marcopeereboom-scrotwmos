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
# mk-world-repo.sh -- the worlds' own xbps repo: what scrotwmos puts in a
# world's root, as packages, so xbps-install -Syu updates it as it updates
# everything else (the agent is a package).
#
#   scrotwmd   the static session agent, /opt/scrotwmd/scrotwmd: every
#              root's
#   swmtool    the install and rescue tool, /usr/local/bin/swmtool:
#              rescue's root's
#
# Each is versioned 0.<commits>_<rev>, so a newer build wins xbps's version
# compare, as the dom0's scrotwmos package is (mk-scrotwmos-pkg.sh).  The
# repo is a local one, on the release (and the stick, and in rescue's root):
# xbps checks each package against the index's sha256.
#
# usage: sh scripts/appliance/mk-world-repo.sh <dir> <agent> <swmtool>
#   env: SWM_PKG_REV  the revision (default 1); a test's second build
#                     takes 2, to be the update

set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
ARCH=x86_64

die() { echo "mk-world-repo: $*" >&2; exit 1; }
[ $# -eq 3 ] || die "usage: mk-world-repo.sh <dir> <agent> <swmtool>"
OUT=$1 AGENT=$2 TOOL=$3
REV=${SWM_PKG_REV:-1}
case $REV in '' | *[!0-9]*) die "SWM_PKG_REV '$REV' is not a number" ;; esac
for _c in xbps-create xbps-rindex readelf; do
	command -v "$_c" > /dev/null 2>&1 || die "no $_c"
done
[ -x "$AGENT" ] || die "no agent at $AGENT (make agent)"
[ -x "$TOOL" ] || die "no swmtool at $TOOL"
# The agent runs in roots of any libc: it must be static.
[ "$(readelf -l "$AGENT" 2>/dev/null | grep -c INTERP)" = 0 ] ||
    die "the agent $AGENT is not static"
_count=$(cd "$REPO" && git rev-list --count HEAD) ||
    die "git rev-list failed -- cannot version the packages"
[ -n "$_count" ] || die "empty commit count"
VER="0.${_count}_$REV"

W=$(mktemp -d /var/tmp/swm-world-repo.XXXXXX)
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
# pkg <name> <summary> <from> <to, under the root>
pkg() {
	install -D -m 0755 "$3" "$W/$1/$4"
	( cd "$W/$1" && xbps-create -A "$ARCH" -n "$1-$VER" \
	    -m "Marco Peereboom <marco@peereboom.us>" -s "$2" . > /dev/null) ||
	    die "xbps-create $1"
	mv "$W/$1/$1-$VER.$ARCH.xbps" "$OUT/"
}
rm -rf "$OUT"
mkdir -p "$OUT"
pkg scrotwmd "scrotwmos session agent (static)" "$AGENT" opt/scrotwmd/scrotwmd
pkg swmtool "scrotwmos install and rescue tool" "$TOOL" usr/local/bin/swmtool
XBPS_ARCH=$ARCH xbps-rindex -a "$OUT"/*.xbps > /dev/null || die "xbps-rindex"
[ -s "$OUT/$ARCH-repodata" ] || die "no $ARCH-repodata in $OUT"
echo "mk-world-repo: $OUT: scrotwmd-$VER, swmtool-$VER"
