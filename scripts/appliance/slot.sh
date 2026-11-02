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
# slot.sh -- a command run holding one of the box's machine slots: the
# appliance proofs' legs each boot one machine of 6 GiB at a time, and
# the box holds PROOF_SLOTS of them at once, by default as many as its
# memory takes with 2 GiB to spare.  The slots are the box's, not a
# run's (/var/tmp/swm-proof-slots), so legs of one run and of runs from
# other checkouts share them; a command waits for a free one.  The
# command is exec'd holding its slot's lock, so its pid is this one's and
# the slot is free when it and what it started are gone.
#
# usage: sh scripts/appliance/slot.sh command [arg ...]
#

set -u

D=/var/tmp/swm-proof-slots
K=${PROOF_SLOTS:-$(awk '/^MemTotal:/ {
	k = int(($2 / 1048576 - 2) / 6.5); print (k < 1 ? 1 : k) }' /proc/meminfo)}
case $K in
'' | *[!0-9]* | 0)
	echo "slot.sh: PROOF_SLOTS '$K': a whole number, 1 or more" >&2
	exit 2 ;;
esac
mkdir -p "$D"
chmod 1777 "$D" 2>/dev/null || :
_said=
while :; do
	_i=1
	while [ "$_i" -le "$K" ]; do
		exec 9>> "$D/$_i"
		! flock -n 9 || exec "$@"
		exec 9>&-
		_i=$(( _i + 1 ))
	done
	[ -n "$_said" ] ||
	    { echo "slot.sh: all $K slots taken: waiting ($*)" >&2; _said=1; }
	sleep 2
done
