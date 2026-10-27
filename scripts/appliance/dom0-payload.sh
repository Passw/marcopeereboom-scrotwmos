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
# dom0-payload.sh -- the dom0 runs three programs, and nothing else lands
# on it (doc/appliance-os.md, "Three programs, and nothing else").
# Sourced by the builds that make what the dom0 runs from: make pkg on the
# package's tree, make kernel-host on the image's.
#
# dom0_payload_why <root> <package|image>: 0 when the tree at root may be
# the dom0's; otherwise the reason on stdout and 1.  The status is the
# verdict: a caller runs it as a condition (set -e, which the builds use,
# does not stop it there) and refuses on 1.  The tree passes when
# usr/local/bin/swm-wl, usr/local/bin/swm-vmm and usr/local/bin/vmm-gfx
# are regular, executable and fully static ELF; no other file is an ELF
# or has an execute bit; nothing is setuid or setgid, nor writable by the
# group or others; no file is a kernel image (PE or bzImage), and
# usr/local/build/ is empty, the world's kernel store's mount point (the
# guests' kernels are the store's); nothing is a device node, FIFO
# or socket; nothing is a link but, in an image, /init naming
# usr/local/bin/swm-wl; a package holds only usr and etc at its top, as
# the image takes it (no INSTALL or REMOVE for xbps to run); and no path
# holds a newline.  It fails closed: a tool it needs missing, a file it
# cannot read, a directory it cannot search, and the tree is refused.

_dp_progs='./usr/local/bin/swm-vmm
./usr/local/bin/swm-wl
./usr/local/bin/vmm-gfx'

# The first four bytes of file as hex, or nothing.
_dp_magic() {
	od -An -tx1 -N4 "$1" | tr -d ' \n'
}

dom0_payload_why() {
	_dp_root=$1
	_dp_kind=$2
	case $_dp_kind in
	package|image) ;;
	*)	echo "dom0_payload_why: package or image, not '$_dp_kind'"
		return 1 ;;
	esac
	for _dp_t in find od readelf sort tr grep head readlink; do
		if ! command -v "$_dp_t" > /dev/null 2>&1; then
			echo "no $_dp_t to check the tree with"
			return 1
		fi
	done
	if [ ! -d "$_dp_root" ]; then
		echo "no tree at $_dp_root"
		return 1
	fi

	# Everything readable, every directory searchable: what cannot be
	# read cannot be checked.  find's own complaints fail it too.
	_dp_s=$(cd "$_dp_root" && find . ! -type l \( ! -perm -0400 -o \
	    \( -type d ! -perm -0100 \) \) -print 2>&1 | head -1)
	if [ -n "$_dp_s" ]; then
		echo "not all of the tree can be read: $_dp_s"
		return 1
	fi
	# A name with a newline would split every list below.
	_dp_s=$(cd "$_dp_root" && find . -name '*
*' -print | head -1)
	if [ -n "$_dp_s" ]; then
		echo "a path with a newline in it"
		return 1
	fi
	if [ "$_dp_kind" = package ]; then
		_dp_s=$(cd "$_dp_root" && find . -mindepth 1 -maxdepth 1 \
		    ! -name usr ! -name etc -print | LC_ALL=C sort | head -1)
		if [ -n "$_dp_s" ]; then
			echo "the package's top holds more than usr and etc:" \
			    "$_dp_s"
			return 1
		fi
	fi

	# The three, there, executable and fully static.
	for _dp_p in swm-wl swm-vmm vmm-gfx; do
		_dp_f=$_dp_root/usr/local/bin/$_dp_p
		if [ -L "$_dp_f" ] || [ ! -f "$_dp_f" ] || [ ! -x "$_dp_f" ]
		then
			echo "usr/local/bin/$_dp_p is not there as an" \
			    "executable file"
			return 1
		fi
		if [ "$(_dp_magic "$_dp_f")" != 7f454c46 ] ||
		    ! readelf -h "$_dp_f" > /dev/null 2>&1; then
			echo "usr/local/bin/$_dp_p is not an ELF"
			return 1
		fi
		_dp_ni=$(readelf -l "$_dp_f" | grep -c INTERP || true)
		_dp_nn=$(readelf -d "$_dp_f" | grep -c NEEDED || true)
		if [ "$_dp_ni" != 0 ] || [ "$_dp_nn" != 0 ]; then
			echo "usr/local/bin/$_dp_p is not fully static" \
			    "(INTERP=$_dp_ni DT_NEEDED=$_dp_nn)"
			return 1
		fi
	done

	# What can run: an execute bit anywhere on a file, or an ELF.
	_dp_x=$(cd "$_dp_root" && find . -type f \( -perm -0100 -o \
	    -perm -0010 -o -perm -0001 \) -print | LC_ALL=C sort)
	if [ "$_dp_x" != "$_dp_progs" ]; then
		echo "files with an execute bit beyond the three:" \
		    $(printf '%s\n' "$_dp_x" | grep -vxF "$_dp_progs" || true)
		return 1
	fi
	_dp_elf=$(cd "$_dp_root" && find . -type f -exec sh -c '
	    for f; do
		[ "$(od -An -tx1 -N4 "$f" | tr -d " \n")" = 7f454c46 ] &&
		    printf "%s\n" "$f"
	    done; true' _ {} + | LC_ALL=C sort)
	if [ "$_dp_elf" != "$_dp_progs" ]; then
		echo "ELF files beyond the three:" \
		    $(printf '%s\n' "$_dp_elf" | grep -vxF "$_dp_progs" || true)
		return 1
	fi

	# Nothing others or the group may write: the monitor trusts the
	# tree its verifier sits in only when no one but its owner can
	# change it, and a builder's umask must not decide that.
	_dp_s=$(cd "$_dp_root" && find . ! -type l \( -perm -0020 -o \
	    -perm -0002 \) -print | head -1)
	if [ -n "$_dp_s" ]; then
		echo "the group or others may write: $_dp_s"
		return 1
	fi
	_dp_s=$(cd "$_dp_root" && find . \( -perm -4000 -o -perm -2000 \) \
	    -print | head -1)
	if [ -n "$_dp_s" ]; then
		echo "setuid or setgid: $_dp_s"
		return 1
	fi
	_dp_s=$(cd "$_dp_root" && find . ! -type f ! -type d ! -type l \
	    -print | head -1)
	if [ -n "$_dp_s" ]; then
		echo "a device node, FIFO or socket: $_dp_s"
		return 1
	fi

	# Links: none in the package; the image's /init, to swm-wl.
	_dp_l=$(cd "$_dp_root" && find . -type l -print | LC_ALL=C sort)
	if [ "$_dp_kind" = image ]; then
		if [ "$_dp_l" != ./init ] ||
		    [ "$(readlink "$_dp_root/init")" != usr/local/bin/swm-wl ]
		then
			echo "links other than /init -> usr/local/bin/swm-wl:" \
			    $_dp_l
			return 1
		fi
	elif [ -n "$_dp_l" ]; then
		echo "a link in the package:" $_dp_l
		return 1
	fi

	# The guests' kernels are the world's kernel store's, mounted over an
	# empty usr/local/build/: none here, nor a kernel image anywhere (PE,
	# or a bzImage's HdrS at 0x202).
	_dp_b=$(cd "$_dp_root" && find ./usr/local/build -mindepth 1 \
	    -print 2> /dev/null | head -1)
	if [ -n "$_dp_b" ]; then
		echo "a file under usr/local/build, the kernel store's: $_dp_b"
		return 1
	fi
	_dp_k=$(cd "$_dp_root" && find . -type f -exec sh -c '
	    for f; do
		m=$(od -An -c -N2 "$f" | tr -d " \n")
		# A file shorter than 0x206 holds no bzImage header;
		# od says so, and it is not an error here.
		h=$(od -An -c -j514 -N4 "$f" 2> /dev/null | tr -d " \n")
		{ [ "$m" = MZ ] || [ "$h" = HdrS ]; } && printf "%s\n" "$f"
	    done; true' _ {} + | head -1)
	if [ -n "$_dp_k" ]; then
		echo "a kernel image in the dom0's tree: $_dp_k"
		return 1
	fi
	return 0
}
