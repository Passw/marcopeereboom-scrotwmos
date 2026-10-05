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
# kconfig-check.sh -- a kernel's .config read back against the fragments
# it was merged from (make's kernel targets, after merge_config.sh and
# olddefconfig).
#
# usage: sh scripts/kconfig-check.sh [-o overlay] <.config> <fragment>...
#
# Every directive a fragment states must be in the .config as stated; the
# overlay (-o, a flavor over another: installer over host, netvm over
# guest-std) wins the merge for the symbols it names, so a base line for
# one of those is checked as the overlay's, not its own.
#

set -e

die() {
	echo "kconfig-check: $*" >&2
	exit 1
}

OVERLAY=
if [ "${1:-}" = -o ]; then
	OVERLAY=$2
	shift 2
fi
[ $# -ge 2 ] || die "usage: kconfig-check.sh [-o overlay] <.config> <fragment>..."
CONFIG=$1
shift
[ -f "$CONFIG" ] || die "no config at $CONFIG"
CHECK=$(mktemp "${TMPDIR:-/tmp}/kconfig-check.XXXXXX")
trap 'rm -f "$CHECK"' EXIT

# A fragment line that did not take is a hardening claim that is not
# true.  merge_config.sh -m returns before its own check, and
# olddefconfig silently drops a symbol with no prompt or an unmet
# dependency and re-enables anything another symbol selects.  So read
# the result back: every line the fragment states must be in .config
# exactly as stated, or nothing is built.
#
# A line meant as a directive is checked or the build stops; it is
# never skipped.  kconfig writes exactly two shapes, and a line that
# begins like either and is not one is a typo that would otherwise
# pass vacuously: "#CONFIG_X is not set" with no space builds the
# pattern "^#CONFIG_X=", which matches nothing, and a trailing space
# or a carriage return sends the line to the comment arm.  Both leave
# the symbol at its defconfig value while the fragment claims
# otherwise, which is the failure this loop was written to end.  A
# comment may name a symbol; it may not begin with one.
#
# Read through tr, so a CRLF fragment is checked rather than skipped,
# and with a newline appended, so a last line without one is not
# dropped by read.
#
# The per-arch fragment is checked the same way.  Its lines win the
# merge, so one that contradicts the shared fragment leaves a shared
# line that did not take, and the conflict stops the build by name.
#
_drift=0
for _frag in "$@" ${OVERLAY:+"$OVERLAY"}; do
	_fname=${_frag##*/}
	{ cat "$_frag"; echo; } | tr -d '\r' > "$CHECK"
	while IFS= read -r _line; do
		# The overlay wins the merge for what it states (the
		# installer's console and command line, the net VM's 802.1Q
		# and IPv6): a base line for a symbol it names is not checked
		# here -- its own line is.
		case "$_line" in
		'CONFIG_'*=*)			_sym=${_line%%=*} ;;
		'# CONFIG_'*' is not set')	_sym=${_line#\# }
						_sym=${_sym% is not set} ;;
		*)				_sym= ;;
		esac
		if [ -n "$OVERLAY" ] && [ "$_frag" != "$OVERLAY" ] &&
		    [ -n "$_sym" ] && grep -qE "^(# )?$_sym[= ]" "$OVERLAY"; then
			continue
		fi
		case "$_line" in
		'')
			continue ;;
		'# CONFIG_'*' is not set')
			# Off is either the literal line or no line at all:
			# kconfig writes nothing for a symbol whose
			# dependencies are unmet, and an absent symbol is as
			# off as one written off.
			_sym=${_line#\# }
			_sym=${_sym% is not set}
			grep -q "^$_sym=" "$CONFIG" || continue ;;
		'CONFIG_'*=*)
			grep -qxF -- "$_line" "$CONFIG" && continue ;;
		'#CONFIG_'* | '# CONFIG_'*)
			# Meant as a directive and not written as one: the
			# space is missing, or something trails "is not set".
			die "$_fname: malformed line: $_line" ;;
		'#'*)
			continue ;;
		*)
			die "$_fname: malformed line: $_line" ;;
		esac
		echo "kconfig-check: $_fname: '$_line' did not take" >&2
		_drift=1
	done < "$CHECK"
done
[ "$_drift" -eq 0 ] || die "the kernel config does not match the fragment"
