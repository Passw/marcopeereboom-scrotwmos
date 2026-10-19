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
# dom0 depend on, and those the guests' console on hvc0 depends on, are
# in the tree, each with the line the build checks in the patched
# source, a line the patch itself adds.  The patches are one series,
# numbered in the order they apply, applied to the one pinned source
# every kernel is built from (the host's, guest-std and netvm).  A
# kernel bump that drops one fails here; one that no longer applies
# fails the build.  The constant dom0 reads before it offers modifiers
# on a part with no LLC is 1 exactly when the ASYNC patch is here.  The
# guest kernels have no kexec, which the SHUTDOWN patch's kept device
# relies on.  The source a kernel was built from, when there is one, has
# every checked line.
#
# usage: test_kernel_patches.sh [builddir]

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export LC_ALL=C
. "$ROOT/regress/tally.sh"
BUILDDIR=${1:-$ROOT/build}
PLAN=15

# The patches, by name: what each keeps dom0's frame from.
PURGE=0001-i915-no-purge-of-a-shared-object.patch
ASYNC=0002-i915-ASYNC-kept-on-a-part-with-no-LLC.patch
# What each keeps a guest whose console is hvc0 from: losing every line
# before the console port is up; a panic spinning on a lock a stopped
# CPU holds; losing "reboot: Power down" to the core's reset; init
# started before the console port is, with no stdin, stdout or stderr.
HVCLIST=0003-virtio_console-the-console-port-listed-before-hvc.patch
PANIC=0004-virtio_console-a-panic-waits-a-bounded-time.patch
SHUTDOWN=0005-virtio_console-the-console-port-kept-at-shutdown.patch
BOOTWAIT=0006-virtio_console-the-console-port-waited-for-at-boot.patch
NAMED="$PURGE $ASYNC $HVCLIST $PANIC $SHUTDOWN $BOOTWAIT"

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

for _n in $NAMED; do
	_p="$ROOT/kernel/patches/$_n"
	if [ ! -f "$_p" ]; then
		fail "$_n is not in kernel/patches"
	elif _why=$(check_line "$_p") && [ -n "$_why" ]; then
		fail "$_n: $_why"
	else
		pass "$_n: the build checks a line it adds"
	fi
done

# Every patch in the tree, these six or another, has such a line.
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

# The SHUTDOWN patch leaves a console's device as it is at power-off and
# restart, and resets it only under a kexec, whose next kernel must find
# it reset.  The guest kernels have no kexec at all: guest-std's
# fragment says so, netvm's is merged over it and must not turn it back
# on, and the build checks each .config against them
# (scripts/kconfig-check.sh).  A guest that gains kexec gets the reset
# the patch keeps for it; this says it has none to need.
_g="$ROOT/kernel/guest-std.fragment"
if grep -qx '# CONFIG_KEXEC is not set' "$_g" &&
    grep -qx '# CONFIG_KEXEC_FILE is not set' "$_g" &&
    ! grep -q '^CONFIG_KEXEC' "$ROOT/kernel/netvm.fragment"; then
	pass "the guest kernels, guest-std and netvm, have no kexec"
else
	fail "a guest kernel may have kexec (guest-std or netvm fragment)"
fi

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
	_why="no source extracted at this pin and these patches: make kernel"
	skip_note "$_why" 6
else
	for _n in $NAMED; do
		_f=$(sed -n 's/^Check: \([^ ]*\) .*/\1/p' "$ROOT/kernel/patches/$_n")
		_t=$(sed -n 's/^Check: [^ ]* //p' "$ROOT/kernel/patches/$_n")
		[ -n "$_t" ] && grep -qF -- "$_t" "$_src/$_f" &&
		    pass "the extracted source carries $_n" ||
		    fail "the extracted source lacks $_n ($_f)"
	done
fi

tally_done
