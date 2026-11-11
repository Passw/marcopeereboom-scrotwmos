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

# ta_deps.sh builddir binary: the tree's files the binary (its path in
# builddir) was built from, one a line, from the tree's root, as its own
# build said them: the command it keeps (binary.cmd) asked again for its
# sources' headers (-MM), each object it links by its compiler's
# dependency file, and each archive member the link took (binary.map,
# -Wl,-Map) by its own; of an archive of the tree's linked with no map,
# every member.  ta_pick.sh reads these.

set -e
R=$1
BIN=$2
TOP=$(cd "$(dirname "$0")/.." && pwd)
cmd=$(cat "$BIN.cmd")
# Where the link ran, for the sources it compiles itself.
here=${BIN#"$R"/}
here=${here%/*}

# A dependency file's paths, from the directory its compiler ran in: the
# object's own directory in the tree (obj/ dropped), else the one its
# source is in (installer's objects are made in installer/).
dfile() {
	rel=${1#"$R"/}
	dir=${rel%/*}
	dir=${dir%/obj}
	deps=$(sed -e 's/\\$//' -e 's/^[^ ]*: *//' -e '/^$/d' "$1" | tr ' ' '\n' |
	    sed -e '/:$/d' -e '/^$/d')
	src=$(echo "$deps" | sed -n 1p)
	for d in "$dir" installer regress; do
		if [ -f "$TOP/$d/$src" ]; then
			dir=$d
			break
		fi
	done
	echo "$deps" | sed "s|^\([^/]\)|$TOP/$dir/\1|"
}

# An object: its dependency file, or its compiler's source when it has
# none (the vendored signify objects, from their own command).
obj() {
	if [ -f "${1%.o}.d" ]; then
		dfile "${1%.o}.d"
	elif [ -f "$1.cmd" ]; then
		s=$(tr ' ' '\n' < "$1.cmd" | grep '\.c$' | tail -1)
		case $s in
		/*)	echo "$s" ;;
		*)	echo "$TOP/installer/$s" ;;
		esac
	fi
}

{
	# Sources compiled in the link itself: their headers, asked again.
	case $cmd in
	*.c\ *|*.c)
		(cd "$TOP/$here" && eval "$(echo "$cmd" |
		    sed -e 's# -o [^ ]*# -MM -o -#' -e 's# -Wl,-Map=[^ ]*##')" \
		    2>/dev/null) | sed -e 's/\\$//' -e 's/^[^ ]*: *//' |
		    tr ' ' '\n' | sed -e '/^$/d' -e "s|^\([^/]\)|$TOP/$here/\1|"
		;;
	esac
	for o in $(echo "$cmd" | tr ' ' '\n' | grep '\.o$'); do
		obj "$o"
	done
	if [ -f "$BIN.map" ]; then
		sed -n 's|^ *\(/[^ (]*\.a\)(\([^)]*\.o\)).*|\1 \2|p' \
		    "$BIN.map" | sort -u | while read -r a m; do
			obj "${a%/*}/$m"
		done
	else
		L=$(echo "$cmd" | tr ' ' '\n' | sed -n 's/^-L//p')
		for a in $(echo "$cmd" | tr ' ' '\n' | grep '^/.*\.a$') \
		    $(for l in $(echo "$cmd" | tr ' ' '\n' | sed -n 's/^-l//p'); do
			for d in $L; do
				[ -f "$d/lib$l.a" ] && echo "$d/lib$l.a"
			done
		    done); do
			for m in $(ar t "$a"); do
				obj "${a%/*}/$m"
			done
		done
	fi
} | while read -r f; do
	realpath -m "$f"
done | sed -n "s|^$TOP/||p" | grep -v '^build/' | sort -u
