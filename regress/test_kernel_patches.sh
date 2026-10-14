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
# test_kernel_patches.sh -- the kernel patches a session's GPU buffers in
# dom0 depend on are in the tree, each with the line the build checks in
# the patched source, a line the patch itself adds.  A kernel bump that
# drops one fails here; one that no longer applies fails the build.  The
# constant dom0 reads before it offers modifiers on a part with no LLC is
# 1 exactly when the ASYNC patch is here.  The source a kernel was built
# from, when there is one, has every checked line.
#
# usage: test_kernel_patches.sh [builddir]

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export LC_ALL=C
. "$ROOT/regress/tally.sh"
BUILDDIR=${1:-$ROOT/build}
PLAN=6

# The patches, by name: what each keeps dom0's frame from.
PURGE=0001-i915-no-purge-of-a-shared-object.patch
ASYNC=0002-i915-ASYNC-kept-on-a-part-with-no-LLC.patch

# A patch's checked line: one, in a file the patch changes, a line the
# patch itself adds.  Prints why not, or nothing.
check_line() {
	_c=$(grep -c '^Check: ' "$1")
	_f=$(sed -n 's/^Check: \([^ ]*\) .*/\1/p' "$1")
	_t=$(sed -n 's/^Check: [^ ]* //p' "$1")
	if [ "$_c" != 1 ] || [ -z "$_t" ]; then
		echo "$_c Check lines, not one"
	elif ! grep -qxF "+++ b/$_f" "$1"; then
		echo "it checks $_f, a file it does not change"
	elif ! grep '^+' "$1" | grep -qF -- "$_t"; then
		echo "it checks a line it does not add: $_t"
	fi
}

for _n in $PURGE $ASYNC; do
	_p="$ROOT/kernel/patches/$_n"
	if [ ! -f "$_p" ]; then
		fail "$_n is not in kernel/patches"
	elif _why=$(check_line "$_p") && [ -n "$_why" ]; then
		fail "$_n: $_why"
	else
		pass "$_n: the build checks a line it adds"
	fi
done

# Every patch in the tree, these two or another, has such a line.
_n=0
for _p in "$ROOT"/kernel/patches/*.patch; do
	[ -f "$_p" ] || continue
	_why=$(check_line "$_p")
	[ -z "$_why" ] || { _n=$((_n + 1)); echo "  $(basename "$_p"): $_why"; }
done
[ $_n = 0 ] && pass "every kernel patch checks a line it adds" ||
    fail "$_n kernel patches do not check a line they add"

# dom0 offers modifiers on a part with no LLC only with the ASYNC patch.
_k=$(sed -n 's/^#define BUS_ASYNC_NO_LLC[[:space:]]*\([01]\)$/\1/p' \
    "$ROOT/bin/swm-wl/wl_session.c")
_w=0; [ -f "$ROOT/kernel/patches/$ASYNC" ] && _w=1
[ "$_k" = "$_w" ] &&
    pass "BUS_ASYNC_NO_LLC is $_k, the ASYNC patch present: $_w" ||
    fail "BUS_ASYNC_NO_LLC is '$_k', the ASYNC patch present: $_w"

# The source a kernel was built from, when it is this tree's pin and
# patches (build/kernel/src/.pin, as the Makefile writes it): every
# checked line is in it.
# As the Makefile makes it: the pin's words, then the patches in C
# order, each name and digest, one space between words.
set -- $(cat "$ROOT/kernel/upstream")
_pin="$*"
for _p in "$ROOT"/kernel/patches/*.patch; do
	[ -f "$_p" ] || continue
	_pin="$_pin $(basename "$_p") $(sha256sum < "$_p" | cut -c1-64)"
done
_ver=$(cut -d' ' -f1 "$ROOT/kernel/upstream")
_src="$BUILDDIR/kernel/src/linux-$_ver"
if [ ! -f "$_src/Makefile" ] ||
    [ "$(cat "$BUILDDIR/kernel/src/.pin" 2>/dev/null)" != "$_pin" ]; then
	skip_note "no source extracted at this pin and these patches: make kernel" 2
else
	for _n in $PURGE $ASYNC; do
		_f=$(sed -n 's/^Check: \([^ ]*\) .*/\1/p' "$ROOT/kernel/patches/$_n")
		_t=$(sed -n 's/^Check: [^ ]* //p' "$ROOT/kernel/patches/$_n")
		[ -n "$_t" ] && grep -qF -- "$_t" "$_src/$_f" &&
		    pass "the extracted source carries $_n" ||
		    fail "the extracted source lacks $_n ($_f)"
	done
fi

tally_done
