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
# prefix-gone.sh -- the libraries of the static stack whose stamp says
# built while what their build installed is no longer in the prefix.
#
# mk/agent.mk builds each library of bin/swm-wl/upstream into out/prefix,
# and writes out/<name>.stamp last.  With the stamp it writes
# out/<name>.files: each file the build installed, by its path under the
# prefix.  A stamp stands for its library only while every one of those
# files is there: a prefix emptied or cut short under its stamps must
# build again, not be linked against.  A stamp with no list is a build
# from before the lists, and is held for one whose files are gone.
#
# Usage:
#     prefix-gone.sh out name ...
#
# Prints each name whose stamp is in out and whose files are not all
# in out/prefix, one a line, and says on stderr what is missing.  A name
# with no stamp is not built, and is left to make.  mk/agent.mk runs it
# in the build root; the top Makefile from the host, on the root's out.
#

set -u

[ $# -ge 1 ] || { echo "usage: prefix-gone.sh out name ..." >&2; exit 2; }
OUT=$1
shift

for n; do
	[ -f "$OUT/$n.stamp" ] || continue
	if [ ! -s "$OUT/$n.files" ]; then
		echo "agent: $n: built, but no list of what it installed:" \
		    "built again" >&2
		echo "$n"
		continue
	fi
	gone=0
	first=
	while IFS= read -r f; do
		[ -e "$OUT/prefix/$f" ] || [ -L "$OUT/prefix/$f" ] && continue
		gone=$((gone + 1))
		[ -n "$first" ] || first=$f
	done < "$OUT/$n.files"
	[ "$gone" -eq 0 ] && continue
	echo "agent: $n: $gone of the files it installed are gone from" \
	    "the prefix ($first first): built again" >&2
	echo "$n"
done
exit 0
