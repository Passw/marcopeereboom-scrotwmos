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

#
# test_vfio_l2.sh -- check-vfio's inner kernel stays check-vfio's
# (doc/design-vm-vfio.md, decision 20): regress/vfio_l2.fragment and the
# kernel built from it in regress/test_vfio_boot.sh's l2obj are named by
# that script and by the Makefile's check-vfio rule, by no other rule,
# script or source, so no launcher, monitor path, install, release or
# signing step can take them up; and that script signs nothing.  No
# kernel needed.
#
# usage: test_vfio_l2.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=2

echo "=== check-vfio's inner kernel, never shipped ==="

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vfiol2.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# Every name of the fragment, of l2obj, or of check-vfio's out dir in the
# tree's files, tracked or new, the design's text and this suite aside;
# in a Makefile, with the rule each line sits in.
cd "$ROOT" || exit 1
git ls-files -co --exclude-standard -- . ':!doc' \
    ':!regress/test_vfio_l2.sh' | xargs -d '\n' \
    grep -snHE 'vfio_l2\.fragment|l2obj|\$\(KOUT\)/vfio\b' |
    while IFS=: read -r _f _n _rest; do
	case "$_f" in
	regress/test_vfio_boot.sh)
		continue ;;
	*Makefile|*.mk)
		_rule=$(awk -v n="$_n" 'NR > n { exit }
		    /^[^\t#][^=]*:/ { r = $0; sub(/:.*/, "", r) }
		    END { print r }' "$_f")
		[ "$_rule" = check-vfio ] && continue ;;
	esac
	echo "$_f:$_n: $_rest"
done > "$WORK/names"
if [ -s "$WORK/names" ]; then
	fail "L2's fragment and kernel: check-vfio's alone" \
	    "$(head -3 "$WORK/names")"
else
	pass "L2's fragment and kernel: check-vfio's alone"
fi

# The kernel key is the Makefile's: the script that builds L2 holds no
# signify and no key directory.
if grep -nE 'signify|SCROTWMOS_KEYDIR|kernel\.sec' \
    "$ROOT/regress/test_vfio_boot.sh" > "$WORK/sign"; then
	fail "L2's kernel: never signed" "$(head -3 "$WORK/sign")"
else
	pass "L2's kernel: never signed"
fi

tally_done
