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
# The DHCP engine's two build flags (net_dhcp.h, 3c): net_dhcp.c holds the
# engine with SWM_DOM0_DHCP (the dom0's, make DOM0_DHCP=1) or with
# SWM_NETVM_DHCP (the net VM's init) alone, and nothing of it with
# neither -- read from the object's symbols, the parser the mark.  The
# stubs' entry point is there every time: the positive control.  And the
# wire: the net VM's init's own net_dhcp.o, as bin/scrotwmd/Makefile built
# it, holds the engine whatever make DOM0_DHCP says.
#
# usage: sh test_dhcp_flags.sh <cc> <cflags> <scrotwmd's net_dhcp.o>

. "$(dirname "$0")/tally.sh"
PLAN=4

CC="${1:-cc}"
CFLAGS="${2:-}"
WIRED="${3:-}"
command -v nm > /dev/null 2>&1 || skip "no nm"
if ! T=$(mktemp -d "${TMPDIR:-/tmp}/dhcpflags.XXXXXX"); then
	fail "no temp directory"
	skip_note "nothing built" $((PLAN - 1))
	tally_done
fi
trap 'rm -rf "$T"' EXIT
SRC="$(dirname "$0")/../lib/libsession/net_dhcp.c"

# The symbols of net_dhcp.c built with flags $1: "engine" when the parser
# is there, "stubs" when only the entry points are, "none" when not built.
built() {
	# shellcheck disable=SC2086
	$CC $CFLAGS -I"$(dirname "$0")/.." $1 -c -o "$T/o.o" "$SRC" \
	    2> "$T/err" || { cat "$T/err"; echo none; return; }
	_s=$(nm "$T/o.o")
	if echo "$_s" | grep -q " T net_dhcp_parse$"; then
		echo engine
	elif echo "$_s" | grep -q " T net_dhcp_start$"; then
		echo stubs
	else
		echo none
	fi
}

for _row in "-DSWM_DOM0_DHCP:engine:the dom0's flag builds the engine" \
    "-DSWM_NETVM_DHCP:engine:the net VM's flag alone builds the engine" \
    ":stubs:neither flag: the stubs alone, no engine"; do
	_f=${_row%%:*}
	_rest=${_row#*:}
	_want=${_rest%%:*}
	_name=${_rest#*:}
	_got=$(built "$_f")
	if [ "$_got" = "$_want" ]; then
		pass "$_name"
	else
		fail "$_name" "got $_got, want $_want"
	fi
done

if [ -n "$WIRED" ] && nm "$WIRED" 2> /dev/null |
    grep -q " T net_dhcp_parse$"; then
	pass "the net VM's init's net_dhcp.o holds the engine"
else
	fail "the net VM's init's net_dhcp.o holds the engine" \
	    "${WIRED:-no object named}: no net_dhcp_parse (make first)"
fi

tally_done
