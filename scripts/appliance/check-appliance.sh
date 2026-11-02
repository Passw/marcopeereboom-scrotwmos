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
# check-appliance.sh -- make check-appliance's proofs, the three at once,
# none of them reading another's disk: the media's screens
# (shot-install-media.sh), the install and every world of it
# (run-install-proof.sh, whose own legs run at once), and the installs
# that must fail and write no loader (run-install-negative.sh).  Each
# boots its machines in the box's slots (slot.sh), which runs from other
# checkouts share.  Each part's output is its log in BUILD, said here in
# turn as the parts end; the exit is a failure if any part failed.
#
# usage: sh scripts/appliance/check-appliance.sh
#

set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD="${BUILDDIR:-$REPO/build}"
SLOT="$REPO/scripts/appliance/slot.sh"
L="$BUILD/check-appliance"
mkdir -p "$L"
W=$(mktemp -d /var/tmp/swm-check-appliance.XXXXXX)
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP

# part <name> <command ...>: in the background; its status and seconds
# in W, its output in L.
part() {
	_n=$1
	shift
	( _s=$(date +%s)
	  "$@" > "$L/$_n.log" 2>&1
	  echo $? > "$W/$_n.rc"
	  echo $(( $(date +%s) - _s )) > "$W/$_n.secs" ) &
	eval "pid_$(echo "$_n" | tr - _)=\$!"
}
_t0=$(date +%s)
echo "check-appliance: the media's screens, the install proof and the negative installs, at once (logs in $L)"
part media sh "$SLOT" timeout 1200 sh "$REPO/scripts/appliance/shot-install-media.sh"
part install env -u DISPLAY sh "$REPO/scripts/appliance/run-install-proof.sh"
part negative sh "$SLOT" sh "$REPO/scripts/appliance/run-install-negative.sh"
_bad=
for _n in media negative install; do
	eval "wait \$pid_$_n"
	cat "$L/$_n.log"
	_rc=$(cat "$W/$_n.rc" 2>/dev/null || echo 1)
	if [ "$_rc" -eq 0 ]; then
		echo "check-appliance: $_n PASS in $(cat "$W/$_n.secs") s"
	else
		echo "check-appliance: $_n FAILED in $(cat "$W/$_n.secs" 2>/dev/null) s (see $L/$_n.log)"
		_bad="$_bad $_n"
	fi
done
echo "check-appliance: $(( $(date +%s) - _t0 )) s in all"
[ -z "$_bad" ] || { echo "check-appliance: FAILED:$_bad"; exit 1; }
echo "check-appliance: ALL PASS"
