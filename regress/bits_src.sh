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
# bits_src.sh -- the source tree bits.sh provisions from, sourced by the
# install suites (test_boot.sh, test_install.sh).  The dom0 compositor is
# the fully-static musl swm-wl from the musl root; there is no glibc dom0
# build.  The suites stage it, with everything else bits.sh
# takes, into their own work directory, as mk-installer.sh stages its
# tree, and never write the checkout's build/.  Needs ROOT set.

_bs_home=$HOME
[ -n "${SUDO_USER:-}" ] && _bs_home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
MUSL_DOM0_WL=${MUSLROOT:-$_bs_home/musl-dev}/muslbuild/bin/swm-wl/dom0/swm-wl

# musl_dom0_why: why the musl dom0 swm-wl cannot be used, or nothing.
# It must be there, fully static (the desert has no ld-musl), and no
# older than the sources it is built from, or a test of it would prove
# old code.
musl_dom0_why() {
	if [ ! -x "$MUSL_DOM0_WL" ]; then
		echo "no musl dom0 swm-wl" \
		    "(sudo sh scripts/appliance/mk-musl-swmwl.sh)"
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
		    "(sudo sh scripts/appliance/mk-musl-swmwl.sh)"
	fi
}

# bits_src_why <dir> <base>: stage bits.sh's inputs for base (dom0|byol)
# under dir.  Prints why it failed, or nothing.
bits_src_why() {
	_bs_why=$(musl_dom0_why)
	if [ -n "$_bs_why" ]; then
		echo "$_bs_why"
		return
	fi
	# What bits.sh reads: its preflight, its tar list and start-swm.
	_bs_files="build/bin/scrotwmd/scrotwmd build/kernel/index \
	    build/kernel/index.sig kernel/keys/kernel.pub \
	    scripts/kernel-verify.sh scripts/start-swm.sh"
	[ "$2" = dom0 ] || _bs_files="$_bs_files build/bin/swm-wl/swm-wl \
	    build/bin/swm-x11/swm-x11 build/bin/swm-web/swm-web \
	    build/bin/scrotwmctl/scrotwmctl build/installer/swmtool \
	    build/vmm/swm-vmm"
	for _bs_f in $_bs_files \
	    $(cd "$ROOT" && ls build/kernel/Image-guest-std-* 2>/dev/null); do
		if ! mkdir -p "$1/$(dirname "$_bs_f")" ||
		    ! cp -p "$ROOT/$_bs_f" "$1/$_bs_f"; then
			echo "cannot stage $_bs_f"
			return
		fi
	done
	if ! mkdir -p "$1/build/bin/swm-wl/dom0" ||
	    ! cp -p "$MUSL_DOM0_WL" "$1/build/bin/swm-wl/dom0/swm-wl"; then
		echo "cannot stage the musl dom0 swm-wl"
	fi
}
