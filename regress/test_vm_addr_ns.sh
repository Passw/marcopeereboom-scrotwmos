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
# test_vm_addr_ns -- swmtool vm list's mac and ip columns, in net, mount
# and PID namespaces of the test's own: a bridge lan0 (10.9.0.2/24, its
# MAC set), lan0-link run as its service runs it, dhcp_serve on lan0 for
# the LAN's router, and three VMs, each a runit service of its own whose
# run is a sleep, no qemu.  A VM on lan0 is a veth: one end in lan0, the
# guest's in a net namespace of its own with the VM's MAC.  The host's
# network, /run, /etc/sv and /var/lib are not touched.
#
#   none      no lan0: t1's MAC, no address; lan0: none
#   accept    lan0-link: lan0's arp_accept 2 (its subnet), from 0
#   dhcpcd    t1, 52:54:00:12:34:01: dhcpcd's lease 10.9.0.50 and its
#             ARP announce, as a Void guest: its MAC and 10.9.0.50
#   garp      t2, 52:54:00:12:34:02: 10.9.0.60 added and one
#             gratuitous ARP (arping -U), as OpenBSD's kernel sends as
#             dhcpleased adds the address and NetworkManager announces:
#             its MAC and 10.9.0.60
#   user      t3, user net, no mac=: "-" and "-"
#   down      t1 stopped: its MAC, no address
#
# usage: sh test_vm_addr_ns.sh [builddir]  (root)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
SWMTOOL="$(cd "$(dirname "$0")/.." && pwd)/build/installer/swmtool"
VD=/var/lib/scrotwmos/vm

# In the namespaces; each result a KEY=value line in $W/res.
if [ "${2:-}" = inner ]; then
	W=$3
	R=$W/res
	for _d in /run /etc/sv /var/lib /var/db/dhcpcd; do
		mount -t tmpfs tmpfs "$_d" ||
		    { echo "SETUP=no" > "$R"; exit 0; }
	done
	chown _dhcpcd /var/db/dhcpcd 2>/dev/null
	mkdir -p /run/dhcpcd /run/runit/runsvdir/current "$VD"
	chown _dhcpcd /run/dhcpcd 2>/dev/null
	mount -t sysfs sysfs /sys	# this net namespace's links
	ip link set lo up
	# waitfor COND: COND, a shell test, true, asked each 50 ms to 20 s.
	waitfor() {
		_n=0
		while ! eval "$1"; do
			[ "$_n" -lt 400 ] || return 1
			sleep 0.05
			_n=$((_n + 1))
		done
	}
	# col NAME N: column N of NAME's row in vm list.
	col() {
		"$SWMTOOL" vm list 2>/dev/null |
		    awk -v n="$1" -v c="$2" '$1 == n { print $c }'
	}
	# guest LINK PEER MAC: a guest's net namespace, a sleep's ($G),
	# once the sleep is in it; a veth LINK in lan0 here, PEER there,
	# its MAC MAC, up.  0, or 1.
	guest() {
		unshare --net sleep 120 &
		G=$!
		waitfor "[ \"\$(readlink /proc/$G/ns/net)\" != \
		    \"\$(readlink /proc/$$/ns/net)\" ]" &&
		    ip link add "$1" type veth peer name "$2" &&
		    ip link set "$2" netns "$G" &&
		    ip link set "$1" master lan0 up &&
		    nsenter -t "$G" -n ip link set "$2" address "$3" &&
		    nsenter -t "$G" -n ip link set "$2" up
	}

	# The VMs: their YAML, their services up, a sleep each.
	for _v in t1 t2; do
		cat > "$VD/$_v.yaml" <<-YAML
		m: 256
		netdev: bridge,id=n0,br=lan0
		device: virtio-net-pci,netdev=n0,mac=52:54:00:12:34:0${_v#t}
		YAML
	done
	cat > "$VD/t3.yaml" <<-YAML
	m: 256
	netdev: user,id=n0
	device: virtio-net-pci,netdev=n0
	YAML
	SV=
	for _v in t1 t2 t3; do
		mkdir -p "/etc/sv/vm-$_v"
		printf '#!/bin/sh\nexec sleep 120\n' > "/etc/sv/vm-$_v/run"
		chmod 755 "/etc/sv/vm-$_v/run"
		ln -s "/etc/sv/vm-$_v" "/var/service/vm-$_v"
		runsv "/etc/sv/vm-$_v" > /dev/null 2>&1 &
		SV="$SV $!"
	done
	waitfor '[ "$(col t1 2)$(col t2 2)$(col t3 2)" = upupup ]'
	"$SWMTOOL" vm list > "$W/none.out" 2>&1

	# lan0, lan0-link on it.  Its MAC set, as the box makes lan0 with
	# its NIC's (fill.c): a bridge with none takes its lowest port's, a
	# new port lower changes it, and the kernel flushes the neighbours
	# of a link whose address changed (neigh_changeaddr).
	ip link add lan0 address 02:00:0a:09:00:02 type bridge \
	    forward_delay 0 &&
	    ip link set lan0 up &&
	    ip addr add 10.9.0.2/24 dev lan0 ||
	    { echo "SETUP=no" > "$R"; exit 0; }
	echo "ACCEPT0=$(cat /proc/sys/net/ipv4/conf/lan0/arp_accept)" >> "$R"
	"$SWMTOOL" lan0-link > "$W/ll.log" 2>&1 &
	L=$!
	waitfor '[ "$(cat /proc/sys/net/ipv4/conf/lan0/arp_accept)" = 2 ]'
	echo "ACCEPT=$(cat /proc/sys/net/ipv4/conf/lan0/arp_accept)" >> "$R"

	# t1: dhcpcd's lease from the router, its announce.
	"$B/dhcp_serve" lan0 ok 3600 60 > "$W/serve.log" 2>&1 &
	V=$!
	printf '#!/bin/sh\n' > "$W/hook"
	chmod 755 "$W/hook"
	D=
	if guest vm1 ve1 52:54:00:12:34:01; then
		G1=$G
		nsenter -t "$G1" -n dhcpcd -B -4 -q --nodev -f /dev/null \
		    -c "$W/hook" ve1 > "$W/dhcpcd.log" 2>&1 &
		D=$!
		waitfor '[ "$(col t1 7)" = 10.9.0.50 ]'
		nsenter -t "$G1" -n ip -4 -o addr show dev ve1 \
		    > "$W/ve1.addr" 2>&1
	fi
	# t2: its address added, one gratuitous ARP.
	if guest vm2 ve2 52:54:00:12:34:02; then
		G2=$G
		nsenter -t "$G2" -n ip addr add 10.9.0.60/24 dev ve2 &&
		    nsenter -t "$G2" -n timeout 10 arping -q -U -c 1 -I ve2 \
		    10.9.0.60 > "$W/arping.log" 2>&1
		waitfor '[ "$(col t2 7)" = 10.9.0.60 ]'
	fi
	"$SWMTOOL" vm list > "$W/list.out" 2>&1
	ip neigh show dev lan0 > "$W/neigh.out" 2>&1

	# t1 stopped: runsv's d.
	printf d > /etc/sv/vm-t1/supervise/control
	waitfor '[ "$(col t1 2)" = down ]'
	"$SWMTOOL" vm list > "$W/down.out" 2>&1

	kill $D $L $V $SV ${G1:-} ${G2:-} 2> /dev/null
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=6

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
for _p in unshare nsenter ip dhcpcd arping runsv awk timeout; do
	command -v "$_p" > /dev/null 2>&1 || skip "no $_p"
done
[ -x "$B/dhcp_serve" ] || skip "dhcp_serve not built"
[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
[ -d /var/db/dhcpcd ] || skip "no /var/db/dhcpcd to cover"

W=$(mktemp -d "${TMPDIR:-/tmp}/vmaddr.XXXXXX")
chmod 755 "$W"
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP

timeout 120 unshare --net --mount --pid --fork --mount-proc \
    sh "$0" "$B" inner "$W"
[ -r "$W/res" ] || skip "the namespaces did not run"
grep -q '^SETUP=no' "$W/res" && skip "no tmpfs or bridge in the namespaces"
. "$W/res"

# row FILE NAME: NAME's row in FILE, its words one space apart.
row() {
	awk -v n="$2" '$1 == n { $1 = $1; print }' "$1"
}
# ends FILE NAME WORDS: NAME's row in FILE ends with WORDS (mac ip).
ends() {
	case "$(row "$1" "$2")" in *" $3") return 0 ;; esac
	return 1
}

if ends "$W/none.out" t1 "52:54:00:12:34:01 -" &&
    grep -qx "lan0: none" "$W/none.out" &&
    head -1 "$W/none.out" |
    grep -q '^name  *state  *pid  *uptime  *boot  *mac  *ip$'; then
	pass "none: no lan0, t1's MAC, no address, lan0: none"
else
	cat "$W/none.out"
	fail "none: $(row "$W/none.out" t1)"
fi
if [ "${ACCEPT0:-}" = 0 ] && [ "${ACCEPT:-}" = 2 ]; then
	pass "accept: lan0-link set lan0's arp_accept 2"
else
	cat "$W/ll.log"
	fail "accept: arp_accept ${ACCEPT0:-?} to ${ACCEPT:-?}"
fi
if ends "$W/list.out" t1 "52:54:00:12:34:01 10.9.0.50"; then
	pass "dhcpcd: t1's MAC and its lease 10.9.0.50, by its announce"
else
	cat "$W/list.out" "$W/neigh.out" "$W/ve1.addr" 2>/dev/null
	sed 's/^/    /' "$W/dhcpcd.log" "$W/serve.log" 2>/dev/null | tail -20
	fail "dhcpcd: $(row "$W/list.out" t1)"
fi
if ends "$W/list.out" t2 "52:54:00:12:34:02 10.9.0.60"; then
	pass "garp: t2's MAC and 10.9.0.60, by one gratuitous ARP"
else
	cat "$W/list.out" "$W/neigh.out" "$W/arping.log" 2>/dev/null
	fail "garp: $(row "$W/list.out" t2)"
fi
if ends "$W/list.out" t3 "- -" && ! grep -q '^lan0: none' "$W/list.out"
then
	pass "user: t3, user net, no MAC: - and -"
else
	cat "$W/list.out"
	fail "user: $(row "$W/list.out" t3)"
fi
if row "$W/down.out" t1 | grep -q '^t1 down .* 52:54:00:12:34:01 -$'; then
	pass "down: t1 stopped, its MAC, no address"
else
	cat "$W/down.out"
	fail "down: $(row "$W/down.out" t1)"
fi
tally_done
