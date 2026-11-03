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
# The build is make musl-dom0's chroot (the Makefile's musl_chroot): the
# tree bound in, make.  The binds and the build are in a mount namespace
# of the run's own, the build in a tmpfs over the root's /tmp: another
# run's, from this tree or another, is not seen, and they go with the run.
# The binary is static, so it runs on the host as it is.
#
# usage: sudo -n sh regress/test_vmm_brk_musl.sh
#   env: MUSLROOT   the musl chroot   (default ~/musl-dev)
#        FAIL_ON_SKIP=1 turns a missing root or musl root into a failure

if [ "$(id -u)" -eq 0 ] && [ -z "${VMM_BRK_MUSL_NS:-}" ]; then
	VMM_BRK_MUSL_NS=1 exec unshare -m --propagation private sh "$0" "$@"
fi

T="$(cd "$(dirname "$0")" && pwd)/tally.sh"
PLAN=6
. "$T"

REPO=$(cd "$(dirname "$0")/.." && pwd -P)
_home=$HOME
[ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
MUSLROOT=${MUSLROOT:-$_home/musl-dev}
# The run's build directory in the root, on its tmpfs.
BD=/tmp/build
BIN=$MUSLROOT$BD/regress/test_vmm_brk

echo "=== test_vmm_brk under musl ($MUSLROOT) ==="
[ "$(id -u)" -eq 0 ] || skip "needs root for the chroot build"
[ -x "$MUSLROOT/usr/bin/gcc" ] || skip "no musl toolchain at $MUSLROOT"

# The tree and the kernel filesystems bound in, the build's tmpfs: the
# namespace's, gone with it.  A clean build every time: the flags are not
# a make dependency.
for pair in "$REPO:/scrotwmos" "/dev:/dev" "/proc:/proc"; do
	mkdir -p "$MUSLROOT${pair#*:}"
	mount --bind "${pair%:*}" "$MUSLROOT${pair#*:}" || exit 1
done
mount -t tmpfs -o mode=1777 test_vmm_brk_musl "$MUSLROOT/tmp" || exit 1
chroot "$MUSLROOT" /bin/sh -eu -c '
	unset LD_PRELOAD
	make -C /scrotwmos/regress '"$BD"'/regress/test_vmm_brk \
	    BUILDDIR='"$BD"' CC="cc -static"
'
_rc=$?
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
