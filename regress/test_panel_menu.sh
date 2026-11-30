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
# test_panel_menu.sh -- every panel on every menu: panel_name's names
# (bin/swm-wl/wl_panel.c), each on F1's list (wl_f1.c); the tab row and
# the top line run to the last of them, no bound of their own.
#

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
W="$ROOT/bin/swm-wl/wl_panel.c"
F1="$ROOT/bin/swm-wl/wl_f1.c"
PLAN=5
. "$ROOT/regress/tally.sh"

echo "=== each panel on each menu ==="
last=$(sed -n 's/^#define PANEL_LAST[	 ]*\([0-9]*\).*/\1/p' "$W")
[ -n "$last" ] && pass "PANEL_LAST is $last" || fail "no PANEL_LAST"

names=$(sed -n '/^static const char	\*panel_name\[/,/^};/p' "$W" |
    grep '"' | tr -d '\n\t' | sed 's/""//; s/", *"/\n/g; s/^, *"//; s/",*$//')
[ "$(printf '%s\n' "$names" | wc -l)" = "$last" ] &&
    pass "panel_name has $last names" ||
    fail "panel_name: $(printf '%s\n' "$names" | wc -l) names, not $last"

miss=
i=0
for n in $names; do
	i=$((i + 1))
	grep -q "^	\"F$i  *$n  " "$F1" || miss="$miss F$i"
done
[ -z "$miss" ] && pass "F1's list has each panel" ||
    fail "F1's list wants:$miss"

# No other bound: the row and the top line run to PANEL_LAST.
[ "$(grep -c 'i <= PANEL_LAST' "$W")" = 2 ] &&
    pass "the tab row runs to PANEL_LAST, its fit and its draw" ||
    fail "the tab row has a bound of its own"
grep -q 'panel_open <= PANEL_LAST ?' "$W" &&
    pass "the top line names every panel" ||
    fail "the top line has a bound of its own"
tally_done
