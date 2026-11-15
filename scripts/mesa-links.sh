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
# mesa-links.sh -- what one static binary of the one Mesa build links
# (doc/design-vm-guest-gpu.md, "The static Mesa: native context and
# Venus", what each binary links).
#
# The Mesa build holds iris, anv, zink, the Venus driver and the
# native-context backend; each binary must link only the drivers it
# calls.  swm-wl (dom0's compositor) and vmm-gfx: none of zink and none
# of the Venus driver.  scrotwmd (the guest's agent): iris, zink and the
# Venus driver, and none of anv.  None: a vtest socket client, or
# RenderDoc or a Vulkan loader named to load.  The Makefile runs it on
# each binary it links; test_build.sh on binaries built to break it.
#
# Usage:
#     mesa-links.sh -z zink.a [-z zink.a ...] -v venus.a role binary
#
# role is swm-wl, vmm-gfx or scrotwmd.  The archives are zink's own
# (libzink.a and libzinkwinsys.a, the Mesa build tree's) and the Venus
# driver's (libvulkan_virtio.a): a static link makes their hidden names
# local, so a binary's names are held against what the archives define.
# zink's archive also carries the Vulkan dispatch tables that every
# Mesa Vulkan driver compiles in (vk_*), and those are not zink's.
#
# The binary's symbols are read unstripped, local ones too (nm).  The
# checks the Makefile already makes (static, no dlopen, iris where it
# belongs) are its own; these are what the Mesa for a guest adds.
#

set -e

usage() {
	echo "usage: mesa-links.sh -z zink.a [-z ...] -v venus.a" \
	    "swm-wl|vmm-gfx|scrotwmd binary" >&2
	exit 2
}

ZINK=
VENUS=
while getopts v:z: ch; do
	case $ch in
	v)	VENUS=$OPTARG ;;
	z)	ZINK="$ZINK $OPTARG" ;;
	*)	usage ;;
	esac
done
shift $((OPTIND - 1))
[ $# -eq 2 ] && [ -n "$ZINK" ] && [ -n "$VENUS" ] || usage
ROLE=$1
BIN=$2
case $ROLE in
swm-wl|vmm-gfx|scrotwmd) ;;
*)	usage ;;
esac

die() {
	echo "$ROLE: $*" >&2
	exit 1
}

for a in $ZINK $VENUS; do
	nm -g --defined-only "$a" 2> /dev/null | grep -q " [A-Z] " ||
	    die "nm reads no names from $a"
done
NAMES=$(nm "$BIN" 2> /dev/null | awk '{ print $NF }') ||
    die "nm cannot read $BIN"
printf '%s\n' "$NAMES" | grep -qx main || die "nm cannot read $BIN's symbols"

# has name: the binary has it, defined or not, local or global.
has() {
	printf '%s\n' "$NAMES" | grep -qx -- "$1"
}

# shared filter archive...: the archives' defined global names that pass
# filter (an awk pattern on the name) which the binary has too.
shared() {
	_f=$1
	shift
	{
		nm -g --defined-only "$@" 2> /dev/null |
		    awk "NF == 3 && $_f { print \"A\", \$3 }"
		printf '%s\n' "$NAMES" | sed 's/^/B /'
	} | awk '$1 == "A" { a[$2] = 1; next } ($2 in a) && !s[$2]++ \
	    { print $2 }' | head -5
}

# Each has its own: no binary holds a vtest socket client, of libvdrm
# (native context) or of the Venus driver.
for s in vdrm_vpipe_connect connect_sock vtest_connect_socket \
    vn_renderer_create_vtest; do
	! has "$s" || die "has $s: a vtest socket client"
done
! grep -qa 'librenderdoc' "$BIN" || die "names librenderdoc to load"
! grep -qa 'libvulkan\.so' "$BIN" || die "names a Vulkan loader to load"

x=$(shared '$3 !~ /^vk_/' $ZINK)
case $ROLE in
scrotwmd)
	[ -n "$x" ] || die "has none of zink's archive"
	for s in zink_create_screen swm_zink swm_vk_proc \
	    vk_icdGetInstanceProcAddr; do
		has "$s" || die "has no $s: zink without its Vulkan"
	done
	[ -n "$(shared '$3 ~ /^vn_/' $VENUS)" ] ||
	    die "has none of the Venus driver's archive"
	! printf '%s\n' "$NAMES" | grep -q '^anv_' ||
	    die "has anv in it: vmm-gfx's alone"
	;;
*)
	[ -z "$x" ] || die "has zink in it: the guest's alone ($(echo $x))"
	x=$(shared '$3 ~ /^vn_/' $VENUS)
	[ -z "$x" ] || die "has the Venus driver in it: the guest's" \
	    "alone ($(echo $x))"
	;;
esac
exit 0
