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
# musl_dom0.sh -- the fully-static musl dom0 swm-wl from the musl root,
# sourced by the dom0 suites (test_dom0_*.sh): where it is, and whether it
# can be used.  There is no glibc dom0 build (a367365).  Needs ROOT set.

_bs_home=$HOME
[ -n "${SUDO_USER:-}" ] && _bs_home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
# This tree's, in its own directory in the root (the top Makefile's
# MUSL_TBD), named by the tree's path.
MUSL_DOM0_WL=${MUSLROOT:-$_bs_home/musl-dev}/muslbuild/tree$(cd "$ROOT" &&
    pwd -P)/bin/swm-wl/dom0/swm-wl

# musl_dom0_why: why the musl dom0 swm-wl cannot be used, or nothing.
# It must be there, fully static (the desert has no ld-musl), built from
# this tree (its directory is named by this tree's path) and no older
# than its sources, or a test of it would prove other code.
musl_dom0_why() {
	if [ ! -x "$MUSL_DOM0_WL" ]; then
		echo "no musl dom0 swm-wl" \
		    "(make musl-dom0)"
		return
	fi
	_bs_ni=$(readelf -l "$MUSL_DOM0_WL" 2>/dev/null | grep -c INTERP)
	_bs_nn=$(readelf -d "$MUSL_DOM0_WL" 2>/dev/null | grep -c NEEDED)
	if [ "$_bs_ni" != 0 ] || [ "$_bs_nn" != 0 ]; then
		echo "the musl dom0 swm-wl is not fully static" \
		    "(INTERP=$_bs_ni DT_NEEDED=$_bs_nn)"
		return
	fi
	_bs_stale=$(cd "$ROOT" && find bin/swm-wl lib -type f \
	    \( -name '*.[ch]' -o -name Makefile \) -newer "$MUSL_DOM0_WL" |
	    head -1)
	if [ -n "$_bs_stale" ]; then
		echo "the musl dom0 swm-wl is older than $_bs_stale" \
		    "(make musl-dom0)"
	fi
}
