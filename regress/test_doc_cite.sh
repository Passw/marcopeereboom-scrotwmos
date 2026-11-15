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

# test_doc_cite.sh -- doc_cite.sh on a small tree of its own: each form
# of citation that names what its doc holds passes, and each that does
# not is said on its line; then every tracked file of the tree that
# names a .md, which must have no broken citation.  No root.
#
# Usage: sh test_doc_cite.sh

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"

PLAN=4
CITE=$ROOT/regress/doc_cite.sh
# The fixtures name their docs a.$m: written out, this file would cite
# docs the tree does not have.
m=md

T=$(mktemp -d /tmp/doccite.XXXXXX) || exit 1
trap 'rm -rf "$T"' EXIT
mkdir "$T/doc" "$T/src"
cat > "$T/doc/a.$m" <<EOF
# A doc: step 4

## The shape (decision 1)

**The lead.**  A paragraph.

- **An item.**  A list item.

\`\`\`
## Not a heading
\`\`\`

## Decisions

1. **One.**
2. **Two.**
EOF
cp "$T/doc/a.$m" "$T/doc/a-b.$m"

cat > "$T/src/good.c" <<EOF
/*
 * (doc/a.$m, "The shape") and (doc/a.$m, "The shape (decision 1)");
 * a.$m "The lead" and (a.$m, "An item"), over lines (doc/a.$m,
 * "The
 * shape"), at a hyphen (doc/a-
 * b.$m, "The lead") and from here (../doc/a.$m, "A doc: step 4").
 * Numbers: doc/a.$m, decisions 1 and 2; doc/a.$m, decision 1 to 2;
 * doc/a.$m, step 4; doc/a.$m, nothing else; doc/a.$m alone.
 */
EOF
printf '# doc/a.%s,\n# "An item"\n' $m > "$T/src/good.sh"

cat > "$T/src/bad.c" <<EOF
/*
 * doc/a.$m, "Not a heading"
 * doc/a.$m, "The shape (decision"
 * doc/a.$m, decisions 2 and 3
 * doc/a.$m, rule 1
 * doc/b.$m, "Anything"
 * a.$m "No lead" and over lines (doc/a.$m,
 * "The
 * shapes"), at a hyphen (doc/a-
 * b.$m, "No lead"), from here (../doc/a.$m, "A dog"), doc/a.$m,
 * step 3
 */
EOF

out=$(sh "$CITE" "$T" src/good.c src/good.sh 2>&1)
if [ $? -eq 0 ] && [ -z "$out" ]; then
	pass "each form that names what its doc holds passes"
else
	fail "a good citation refused" "$out"
fi

out=$(sh "$CITE" "$T" src/bad.c 2>&1)
rc=$?
want="src/bad.c:2: doc/a.$m \"Not a heading\" not found
src/bad.c:3: doc/a.$m \"The shape (decision\" not found
src/bad.c:4: doc/a.$m decision 3 not found
src/bad.c:5: doc/a.$m rule 1 not found
src/bad.c:6: doc/b.$m not found
src/bad.c:7: doc/a.$m \"No lead\" not found
src/bad.c:7: doc/a.$m \"The shapes\" not found
src/bad.c:9: doc/a-b.$m \"No lead\" not found
src/bad.c:10: doc/a.$m \"A dog\" not found
src/bad.c:10: doc/a.$m step 3 not found"
if [ "$rc" -eq 1 ]; then
	pass "a broken citation fails the check"
else
	fail "a broken citation passed (exit $rc)" "$out"
fi
if [ "$out" = "$want" ]; then
	pass "each broken citation said as file:line: doc what not found"
else
	fail "the broken citations said otherwise" "$out"
fi

cd "$ROOT" || exit 1
out=$(git grep -lI -e '\.md' | xargs sh "$CITE" "$ROOT" 2>&1)
if [ $? -eq 0 ]; then
	pass "every citation in the tree names what its doc holds"
else
	fail "the tree has broken citations" "$out"
fi

tally_done
