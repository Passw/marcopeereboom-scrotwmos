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
# test_pkgsets_live -- each package set the install knows (pkgsets, from
# installer/answer.c), resolved against the mirror and its nonfree as the
# install resolves it (swmtool fill check): a set that names a package no
# repository has fails, the package named.  Each set as a byol's (its
# base, the essentials, rescue): a world's root takes our own packages
# from the worlds' repo, which a mirror does not have; the mirror's part
# is the same.  Nothing is installed.  It needs the network: MIRROR,
# Void's by default; CI runs it, no suite does.
#
# usage: sh test_pkgsets_live.sh <swmtool> <pkgsets>

set -u

SWMTOOL="${1:?usage: test_pkgsets_live.sh <swmtool> <pkgsets>}"
PKGSETS="${2:?usage: test_pkgsets_live.sh <swmtool> <pkgsets>}"
MIRROR="${MIRROR:-https://repo-fastly.voidlinux.org/current}"
. "$(dirname "$0")/tally.sh"
SETS=$("$PKGSETS") || { echo "$PKGSETS failed" >&2; exit 1; }
PLAN=$(printf '%s\n' "$SETS" | wc -l)

W=$(mktemp -d "${TMPDIR:-/var/tmp}/pkgsets.XXXXXX")
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP

for s in $SETS; do
	if "$SWMTOOL" fill check "$MIRROR" "" "$W/root" byol "$s" "" \
	    > "$W/out" 2> "$W/err"; then
		pass "$s: each package in $MIRROR"
	else
		tail -5 "$W/err"
		fail "$s: $(head -n 1 "$W/out")"
	fi
done

tally_done
