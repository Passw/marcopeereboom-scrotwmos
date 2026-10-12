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
# version.sh -- the build's version, said one way by every part of it.
#
#   version.sh       the version
#   version.sh -d    the commit's date, YYYY-MM-DD (UTC)
#
# release/VERSION is the one place the release is set.  A release is a
# commit tagged v<VERSION>, its tree clean: its version is VERSION alone.
# Anything else -- a nightly, a dev build -- is not a release, and says
# its commit: VERSION+g<hash>, and .dirty when the tree has changes.  A
# commit tagged v<another version> is refused: the tag and VERSION do
# not agree, and the build would say one release and be another.

set -u
cd "$(dirname "$0")/.." || exit 1
v=$(cat release/VERSION) || exit 1

if [ "${1:-}" = -d ]; then
	TZ=UTC git log -1 --format=%cd --date=format-local:%Y-%m-%d \
	    2>/dev/null || date -u +%Y-%m-%d
	exit 0
fi

if ! h=$(git rev-parse --short=12 HEAD 2>/dev/null); then
	echo "$v+nogit"
	exit 0
fi
rel=0
for t in $(git tag --points-at HEAD --list 'v*'); do
	if [ "$t" != "v$v" ]; then
		echo "version.sh: HEAD is tagged $t, release/VERSION is $v:" \
		    "they must agree" >&2
		exit 1
	fi
	rel=1
done
dirty=
git diff --quiet HEAD -- 2>/dev/null || dirty=.dirty
if [ $rel = 1 ] && [ -z "$dirty" ]; then
	echo "$v"
else
	echo "$v+g$h$dirty"
fi
