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

# test_vmm_brk_musl.sh -- test_vmm_brk built static against musl, in the
# musl root, and run under the VMM's real filter.
#
# musl's own malloc maps memory and has no brk mode, so a musl swm-vmm
# dies under its filter on its first large allocation.  This proves the
# brk heap (vmm/brk_malloc.h over the vendored dlmalloc) removes that:
# the binary is fully static, it carries no musl allocator at all, and
# every leg of test_vmm_brk runs to its end under the filter -- the
# libc legs too, which on musl are writev, pwritev2 and tkill as well as fstat.
#
# The build is make musl-dom0's chroot (the Makefile's musl_chroot):
# bind the tree in, make, unbind.  The binary is static, so it runs on the
# host as it is.
#
# usage: sudo -n sh regress/test_vmm_brk_musl.sh
#   env: MUSLROOT   the musl chroot   (default ~/musl-dev)
#        FAIL_ON_SKIP=1 turns a missing root or musl root into a failure

T="$(cd "$(dirname "$0")" && pwd)/tally.sh"
PLAN=6
. "$T"

REPO=$(cd "$(dirname "$0")/.." && pwd -P)
_home=$HOME
[ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
MUSLROOT=${MUSLROOT:-$_home/musl-dev}
# This tree's directory in the root (the top Makefile's MUSL_TBD).
BD=/muslbuild/tree$REPO
BIN=$MUSLROOT$BD/regress/test_vmm_brk

echo "=== test_vmm_brk under musl ($MUSLROOT) ==="
[ "$(id -u)" -eq 0 ] || skip "needs root for the chroot build"
[ -x "$MUSLROOT/usr/bin/gcc" ] || skip "no musl toolchain at $MUSLROOT"

# Bind the tree and the kernel filesystems in; unbind on any exit.  The
# trap is armed before the first mount, as in the Makefile's musl_chroot.
mounted=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	for m in $mounted; do
		umount "$m" 2>/dev/null || umount -l "$m" 2>/dev/null || true
	done
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
for pair in "$REPO:/scrotwmos" "/dev:/dev" "/proc:/proc"; do
	src=${pair%:*}
	dst="$MUSLROOT${pair#*:}"
	mkdir -p "$dst"
	if mountpoint -q "$dst"; then
		echo "test_vmm_brk_musl: $dst already mounted" >&2
		exit 1
	fi
	mount --bind "$src" "$dst" || exit 1
	mounted="$dst $mounted"
done

# A clean build every time: the flags are not a make dependency.
chroot "$MUSLROOT" /bin/sh -eu -c '
	unset LD_PRELOAD
	rm -f '"$BD"'/regress/test_vmm_brk '"$BD"'/vmm/brk_dlmalloc.o
	make -C /scrotwmos/regress '"$BD"'/regress/test_vmm_brk \
	    BUILDDIR='"$BD"' CC="cc -static"
'
_rc=$?
cleanup
mounted=""
if [ "$_rc" -ne 0 ] || [ ! -x "$BIN" ]; then
	fail "the musl build" "chroot make exited $_rc"
	tally_done
fi

# Fully static: no interpreter, no DT_NEEDED.  Read the header first, so
# a corrupt file cannot pass as one with no INTERP.
if readelf -h "$BIN" >/dev/null 2>&1 &&
    ! readelf -l "$BIN" | grep -q INTERP &&
    ! readelf -d "$BIN" 2>/dev/null | grep -q NEEDED; then
	pass "the musl test binary is fully static"
else
	fail "the musl test binary is not fully static"
fi

# musl's allocator is absent, and ours is present.  One stray libc call
# that reaches musl's malloc would pull these in and map memory.
_musl=$(nm "$BIN" 2>/dev/null | grep -E \
    ' (__libc_malloc_impl|__libc_malloc|__simple_malloc|__malloc_context)$')
if [ -z "$_musl" ]; then
	pass "no musl allocator is linked"
else
	fail "musl's allocator is linked" "$_musl"
fi
if nm "$BIN" | grep -q ' T brk_morecore$' &&
    nm "$BIN" | grep -q ' T malloc$'; then
	pass "the brk heap is the malloc in the binary"
else
	fail "the brk heap is not the malloc in the binary"
fi
# musl's atexit calls __libc_calloc, its internal calloc, which brings
# musl's allocator with it.  The test calls atexit, so the reference is
# linked; brk_malloc.c defines __libc_calloc.  A musl that renames the
# call would pull its allocator back in, and the check above fails.
if nm "$BIN" | grep -q ' T atexit$' &&
    nm "$BIN" | grep -q ' T __libc_calloc$'; then
	pass "atexit is linked, and __libc_calloc is the brk heap's"
else
	fail "atexit or the brk heap's __libc_calloc is not in the binary"
fi

OUT=$("$BIN" 2>&1)
_rc=$?
printf '%s\n' "$OUT" | sed 's/^/  | /'
if [ "$_rc" -eq 0 ]; then
	pass "test_vmm_brk (musl) exits 0"
else
	fail "test_vmm_brk (musl) exits $_rc"
fi
if printf '%s\n' "$OUT" | grep -q '^test_vmm_brk: 28 legs, 0 failed$'; then
	pass "all twenty-eight legs ran to their end under the filter"
else
	fail "not all twenty-eight legs ran to their end under the filter"
fi

tally_done
