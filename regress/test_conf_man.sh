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

# test_conf_man.sh -- every keyword the configuration reads is in
# scrotwmos.conf(5): each name of configopt[] (lib/libswm/config.c) has
# its own .It entry; one read and ignored (no handler) or gone (refused,
# marked so) is named in the page at least.  And the page's example
# lines, in its order, are a configuration libswm takes (conf_check):
# the two that show the grammar's shape are left out, and term and lock,
# swm-wl's own programs, which conf_check does not make, come first.
# No root; build/regress/conf_check.
#
# Usage: sh test_conf_man.sh

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"

PLAN=3
CONF=$ROOT/lib/libswm/config.c
MAN=$ROOT/lib/libswm/scrotwmos.conf.5

# The table's rows: name, then "said" for one read and ignored or gone.
rows=$(awk '/^struct config_option configopt\[\] = \{/ { t = 1; next }
    t && /^};/ { exit }
    t && match($0, /^[ \t]*\{ *"[a-z][a-z0-9_]*"/) {
	n = substr($0, RSTART, RLENGTH); sub(/^[^"]*"/, "", n); sub(/"$/, "", n)
	print n, ($0 ~ /NULL,/ || $0 ~ /\/\* gone \*\//) ? "said" : "entry"
    }' "$CONF")
n=$(printf '%s\n' "$rows" | grep -c . || true)
if [ "$n" -ge 100 ]; then
	pass "configopt[] read: $n keywords"
else
	fail "configopt[] read: $n keywords (the table moved?)"
fi

missing=$(printf '%s\n' "$rows" | while read -r k how; do
	if [ "$how" = entry ]; then
		grep -qE "^\.It Ic $k( |\$)" "$MAN" || echo "$k"
	else
		grep -qE "^\.Ic $k( |\$)" "$MAN" || echo "$k"
	fi
done)
if [ -z "$missing" ]; then
	pass "every keyword is in scrotwmos.conf(5)"
else
	echo "    not in the page:" $missing
	fail "every keyword is in scrotwmos.conf(5)"
fi

# The page's example lines: each configuration line of a literal block
# (.Bd -literal to .Ed) of the page's source, in order, its roff escapes
# undone.  At least 40, or the extraction found nothing to prove.
CHECK=${BUILDDIR:-$ROOT/build}/regress/conf_check
EX=$(mktemp "${TMPDIR:-/tmp}/conf_man.XXXXXX") || exit 1
trap 'rm -f "$EX"' EXIT
{
	printf 'session_default = host\nprogram[term] = foot\n'
	printf 'program[lock] = true\n'
	awk '/^\.Bd -literal/ { lit = 1; next } /^\.Ed/ { lit = 0; next }
	    lit && !/^\./ {
		gsub(/\\&/, ""); gsub(/\\e/, "\\"); print
	    }' "$MAN" |
	    grep -E '^[a-z][a-z0-9_]*(\[.*\])?[ 	]*[-+]?=' |
	    grep -v -e 'keyword\[selector\]' -e '= combo$'
} > "$EX"
n=$(($(grep -c . "$EX") - 3))
if [ ! -x "$CHECK" ]; then
	fail "the page's examples: no $CHECK (make -C regress)"
elif [ "$n" -lt 40 ]; then
	fail "the page's examples: $n lines found, the extraction is wrong"
elif out=$("$CHECK" "$EX" 2>&1); then
	pass "the page's $n example lines are a configuration"
else
	echo "    $out"
	fail "the page's example lines are a configuration"
fi

tally_done
