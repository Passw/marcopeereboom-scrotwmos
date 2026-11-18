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
# ct_root.sh -- a container's root of this host's runit, dash and
# coreutils, sourced by test_ct_boot.sh and test_ct_rootless.sh: root_make
# (its one service printing "hello" each second, at its finish a file on
# /data), image_make (ids 0 up, an rc.local writing what the seed told it
# to /var/seeded), prog_put (a program and its libraries).  Each uses the
# caller's RANGE.
#

# The root t1: the host's programs and their libraries, a service.
root_make() {
	_r=$1
	mkdir -p "$_r/etc/runit/runsvdir/default" "$_r/etc/sv/hello" \
	    "$_r/usr/bin" "$_r/usr/lib" "$_r/proc" "$_r/sys" "$_r/dev" \
	    "$_r/run" "$_r/tmp" "$_r/var/tmp" "$_r/data" "$_r/root"
	ln -s usr/bin "$_r/bin"
	ln -s usr/bin "$_r/usr/sbin"
	ln -s usr/lib "$_r/lib"
	ln -s usr/lib "$_r/lib64"
	ln -s lib "$_r/usr/lib64"
	for _p in runsvdir runsv sv sh dash sleep cat id hostname ls touch \
	    mount umount unshare tty; do
		_f=$(command -v "$_p") || return 1
		case $_f in /*) ;; *) return 1 ;; esac
		cp -L "$_f" "$_r/usr/bin/$_p"
		ldd "$_f" 2>/dev/null | awk '/\// { print $(NF - 1) }' |
		    while read -r _l; do
			[ -e "$_r/usr/lib/${_l##*/}" ] ||
			    cp -L "$_l" "$_r/usr/lib/"
		done
	done
	echo "root:x:0:0::/root:/bin/sh" > "$_r/etc/passwd"
	echo "root:x:0:" > "$_r/etc/group"
	echo "t1-root" > "$_r/etc/marker"
	printf '#!/bin/sh\nwhile :; do echo hello; sleep 1; done\n' > \
	    "$_r/etc/sv/hello/run"
	printf '#!/bin/sh\ntouch /data/finished\n' > "$_r/etc/sv/hello/finish"
	chmod 755 "$_r/etc/sv/hello/run" "$_r/etc/sv/hello/finish"
	ln -s /run/runit/supervise.hello "$_r/etc/sv/hello/supervise"
	ln -s /etc/sv/hello "$_r/etc/runit/runsvdir/default/hello"
	chown -hR "${2:-$RANGE}:${2:-$RANGE}" "$_r"
}

# ct create's image: t1's programs, ids 0 up, an rc.local that writes
# what the seed told it where the test reads it.
image_make() {
	root_make "$1" 0 || return 1
	mkdir -p "$1/var"
	_s='"$SWMSEED_DIR"'
	printf '#!/bin/sh\ncat %s/hostname %s/user %s/authorized_keys > %s\n' \
	    "$_s" "$_s" "$_s" /var/seeded > "$1/etc/rc.local"
	chmod 755 "$1/etc/rc.local"
	# Its first boot's: no hello in a created container.
	rm "$1/etc/runit/runsvdir/default/hello"
}

# A program and its libraries, from this host or $B, into the root $1.
prog_put() {
	_f=$2
	cp -L "$_f" "$1/usr/bin/${_f##*/}" || return 1
	ldd "$_f" 2>/dev/null | awk '/\// { print $(NF - 1) }' |
	    while read -r _l; do
		[ -e "$1/usr/lib/${_l##*/}" ] || cp -L "$_l" "$1/usr/lib/"
	done
}
