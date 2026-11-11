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

# ta_pick.sh regressdir base user|root: test_appliance's legs a change
# runs (check-ta-pr), on one line, then the reason on stderr.  The change
# is git diff against the merge base with base, working tree included
# (TA_CHANGED, if set, instead).  The legs are TA_LEGS_ALL's.
#
# A path a binary a leg runs was built from (regressdir/<binary>.tadeps,
# ta_deps.sh) runs the legs that run that binary; test_appliance and
# mkkeys (main's fixtures) are every leg's.  A path a run reads, or its
# build, unbuilt, likewise (reads, below).  A path of test_appliance's in
# narrow runs, for that binary, only the legs given there: a short list,
# each line proven by the legs' coverage (doc/testing.md says how).  A doc
# runs none; a path in nothing above runs none.  A diff that fails is
# every leg.

B=$1
BASE=$2
MODE=$3
TOP=$(cd "$(dirname "$0")/.." && pwd)
ALL=$TA_LEGS_ALL

# binary: the legs that run it (all: every leg; root: every leg as root).
binaries='
test_appliance	all
mkkeys		all
swmtool-test	byol cli install
swmtool-nokey	cli
conf_check	plan byol install
xbps_standin	install
swm-vmm		install
runbox		root
keys_open_disk	root
'

# What a run or its build reads that no compiler named: a shell pattern.
reads='
regress/Makefile		all
regress/ta_deps.sh		all
regress/ta_pick.sh		all
regress/signify/*		all
installer/Makefile		all
lib/*/Makefile			all
mk/*				all
Makefile			all
scripts/appliance/read-boot-log.sh	install
scripts/mkfwmap.sh		byol cli install
kernel/*			byol cli install
bin/swm-backup/*		install
'

# Of test_appliance's: the legs whose run reaches the path (coverage).
narrow='
installer/upgrade.c		nicrom byol update passwd
installer/kernels.c		nicrom fill
'

# The words of table whose pattern matches path.
match() {
	echo "$2" | while read -r pat legs; do
		[ -n "$pat" ] || continue
		# shellcheck disable=SC2254
		case $1 in
		$pat)	echo "$legs" ;;
		esac
	done
}

if [ -n "${TA_CHANGED+x}" ]; then
	changed=$TA_CHANGED
elif ! changed=$(git -C "$TOP" diff --name-only --merge-base "$BASE"); then
	echo "$ALL"
	echo "git diff against $BASE failed: every leg" >&2
	exit 0
fi

why=
legs=$(for p in $changed; do
	case $p in
	*.md|*.[1578]|doc/*)
		continue ;;
	esac
	hit=$(match "$p" "$reads")
	n=$(match "$p" "$narrow")
	for b in $(echo "$binaries" | awk 'NF { print $1 }'); do
		[ -f "$B/$b.tadeps" ] && grep -qxF "$p" "$B/$b.tadeps" ||
		    continue
		if [ "$b" = test_appliance ] && [ -n "$n" ]; then
			hit="$hit $n"
		else
			hit="$hit $(match "$b" "$binaries")"
		fi
	done
	case " $hit " in
	*" root "*)
		[ "$MODE" = root ] && hit="$hit all" ;;
	esac
	for l in $hit; do
		case $l in
		all)	echo "$ALL" "#$p" ;;
		root)	;;
		*)	echo "$l" ;;
		esac
	done
done | tr ' ' '\n')

why=$(echo "$legs" | sed -n 's/^#//p' | head -1)
legs=$(echo "$legs" | grep -v '^#' | sort -u)
pick=
for l in $ALL; do
	echo "$legs" | grep -qx "$l" && pick="$pick $l"
done
echo "${pick# }"
[ -n "$why" ] && echo "every leg: $why" >&2
exit 0
