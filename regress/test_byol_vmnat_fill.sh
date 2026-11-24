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

# test_byol_vmnat_fill.sh -- byol's guests' bridges' files, install's
# and update's step (swmtool fill byol-vmnat): on a plain directory as
# the user.  A box from before it, with lan0: the service vmnat, its run
# swmtool vmnat (it watches nftables' events), its log svlogd's; on.
# Its run on a sandbox, no wait in it: no nftables service, nftables on
# with no conf (said), nftables with its conf, each at once.
# bridge.conf an install before wrote: its allow lan0 and allow vmnat0
# taken out, a user's own lines kept (allow br1, a comment, "allow
# lan0x"); lan0's files and a VM's YAML of lan0 left.  A box from before
# the three bridges: a VM's, a container's, vmnat's record's and a
# user's own YAML's network keys made vmfull0's by the YAML's parser,
# each said, its first line's comment and another key's value
# (vmnat0x, vmnat0 alone) kept, its mode kept; a user's ct a symbolic
# link, and a YAML of more than one link, said and left, the fill's
# exit 0; .nat_top vmfull0's top; a guest's service's supervise,
# runsv's 0700, 0755, its ok 0602, one made when none.  A box from
# before the image key: a VM's YAML whose first line is create's or
# clone's comment gets image, said; one whose line names none, or that
# has none, gets none.  A second run: the same files, only the left
# said.  A box with no bridge.conf: none made.

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"

. "$ROOT/regress/tally.sh"
PLAN=15

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"

W=$(mktemp -d "${TMPDIR:-/tmp}/byolvmnat.XXXXXX") || exit 1
trap 'rm -rf "${W:?}"' EXIT
R="$W/root"
VM=var/lib/scrotwmos/vm

CT=var/lib/scrotwmos/ct
NAT=var/lib/scrotwmos/ct-users-net/alice
UCT=var/lib/scrotwmos/ct-users/alice/ct
BCT=var/lib/scrotwmos/ct-users/bob

# A byol root from before vmnat0's rename: lan0's files, VMs on lan0
# and vmnat0, a container, a user's, a guest's service.
mkdir -p "$R/etc/qemu" "$R/etc/sv/dhcpcd" "$R/$VM" "$R/$CT" "$R/$NAT" \
    "$R/$UCT" "$R/etc/sv/vm-old/supervise" "$R/etc/sv/ct-old/supervise" \
    "$R/$BCT" "$W/elsewhere"
mkfifo -m 600 "$R/etc/sv/vm-old/supervise/ok"
chmod 700 "$R/etc/sv/vm-old/supervise" "$R/etc/sv/ct-old/supervise"
printf '# mine\nallow lan0\nallow br1\nallow vmnat0\nallow lan0x' > \
    "$R/etc/qemu/bridge.conf"
printf '52:54:00:12:34:56\n' > "$R/etc/sv/dhcpcd/lan0"
printf 'netdev: bridge,id=n0,br=lan0\n' > "$R/$VM/web.yaml"
cp -p "$R/etc/sv/dhcpcd/lan0" "$R/$VM/web.yaml" "$W/"
printf '%s\n' '# swmtool vm create old base small -n vmnat0' \
    'netdev: bridge,id=n0,br=vmnat0' '# a note' 'x: vmnat0x' 'y: vmnat0' \
    'vmnat0: 10.83.87.5' > "$R/$VM/old.yaml"
chmod 640 "$R/$VM/old.yaml"
printf '10.83.87.5\n' > "$R/$VM/.nat_top"
printf '%s\n' '# swmtool vm clone old c2 base' 'm: 1G' > "$R/$VM/c2.yaml"
printf '%s\n' '# swmtool vm clone a c3' 'm: 1G' > "$R/$VM/c3.yaml"
cp -p "$R/$VM/c3.yaml" "$W/c3.yaml"
printf 'net: [lan0, vmnat0]\nvmnat0: 10.83.87.6\n' > "$R/$CT/c1.yaml"
printf 'net:\n  - vmnat0\nvmnat0: 10.83.87.7\n' > "$R/$NAT/u1.yaml"
printf 'net: vmnat0\n' > "$R/$UCT/u1.yaml"
# bob's ct a link out of his place; alice's YAML a link of another's.
printf 'net: vmnat0\n' > "$W/elsewhere/b1.yaml"
ln -s "$W/elsewhere" "$R/$BCT/ct"
printf 'net: vmnat0\n' > "$W/other.yaml"
ln "$W/other.yaml" "$R/$UCT/u2.yaml"
# A name of no guest's, an escape in it: not read, not said.
printf 'net: vmnat0\n' > "$R/$UCT/$(printf 'e\033[2J').yaml"

fill() {
	"$SWMTOOL" fill byol-vmnat "$1" > "$W/out" 2>&1
}
sums() {
	(cd "$R" && find . -type f -exec sha256sum {} + | sort;
	    find . -type l -exec ls -l {} + | awk '{ print $(NF-2), $NF }')
}

fill "$R"
RC=$?
[ "$RC" = 0 ] && [ "$(grep -c 'vmnat0 is vmfull0 now$' "$W/out")" = 4 ] &&
    [ "$(grep -c "ct-users/bob/ct in image: left" "$W/out")" = 1 ] &&
    [ "$(grep -c "alice/ct/u2.yaml: links 2, owner [0-9]*: left" \
    "$W/out")" = 1 ] &&
    [ "$(grep -c ': image base, from its first line$' "$W/out")" = 2 ] &&
    [ "$(wc -l < "$W/out")" = 8 ] &&
    pass "run: exit 0, each YAML renamed said, bob's link, the linked YAML said and left" ||
    fail "run: exit $RC" "$(cat "$W/out")"
printf '%s\n' '# swmtool vm create old base small -n vmnat0' \
    'netdev: bridge,id=n0,br=vmfull0' 'x: vmnat0x' 'y: vmnat0' \
    'vmfull0: 10.83.87.5' 'image: base' > "$W/old.want"
printf '%s\n' 'net:' '  - lan0' '  - vmfull0' 'vmfull0: 10.83.87.6' \
    > "$W/c1.want"
cmp -s "$W/old.want" "$R/$VM/old.yaml" &&
    [ "$(stat -c %a "$R/$VM/old.yaml")" = 640 ] &&
    cmp -s "$W/c1.want" "$R/$CT/c1.yaml" &&
    grep -qx '  - vmfull0' "$R/$NAT/u1.yaml" &&
    grep -qx 'vmfull0: 10.83.87.7' "$R/$NAT/u1.yaml" &&
    grep -qx 'net: vmfull0' "$R/$UCT/u1.yaml" &&
    pass "vmnat0: each YAML's network keys vmfull0's; its first line, vmnat0x, y's vmnat0 kept" ||
    fail "vmnat0: not renamed" "$(cat "$R/$VM/old.yaml" "$R/$CT/c1.yaml")"
printf '%s\n' '# swmtool vm clone old c2 base' 'm: 1G' 'image: base' \
    > "$W/c2.want"
cmp -s "$W/c2.want" "$R/$VM/c2.yaml" && cmp -s "$W/c3.yaml" "$R/$VM/c3.yaml" &&
    ! grep -q '^image:' "$R/$CT/c1.yaml" &&
    pass "image: create's and clone's first line its key, once; a line naming none, a container: none" ||
    fail "image: not the key" "$(cat "$R/$VM/c2.yaml" "$R/$VM/c3.yaml")"
grep -qx 'net: vmnat0' "$W/elsewhere/b1.yaml" &&
    grep -qx 'net: vmnat0' "$W/other.yaml" &&
    grep -qx 'net: vmnat0' "$R/$UCT/$(printf 'e\033[2J').yaml" &&
    ! grep -q "$(printf '\033')" "$W/out" &&
    pass "vmnat0: nothing through bob's link, alice's linked YAML, or a name of no guest's, its escape unsaid" ||
    fail "vmnat0: a link followed" "$(cat "$W/elsewhere/b1.yaml" \
    "$W/other.yaml")"
[ ! -e "$R/$VM/.nat_top" ] &&
    [ "$(cat "$R/$VM/.top-vmfull0")" = 10.83.87.5 ] &&
    [ "$(stat -c %a "$R/etc/sv/vm-old/supervise")" = 755 ] &&
    [ "$(stat -c %a "$R/etc/sv/ct-old/supervise")" = 755 ] &&
    [ -p "$R/etc/sv/vm-old/supervise/ok" ] &&
    [ "$(stat -c %a "$R/etc/sv/vm-old/supervise/ok")" = 602 ] &&
    [ -p "$R/etc/sv/ct-old/supervise/ok" ] &&
    [ "$(stat -c %a "$R/etc/sv/ct-old/supervise/ok")" = 602 ] &&
    pass "vmnat0: its top vmfull0's; a guest's supervise 0755, its ok 0602, made when none" ||
    fail "vmnat0: top or supervise" "$(ls -la "$R/$VM" \
    "$R/etc/sv/vm-old/supervise" "$R/etc/sv/ct-old/supervise")"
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
runs && grep -q "nft.conf: finish flushes the ruleset" "$W/run.out" &&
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
RC=$?
sums > "$W/sums2"
cmp -s "$W/sums1" "$W/sums2" && [ "$RC" = 0 ] &&
    [ "$(grep -vc ': left' "$W/out")" = 0 ] &&
    pass "again: the same files, only the left said" ||
    fail "again: changed" "$(diff "$W/sums1" "$W/sums2"; cat "$W/out")"

mkdir -p "$W/bare"
fill "$W/bare"
[ ! -e "$W/bare/etc/qemu/bridge.conf" ] &&
    pass "no bridge.conf: none made" ||
    fail "no bridge.conf" "$(cat "$W/out")"

tally_done
