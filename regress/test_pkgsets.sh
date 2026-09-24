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
# test_pkgsets.sh -- the package set names the answer parser takes
# (installer/install.h, INSTALL_PKGSETS) are the sets installer/pkgsets.sh
# maps to packages, no more and no fewer; every set maps to at least one
# package; an unknown set is an error.
#
# usage: test_pkgsets.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
. "$ROOT/installer/pkgsets.sh"
PLAN=3

_c=$(sed -n '/^#define INSTALL_PKGSETS/,/[^\\]$/p' "$ROOT/installer/install.h" |
    grep -o '"[a-z-]*"' | tr -d '"' | sort | tr '\n' ' ')
_s=$(sed -n '/^pkgset_packages()/,/^}/p' "$ROOT/installer/pkgsets.sh" |
    sed -n 's/^[[:space:]]*\([a-z-]*\))[[:space:]].*/\1/p' | sort | tr '\n' ' ')
[ -n "$_c" ] && [ "$_c" = "$_s" ] &&
    pass "the C set names and the script's sets agree: $_c" ||
    fail "the set names disagree" "C: '$_c' script: '$_s'"

_empty=""
for _set in $_c; do
	_p=$(pkgset_packages "$_set") && [ -n "$_p" ] || _empty="$_empty $_set"
done
[ -z "$_empty" ] && pass "every set maps to packages" ||
    fail "sets with no packages:$_empty"

if pkgset_packages emacs >/dev/null 2>&1; then
	fail "an unknown set gave packages"
else
	pass "an unknown set is an error"
fi

tally_done
