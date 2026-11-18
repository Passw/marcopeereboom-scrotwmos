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

# test_byol_vmnat_fill.sh -- byol's NAT bridge's files, install's and
# update's step (swmtool fill byol-vmnat): on a plain directory as the
# user.  A box from before it, with lan0: the service vmnat, its run
# swmtool vmnat (it watches nftables' events), its log svlogd's; on.
# Its run on a sandbox, no wait in it: no nftables service, nftables on
# with no conf (said), nftables with its conf, each at once.
# bridge.conf an install before wrote: its allow lan0 and allow
# vmnat0 taken out, a user's own lines kept (allow br1, a comment,
# "allow lan0x"); lan0's files and a VM's YAML left.  A second run: the
# same files.  A box with no bridge.conf: none made.

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"

. "$ROOT/regress/tally.sh"
PLAN=11

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"

W=$(mktemp -d "${TMPDIR:-/tmp}/byolvmnat.XXXXXX") || exit 1
trap 'rm -rf "${W:?}"' EXIT
R="$W/root"
VM=var/lib/scrotwmos/vm

# A byol root from before vmnat0: lan0's files, a VM.
mkdir -p "$R/etc/qemu" "$R/etc/sv/dhcpcd" "$R/$VM"
printf '# mine\nallow lan0\nallow br1\nallow vmnat0\nallow lan0x' > \
    "$R/etc/qemu/bridge.conf"
printf '52:54:00:12:34:56\n' > "$R/etc/sv/dhcpcd/lan0"
printf 'netdev: bridge,id=n0,br=lan0\n' > "$R/$VM/web.yaml"
cp -p "$R/etc/sv/dhcpcd/lan0" "$R/$VM/web.yaml" "$W/"

fill() {
	"$SWMTOOL" fill byol-vmnat "$1" > "$W/out" 2>&1
}
sums() {
	(cd "$R" && find . -type f -exec sha256sum {} + | sort;
	    find . -type l -exec ls -l {} + | awk '{ print $(NF-2), $NF }')
}

fill "$R"
RC=$?
[ "$RC" = 0 ] && [ ! -s "$W/out" ] && pass "run: exit 0, nothing said" ||
    fail "run: exit $RC" "$(cat "$W/out")"
_r=$R/etc/sv/vmnat/run
tail -1 "$_r" | grep -qx 'exec /usr/local/bin/swmtool vmnat' &&
    ! grep -q sleep "$_r" && [ "$(stat -c %a "$_r")" = 755 ] &&
    pass "service: its run execs swmtool vmnat, no wait, no sleep; 0755" ||
    fail "service" "$(cat "$_r" 2>&1)"
# The run on a sandbox: nftables' service, its conf and swmtool fakes,
# the paths moved there.
mkdir -p "$W/bin"
printf '#!/bin/sh\necho ran >> "%s/ran"\n' "$W" > "$W/bin/swmtool"
chmod 755 "$W/bin/swmtool"
sed -e "s|/var/service/nftables|$W/nft|g" \
    -e "s|/etc/nftables.conf|$W/nft.conf|g" \
    -e "s|/usr/local/bin/swmtool|$W/bin/swmtool|" "$_r" > "$W/run"
# runs: the run, cut at 3 s; 0 when it ran swmtool.
runs() {
	rm -f "$W/ran"
	timeout 3 sh "$W/run" > "$W/run.out" 2>&1
	[ -s "$W/ran" ]
}
runs && [ ! -s "$W/run.out" ] &&
    pass "service: no nftables service, the rules at once" ||
    fail "service: no nftables service, no run"
mkdir -p "$W/nft"
runs && grep -q "nft.conf: its finish flushes the ruleset" "$W/run.out" &&
    pass "service: nftables on, no conf: said, the rules at once" ||
    fail "service: nftables with no conf" "$(cat "$W/run.out")"
: > "$W/nft.conf"
runs && [ ! -s "$W/run.out" ] &&
    pass "service: nftables on with its conf: the rules at once" ||
    fail "service: nftables with a conf, no run"
printf '#!/bin/sh\nmkdir -p /var/log/vmnat\nexec svlogd -tt /var/log/vmnat\n' \
    > "$W/log.want"
cmp -s "$W/log.want" "$R/etc/sv/vmnat/log/run" &&
    [ "$(stat -c %a "$R/etc/sv/vmnat/log/run")" = 755 ] &&
    pass "service: its log svlogd's, /var/log/vmnat; 0755" ||
    fail "service: log" "$(cat "$R/etc/sv/vmnat/log/run" 2>&1)"
[ "$(readlink "$R/etc/runit/runsvdir/default/vmnat")" = /etc/sv/vmnat ] &&
    pass "service: on" || fail "service: not linked"
[ "$(cat "$R/etc/qemu/bridge.conf")" = "# mine
allow br1
allow lan0x" ] &&
    pass "bridge.conf: lan0 and vmnat0 no more allowed, its own lines kept" ||
    fail "bridge.conf" "$(cat "$R/etc/qemu/bridge.conf")"
cmp -s "$W/lan0" "$R/etc/sv/dhcpcd/lan0" && cmp -s "$W/web.yaml" \
    "$R/$VM/web.yaml" && pass "lan0's files and a VM's YAML left" ||
    fail "lan0 or a VM changed"

sums > "$W/sums1"
fill "$R"
sums > "$W/sums2"
cmp -s "$W/sums1" "$W/sums2" && pass "again: the same files" ||
    fail "again: changed" "$(diff "$W/sums1" "$W/sums2")"

mkdir -p "$W/bare"
fill "$W/bare"
[ ! -e "$W/bare/etc/qemu/bridge.conf" ] &&
    pass "no bridge.conf: none made" ||
    fail "no bridge.conf" "$(cat "$W/out")"

tally_done
