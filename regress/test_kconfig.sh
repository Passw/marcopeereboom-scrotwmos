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
# test_kconfig.sh -- a kernel's .config read back against its fragments
# (mk/kconfig.mk, kconfig_check), on small text files: each shape a
# fragment line can take, the overlay's win, and each refusal by its
# words.  No kernel.
#
# usage: sh test_kconfig.sh

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=19
unset MAKEFLAGS MFLAGS MAKELEVEL

WORK=$(mktemp -d "${TMPDIR:-/tmp}/kconfig.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' INT TERM HUP

# kcheck <config> <overlay or ""> <fragment>...: the check run alone.
kcheck() {
	_c=$1 _o=$2
	shift 2
	make -s --no-print-directory -f "$ROOT/mk/kconfig.mk" kconfig-check \
	    CONFIG="$_c" OVERLAY="$_o" FRAGS="$*"
}

C=$WORK/config
printf 'CONFIG_A=y\nCONFIG_B=m\nCONFIG_D=y\n# CONFIG_G is not set\n' > "$C"

# passes <what> <overlay> <fragment text>; refused <what> <words>
# <overlay> <fragment text>: the fragment, as printf writes it.
N=0
passes() {
	N=$((N + 1))
	printf "$3" > "$WORK/f$N"
	if kcheck "$C" "$2" "$WORK/f$N" > "$WORK/out" 2>&1; then
		pass "$1"
	else
		sed 's/^/    /' "$WORK/out"
		fail "$1"
	fi
}
refused() {
	N=$((N + 1))
	printf "$4" > "$WORK/f$N"
	if kcheck "$C" "$3" "$WORK/f$N" > "$WORK/out" 2>&1; then
		fail "$1" "it passed"
	elif grep -qF -- "$2" "$WORK/out"; then
		pass "$1"
	else
		sed 's/^/    /' "$WORK/out"
		fail "$1" "refused for another reason"
	fi
}

passes "every line as stated passes" "" \
    'CONFIG_A=y\nCONFIG_B=m\n# CONFIG_G is not set\n'
refused "a line that did not take" "'CONFIG_B=y' did not take" "" \
    'CONFIG_A=y\nCONFIG_B=y\n'
refused "#CONFIG_ with no space: malformed, not a comment" \
    'malformed line: #CONFIG_X is not set' "" '#CONFIG_X is not set\n'
refused "text after is not set: malformed" \
    'malformed line: # CONFIG_X is not set, really' "" \
    '# CONFIG_X is not set, really\n'
refused "a line that is no directive and no comment" 'malformed line: foo' \
    "" 'CONFIG_A=y\nfoo\n'
passes "a comment, even one that names a symbol" "" \
    '# this is about CONFIG_A\n\nCONFIG_A=y\n'
passes "a CRLF fragment is read" "" 'CONFIG_A=y\r\nCONFIG_B=m\r\n'
refused "a CRLF line that did not take is checked, not skipped" \
    "'CONFIG_B=y' did not take" "" 'CONFIG_A=y\r\nCONFIG_B=y\r\n'
refused "a last line with no newline is checked" \
    "'CONFIG_C=y' did not take" "" 'CONFIG_A=y\nCONFIG_C=y'
passes "a symbol absent from the config is off" "" \
    '# CONFIG_F is not set\n'
refused "off in the fragment, on in the config" \
    "'# CONFIG_D is not set' did not take" "" '# CONFIG_D is not set\n'

# The overlay wins for what it names; its own lines are checked.
printf 'CONFIG_E=y\n' > "$WORK/over-bad"
refused "an overlay line that did not take" "'CONFIG_E=y' did not take" \
    "$WORK/over-bad" 'CONFIG_A=y\n'
N=$((N + 1))
printf 'CONFIG_D=y\n' > "$WORK/over-y"
printf 'CONFIG_D=n\n' > "$WORK/f$N"
if kcheck "$C" "$WORK/over-y" "$WORK/f$N" > "$WORK/out" 2>&1; then
	pass "the overlay's line wins over the base's that contradicts it"
else
	sed 's/^/    /' "$WORK/out"
	fail "the overlay's line wins over the base's that contradicts it"
fi

# Overlays over overlays: each wins over the ones before it, and the
# last one's line is the one checked.
printf 'CONFIG_D=n\n' > "$WORK/over-n"
N=$((N + 1))
printf 'CONFIG_D=n\n' > "$WORK/f$N"
if kcheck "$C" "$WORK/over-n $WORK/over-y" "$WORK/f$N" > "$WORK/out" 2>&1
then
	pass "the last overlay's line wins over an overlay before it"
else
	sed 's/^/    /' "$WORK/out"
	fail "the last overlay's line wins over an overlay before it"
fi
if kcheck "$C" "$WORK/over-y $WORK/over-n" "$WORK/f$N" > "$WORK/out" 2>&1
then
	fail "an overlay before the last wins nothing over it" "it passed"
elif grep -qF "'CONFIG_D=n' did not take" "$WORK/out"; then
	pass "an overlay before the last wins nothing over it"
else
	sed 's/^/    /' "$WORK/out"
	fail "an overlay before the last wins nothing over it"
fi

if kcheck "$WORK/none" "" "$WORK/f1" > "$WORK/out" 2>&1; then
	fail "no config is refused" "it passed"
elif grep -qF 'no config at' "$WORK/out"; then
	pass "no config is refused"
else
	sed 's/^/    /' "$WORK/out"
	fail "no config is refused"
fi
if kcheck "$C" "" > "$WORK/out" 2>&1; then
	fail "no fragment is refused" "it passed"
elif grep -qF 'no fragments' "$WORK/out"; then
	pass "no fragment is refused"
else
	sed 's/^/    /' "$WORK/out"
	fail "no fragment is refused"
fi
# An overlay from the environment is not one: the base is still checked.
printf 'CONFIG_B=y\n' > "$WORK/f-env"
printf 'CONFIG_B=m\n' > "$WORK/over-b"
if OVERLAY="$WORK/over-b" make -s --no-print-directory \
    -f "$ROOT/mk/kconfig.mk" kconfig-check CONFIG="$C" FRAGS="$WORK/f-env" \
    > "$WORK/out" 2>&1
then
	fail "an OVERLAY in the environment skips nothing" "it passed"
elif grep -qF "'CONFIG_B=y' did not take" "$WORK/out"; then
	pass "an OVERLAY in the environment skips nothing"
else
	sed 's/^/    /' "$WORK/out"
	fail "an OVERLAY in the environment skips nothing"
fi
if kcheck "$C" "" "$WORK/nofrag" > "$WORK/out" 2>&1; then
	fail "a fragment it cannot read is refused" "it passed"
else
	pass "a fragment it cannot read is refused"
fi

tally_done
