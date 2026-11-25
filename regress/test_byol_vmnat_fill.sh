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
# lan0x"); lan0's files left.  A box from before
# the three bridges: a VM's, a container's, vmnat's record's and a
# user's own YAML's network keys made vmfull0's by the YAML's parser,
# each said, its first line's comment and another key's value
# (vmnat0x, vmnat0 alone) kept, its mode kept; a user's ct a symbolic
# link, and a YAML of more than one link, said and left, the fill's
# exit 0; .nat_top vmfull0's top; a guest's service's supervise,
# runsv's 0700, 0755, its ok 0602, one made when none.  A box from
# before the image key: a VM's YAML whose first line is create's or
# clone's comment gets image, said; one whose line names none, or that
# has none, gets none.  A box from before nic, NIC by NIC: each a line
# can say (netdev, device and the bridge's address key; an item of
# qemu's own nic key) one nic line, lan0's and user net's dhcp said,
# its key gone, said, its mode kept; one first among the devices before
# them, last after them, between them said; two on lan0 two lines; one
# no line says (a hostfwd, an e1000, a ROM by romfile=, a second on
# vmfull0, a netdev of no device, qemu's nic of no model) kept as qemu
# words, its id off the tool's n<i>, said; an empty romfile= a line; a
# YAML of nine NICs said and left; a VM's YAML a symbolic link said and
# left, nothing through it; no temporary file left.  A box from before
# version: each VM's YAML so made given version 1, said; one of version
# 1 this tool's, left as it is, unsaid; one of version 2 said and left.
# A container's of version 0 or 1, vmnat's record's and a user's own:
# their NICs (net, mac, a bridge's address key, lan0's key) made nic
# lines, lan0's static address and dhcp, a user's each its net alone,
# said, given version 2; one whose lan0 NIC has no address, and one
# whose lines the start's own read refuses, said and left; one of
# version 2 left as it is, unsaid; one of version 3 said and left.
# A second run: the same files, only the left said.  A box with no
# bridge.conf: none made.

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"

. "$ROOT/regress/tally.sh"
PLAN=22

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
    'netdev: bridge,id=n0,br=vmnat0' \
    'device: virtio-net-pci,netdev=n0,mac=52:54:00:00:00:05' '# a note' \
    'x: vmnat0x' 'y: vmnat0' 'vmnat0: 10.83.87.5' > "$R/$VM/old.yaml"
chmod 640 "$R/$VM/old.yaml"
# A VM's NICs from before nic: lan0's and vmguest0's, a device not a NIC
# before them; user net; user net with qemu's hostfwd (no nic line says
# it); a link out of the VMs' place.
printf '%s\n' '# swmtool vm create two base small -n lan0,vmguest0' \
    'machine: q35,accel=kvm' 'device:' '  - virtio-rng-pci' \
    '  - virtio-net-pci,netdev=n0,mac=52:54:00:1c:3e:72' \
    '  - virtio-net-pci,netdev=n1,mac=52:54:00:6c:cc:e4' \
    'drive: file=two.qcow2,if=virtio' 'netdev:' '  - bridge,id=n0,br=lan0' \
    '  - bridge,id=n1,br=vmguest0' 'vmguest0: 10.83.86.2' 'image: base' \
    > "$R/$VM/two.yaml"
chmod 640 "$R/$VM/two.yaml"
printf '%s\n' 'netdev: user,id=n0' 'device: virtio-net-pci,netdev=n0' \
    'image: base' > "$R/$VM/usr.yaml"
printf '%s\n' 'netdev: user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22' \
    'device: virtio-net-pci,netdev=n0' 'image: base' > "$R/$VM/fwd.yaml"
# NIC by NIC: a bridge NIC and a hostfwd one; an e1000; an empty
# romfile= and a ROM by it; qemu's own nic key; nine NICs; a NIC before
# another device, one between two; two on lan0; two on vmfull0.
printf '%s\n' 'device:' '  - virtio-net-pci,netdev=n0,mac=52:54:00:00:01:01' \
    '  - virtio-net-pci,netdev=n1' 'netdev:' '  - bridge,id=n0,br=vmguest0' \
    '  - user,id=n1,hostfwd=tcp:127.0.0.1:2222-:22' 'vmguest0: 10.83.86.7' \
    > "$R/$VM/mix.yaml"
printf '%s\n' 'netdev: bridge,id=n0,br=lan0' \
    'device: e1000,netdev=n0,mac=52:54:00:00:02:01' > "$R/$VM/e1k.yaml"
printf '%s\n' 'netdev: user,id=n0' \
    'device: virtio-net-pci,netdev=n0,mac=52:54:00:00:02:02,romfile=' \
    > "$R/$VM/rom.yaml"
printf '%s\n' 'netdev: user,id=n0' \
    'device: virtio-net-pci,netdev=n0,mac=52:54:00:00:02:03,romfile=/x.rom' \
    > "$R/$VM/romx.yaml"
{
	echo device:
	for _i in 0 1 2 3 4 5 6 7 8; do
		echo "  - virtio-net-pci,netdev=n$_i"
	done
	echo netdev:
	for _i in 0 1 2 3 4 5 6 7 8; do
		echo "  - user,id=n$_i"
	done
} > "$R/$VM/nine.yaml"
cp -p "$R/$VM/nine.yaml" "$W/nine.yaml"
printf '%s\n' 'machine: q35,accel=kvm' 'nic:' \
    '  - user,model=virtio-net-pci,mac=52:54:00:00:03:01' \
    '  - bridge,br=lan0,model=virtio,mac=52:54:00:00:03:02' \
    '  - user,hostfwd=tcp::2223-:22' 'm: 1G' > "$R/$VM/qn.yaml"
printf '%s\n' 'device:' '  - virtio-net-pci,netdev=n0,mac=52:54:00:00:04:01' \
    '  - virtio-rng-pci' 'netdev: bridge,id=n0,br=lan0' > "$R/$VM/pre.yaml"
printf '%s\n' 'device:' '  - virtio-rng-pci' \
    '  - virtio-net-pci,netdev=n0,mac=52:54:00:00:05:01' \
    '  - virtio-balloon-pci' 'netdev: user,id=n0' > "$R/$VM/mid.yaml"
printf '%s\n' 'device:' '  - virtio-net-pci,netdev=n0,mac=52:54:00:00:06:01' \
    '  - virtio-net-pci,netdev=n1,mac=52:54:00:00:06:02' 'netdev:' \
    '  - bridge,id=n0,br=lan0' '  - bridge,id=n1,br=lan0' > "$R/$VM/lan2.yaml"
printf '%s\n' 'device:' '  - virtio-net-pci,netdev=n0,mac=52:54:00:00:07:01' \
    '  - virtio-net-pci,netdev=n1,mac=52:54:00:00:07:02' 'netdev:' \
    '  - bridge,id=n0,br=vmfull0' '  - bridge,id=n1,br=vmfull0' \
    'vmfull0: 10.83.87.9' > "$R/$VM/dup.yaml"
cp -p "$R/$VM/usr.yaml" "$W/ln.yaml"
ln -s "$W/ln.yaml" "$R/$VM/ln.yaml"
printf '10.83.87.5\n' > "$R/$VM/.nat_top"
printf '%s\n' '# swmtool vm clone old c2 base' 'm: 1G' > "$R/$VM/c2.yaml"
printf '%s\n' '# swmtool vm clone a c3' 'm: 1G' > "$R/$VM/c3.yaml"
printf '%s\n' '# swmtool vm clone a c3' 'm: 1G' 'version: 1' > "$W/c3.want"
# A VM's YAML of this format, its old words kept; one of a newer.
printf '%s\n' 'version: 1' 'netdev: user,id=n0' \
    'device: virtio-net-pci,netdev=n0' > "$R/$VM/v1.yaml"
printf '%s\n' 'version: 2' 'nic:' '  - user,dhcp' > "$R/$VM/v2.yaml"
cp -p "$R/$VM/v1.yaml" "$R/$VM/v2.yaml" "$W/"
printf '%s\n' 'version: 2' 'net: none' > "$R/$CT/cv2.yaml"
printf '%s\n' 'version: 3' 'net: none' > "$R/$CT/cv3.yaml"
# A container's of version 0 and 1; one whose lan0 NIC has no address.
printf '%s\n' 'net: [lan0, vmnat0]' \
    'mac: [52:54:00:00:07:01, 52:54:00:00:07:02]' \
    'lan0: 192.168.1.50/24 via 192.168.1.1 dns 192.168.1.53' \
    'vmnat0: 10.83.87.6' > "$R/$CT/c1.yaml"
printf '%s\n' 'version: 1' 'net: vmguest0' 'mac: 52:54:00:00:07:04' \
    'vmguest0: 10.83.86.5' > "$R/$CT/c3.yaml"
printf '%s\n' 'version: 1' 'net: lan0' 'mac: 52:54:00:00:07:05' \
    > "$R/$CT/c4.yaml"
# One whose lines the start's own read refuses: a MAC not the pool's.
printf '%s\n' 'version: 1' 'net: vmguest0' 'mac: 02:00:00:00:00:01' \
    'vmguest0: 10.83.86.6' > "$R/$CT/c5.yaml"
cp -p "$R/$CT/cv2.yaml" "$R/$CT/cv3.yaml" "$R/$CT/c4.yaml" \
    "$R/$CT/c5.yaml" "$W/"
printf '%s\n' 'net:' '  - lan0' '  - vmnat0' 'mac:' \
    '  - 52:54:00:00:07:03' '  - 52:54:00:00:07:06' 'lan0: dhcp' \
    'vmnat0: 10.83.87.7' > "$R/$NAT/u1.yaml"
printf '%s\n' 'net: [lan0, vmnat0]' 'lan0: dhcp' > "$R/$UCT/u1.yaml"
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
    [ "$(grep -c ': NICs now nic$' "$W/out")" = 14 ] &&
    [ "$(grep -c ': NIC q0 kept as qemu words: ' "$W/out")" = 7 ] &&
    [ "$(grep -c "$VM/ln.yaml: a link: left$" "$W/out")" = 1 ] &&
    [ "$(grep -c "$VM/.*: version 1$" "$W/out")" = 16 ] &&
    [ "$(grep -c "/ct.*: version 2$" "$W/out")" = 4 ] &&
    [ "$(grep -c ': version ' "$W/out")" = 20 ] &&
    pass "run: exit 0, each YAML renamed said, each VM's version 1 and container's version 2 said, bob's link, the linked YAML said and left" ||
    fail "run: exit $RC" "$(cat "$W/out")"
printf '%s\n' '# swmtool vm create old base small -n vmnat0' 'nic:' \
    '  - vmfull0,mac=52:54:00:00:00:05,addr=10.83.87.5' 'x: vmnat0x' \
    'y: vmnat0' 'image: base' 'version: 1' > "$W/old.want"
printf '%s\n' '# swmtool vm create two base small -n lan0,vmguest0' \
    'machine: q35,accel=kvm' 'device:' '  - virtio-rng-pci' 'nic:' \
    '  - lan0,mac=52:54:00:1c:3e:72,dhcp' \
    '  - vmguest0,mac=52:54:00:6c:cc:e4,addr=10.83.86.2' \
    'drive: file=two.qcow2,if=virtio' 'image: base' 'version: 1' > "$W/two.want"
printf '%s\n' 'nic:' '  - user,dhcp' 'image: base' 'version: 1' > "$W/usr.want"
cmp -s "$W/two.want" "$R/$VM/two.yaml" &&
    [ "$(stat -c %a "$R/$VM/two.yaml")" = 640 ] &&
    cmp -s "$W/usr.want" "$R/$VM/usr.yaml" &&
    grep -q "$VM/two.yaml: NICs now nic$" "$W/out" &&
    pass "nic: each NIC one line, lan0's dhcp said, its address in it; in the devices' place, the device not a NIC kept; user net; its mode kept" ||
    fail "nic: not made" "$(cat "$R/$VM/two.yaml" "$R/$VM/usr.yaml")"
printf '%s\n' 'netdev: user,id=q0,hostfwd=tcp:127.0.0.1:2222-:22' \
    'device: virtio-net-pci,netdev=q0' 'image: base' 'version: 1' > "$W/fwd.want"
printf '%s\n' 'nic:' '  - vmguest0,mac=52:54:00:00:01:01,addr=10.83.86.7' \
    'device:' '  - virtio-net-pci,netdev=q0' 'netdev:' \
    '  - user,id=q0,hostfwd=tcp:127.0.0.1:2222-:22' 'version: 1' > "$W/mix.want"
printf '%s\n' 'netdev: bridge,id=q0,br=lan0' \
    'device: e1000,netdev=q0,mac=52:54:00:00:02:01' 'version: 1' > "$W/e1k.want"
printf '%s\n' 'nic:' '  - user,mac=52:54:00:00:02:02,dhcp' 'version: 1' > "$W/rom.want"
printf '%s\n' 'netdev: user,id=q0' \
    'device: virtio-net-pci,netdev=q0,mac=52:54:00:00:02:03,romfile=/x.rom' \
    'version: 1' > "$W/romx.want"
_why="its device not virtio-net-pci,netdev=,mac=,romfile="
cmp -s "$W/fwd.want" "$R/$VM/fwd.yaml" && cmp -s "$W/mix.want" \
    "$R/$VM/mix.yaml" && cmp -s "$W/e1k.want" "$R/$VM/e1k.yaml" &&
    cmp -s "$W/rom.want" "$R/$VM/rom.yaml" &&
    cmp -s "$W/romx.want" "$R/$VM/romx.yaml" &&
    cmp -s "$W/nine.yaml" "$R/$VM/nine.yaml" &&
    grep -q "$VM/fwd.yaml: NIC q0 kept as qemu words: its netdev not bridge,id=,br= or user,id=$" "$W/out" &&
    grep -q "$VM/mix.yaml: NIC q0 kept as qemu words: its netdev not" "$W/out" &&
    grep -q "$VM/e1k.yaml: NIC q0 kept as qemu words: $_why$" "$W/out" &&
    grep -q "$VM/rom.yaml: NICs now nic$" "$W/out" &&
    grep -q "$VM/romx.yaml: NIC q0 kept as qemu words: its device a ROM, romfile=$" "$W/out" &&
    grep -q "$VM/nine.yaml: left: past 8 NICs$" "$W/out" &&
    grep -q "$VM/web.yaml: NIC q0 kept as qemu words: a netdev of no device$" "$W/out" &&
    [ "$(cat "$R/$VM/web.yaml")" = "$(printf 'netdev: bridge,id=q0,br=lan0\nversion: 1')" ] &&
    pass "nic: NIC by NIC: a bridge NIC a line, its key gone, a hostfwd, an e1000, a ROM by romfile= and a netdev of no device kept as qemu words off the tool's ids, each said; an empty romfile= a line; nine NICs left, said" ||
    fail "nic: not NIC by NIC" "$(cat "$R/$VM/fwd.yaml" "$R/$VM/mix.yaml" \
    "$R/$VM/e1k.yaml" "$R/$VM/rom.yaml" "$R/$VM/romx.yaml" \
    "$R/$VM/nine.yaml" "$W/out")"
printf '%s\n' 'machine: q35,accel=kvm' 'nic:' \
    '  - user,mac=52:54:00:00:03:01,dhcp' \
    '  - lan0,mac=52:54:00:00:03:02,dhcp' 'm: 1G' \
    'netdev: user,hostfwd=tcp::2223-:22,id=q0' 'device: e1000e,netdev=q0' \
    'version: 1' > "$W/qn.want"
cmp -s "$W/qn.want" "$R/$VM/qn.yaml" &&
    grep -q "$VM/qn.yaml: NIC q0 kept as qemu words: $_why$" "$W/out" &&
    grep -q "$VM/qn.yaml: NIC order among devices changed$" "$W/out" &&
    pass "nic: qemu's own nic key: a virtio item a line in its place, one of no model (q35's e1000e) a netdev and a device, said" ||
    fail "nic: qemu's nic key" "$(cat "$R/$VM/qn.yaml")"
printf '%s\n' 'nic:' '  - lan0,mac=52:54:00:00:04:01,dhcp' 'device:' \
    '  - virtio-rng-pci' 'version: 1' > "$W/pre.want"
printf '%s\n' 'device:' '  - virtio-rng-pci' '  - virtio-balloon-pci' 'nic:' \
    '  - user,mac=52:54:00:00:05:01,dhcp' 'version: 1' > "$W/mid.want"
printf '%s\n' 'nic:' '  - lan0,mac=52:54:00:00:06:01,dhcp' \
    '  - lan0,mac=52:54:00:00:06:02,dhcp' 'version: 1' > "$W/lan2.want"
printf '%s\n' 'nic:' '  - vmfull0,mac=52:54:00:00:07:01,addr=10.83.87.9' \
    'device:' '  - virtio-net-pci,netdev=q0,mac=52:54:00:00:07:02' 'netdev:' \
    '  - bridge,id=q0,br=vmfull0' 'version: 1' > "$W/dup.want"
cmp -s "$W/pre.want" "$R/$VM/pre.yaml" &&
    cmp -s "$W/mid.want" "$R/$VM/mid.yaml" &&
    cmp -s "$W/lan2.want" "$R/$VM/lan2.yaml" &&
    cmp -s "$W/dup.want" "$R/$VM/dup.yaml" &&
    grep -q "$VM/mid.yaml: NIC order among devices changed$" "$W/out" &&
    ! grep -q "pre.yaml: NIC order\|two.yaml: NIC order\|lan2.yaml: NIC order" "$W/out" &&
    grep -q "$VM/dup.yaml: NIC q0 kept as qemu words: vmfull0 twice$" "$W/out" &&
    pass "nic: a NIC first before the devices, last after them, between them said; two on lan0 two lines; a second on vmfull0 kept" ||
    fail "nic: order" "$(cat "$R/$VM/pre.yaml" "$R/$VM/mid.yaml" \
    "$R/$VM/lan2.yaml" "$R/$VM/dup.yaml" "$W/out")"
[ -L "$R/$VM/ln.yaml" ] && grep -qx 'netdev: user,id=n0' "$W/ln.yaml" &&
    [ -z "$(ls -A "$R/$VM" | grep '\.new$')" ] &&
    pass "nic: nothing through a link; no temporary file left" ||
    fail "nic: a link followed" "$(cat "$W/ln.yaml"; ls -A "$R/$VM")"
printf '%s\n' 'nic:' '  - lan0,mac=52:54:00:00:07:01,addr=192.168.1.50/24,via=192.168.1.1,dns=192.168.1.53' \
    '  - vmfull0,mac=52:54:00:00:07:02,addr=10.83.87.6' 'version: 2' \
    > "$W/c1.want"
printf '%s\n' 'nic:' '  - vmguest0,mac=52:54:00:00:07:04,addr=10.83.86.5' \
    'version: 2' > "$W/ct3.want"
printf '%s\n' 'nic:' '  - lan0,mac=52:54:00:00:07:03,dhcp' \
    '  - vmfull0,mac=52:54:00:00:07:06,addr=10.83.87.7' 'version: 2' \
    > "$W/u1.want"
printf '%s\n' 'nic:' '  - lan0,dhcp' '  - vmfull0' 'version: 2' \
    > "$W/uu1.want"
cmp -s "$W/old.want" "$R/$VM/old.yaml" &&
    [ "$(stat -c %a "$R/$VM/old.yaml")" = 640 ] &&
    cmp -s "$W/c1.want" "$R/$CT/c1.yaml" &&
    cmp -s "$W/u1.want" "$R/$NAT/u1.yaml" &&
    cmp -s "$W/uu1.want" "$R/$UCT/u1.yaml" &&
    pass "vmnat0: each YAML's network keys vmfull0's; its first line, vmnat0x, y's vmnat0 kept" ||
    fail "vmnat0: not renamed" "$(cat "$R/$VM/old.yaml" "$R/$CT/c1.yaml")"
cmp -s "$W/ct3.want" "$R/$CT/c3.yaml" &&
    cmp -s "$W/c4.yaml" "$R/$CT/c4.yaml" &&
    grep -q "$CT/c1.yaml: NICs now nic$" "$W/out" &&
    grep -q "$NAT/u1.yaml: NICs now nic$" "$W/out" &&
    grep -q "$UCT/u1.yaml: NICs now nic$" "$W/out" &&
    grep -q "$CT/c4.yaml: left: lan0: its NIC's address none: give its lan0 key one" "$W/out" &&
    cmp -s "$W/c5.yaml" "$R/$CT/c5.yaml" &&
    grep -q "$CT/c5.yaml: left: .*mac=: a MAC of the pool's" "$W/out" &&
    pass "ct nic: a container's NICs nic lines, lan0's static address and dhcp, a record's whole, a user's each its net alone, said, version 2; version 1's too; a lan0 NIC of no address, and lines the start's read refuses (a MAC not the pool's), said and left" ||
    fail "ct nic" "$(cat "$R/$CT/c1.yaml" "$R/$CT/c3.yaml" "$R/$NAT/u1.yaml" "$R/$UCT/u1.yaml" "$W/out")"
printf '%s\n' '# swmtool vm clone old c2 base' 'm: 1G' 'image: base' \
    'version: 1' > "$W/c2.want"
cmp -s "$W/c2.want" "$R/$VM/c2.yaml" && cmp -s "$W/c3.want" "$R/$VM/c3.yaml" &&
    ! grep -q '^image:' "$R/$CT/c1.yaml" &&
    pass "image: create's and clone's first line its key, once; a line naming none, a container: none" ||
    fail "image: not the key" "$(cat "$R/$VM/c2.yaml" "$R/$VM/c3.yaml")"
cmp -s "$W/v1.yaml" "$R/$VM/v1.yaml" && cmp -s "$W/v2.yaml" "$R/$VM/v2.yaml" &&
    ! grep -q "$VM/v1.yaml" "$W/out" &&
    grep -q "$VM/v2.yaml: left: .*version: a newer swmtool's format; this one reads 0 to 1$" "$W/out" &&
    cmp -s "$W/cv2.yaml" "$R/$CT/cv2.yaml" && ! grep -q "$CT/cv2.yaml" "$W/out" &&
    cmp -s "$W/cv3.yaml" "$R/$CT/cv3.yaml" &&
    grep -q "$CT/cv3.yaml: left: .*version: a newer swmtool's format; this one reads 0 to 2$" "$W/out" &&
    pass "version: a VM's YAML of version 1 this tool's, left, unsaid; one of version 2 left, said; a container's of version 2 left, unsaid; one of version 3 left, said" ||
    fail "version" "$(cat "$R/$VM/v1.yaml" "$R/$VM/v2.yaml" "$R/$CT/cv3.yaml" "$W/out")"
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
cmp -s "$W/lan0" "$R/etc/sv/dhcpcd/lan0" && pass "lan0's files left" ||
    fail "lan0 changed"

sums > "$W/sums1"
fill "$R"
RC=$?
sums > "$W/sums2"
cmp -s "$W/sums1" "$W/sums2" && [ "$RC" = 0 ] &&
    [ "$(grep -vc ': left' "$W/out")" = 0 ] &&
    pass "again: the same files, only the left said: each VM's version 1 and container's version 2, its NICs as they are" ||
    fail "again: changed" "$(diff "$W/sums1" "$W/sums2"; cat "$W/out")"

mkdir -p "$W/bare"
fill "$W/bare"
[ ! -e "$W/bare/etc/qemu/bridge.conf" ] &&
    pass "no bridge.conf: none made" ||
    fail "no bridge.conf" "$(cat "$W/out")"

tally_done
