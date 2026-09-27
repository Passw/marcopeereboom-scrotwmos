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

# The guest network the way it really behaves, in packets, not acks.  A
# router netns runs the actual net_nat ruleset (net_apply -> net_nat_ensure)
# with two clients and an uplink; we push real traffic and prove a client
# reaches the internet (masqueraded) but not another client, not the
# router, and cannot spoof its source -- not even from its own /30's other
# addresses.
#
# Then the uplink closed as a router closes it (net_nat_uplink_close): the
# internet opens nothing into the router or through it to a client, and
# the router's and the clients' own connections still get their replies.
#
# Twice: as dom0 runs it, the clients on taps under "swmt"; and as the net
# VM runs it, the clients on VLAN devices under "tr0." -- each client
# a tag, its lower device "tr0" -- and the masquerade out the uplink by
# name.  In the net VM's run a client's frame untagged on the bare "tr0"
# opens nothing.
#
# Needs root (network namespaces), ip(8), and ping.  All work is in
# throwaway netns removed on exit; the host is never touched.

B="${1:-../build/regress}"
. "$(dirname "$0")/tally.sh"
PLAN=29

command -v ip >/dev/null 2>&1 || skip "iproute2 (ip) not installed"
command -v ping >/dev/null 2>&1 || skip "ping not installed"
[ "$(id -u)" = 0 ] || skip "needs root for network namespaces"
[ -x "$B/net_apply" ] && [ -x "$B/net_udp" ] || skip "net helpers not built"

R=swmisoR$$; A=swmisoA$$; G=swmisoG$$; I=swmisoI$$
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	for n in $R $A $G $I; do ip netns del "$n" 2>/dev/null; done
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

reach() { ip netns exec "$1" ping -c1 -W1 "$2" >/dev/null 2>&1; }

# A datagram from source $2 in netns $1 to the internet host: 0 when it
# arrived.
arrives() {
	ip netns exec $I "$B/net_udp" recv 4445 & _rpid=$!
	sleep 1
	ip netns exec "$1" "$B/net_udp" spoof "$2" 203.0.113.1 4445
	wait $_rpid
}

# Fresh namespaces and wires.  $1 "tap": guestA <-> router(swmt0), guestB
# <-> router(swmt1).  $1 "vlan": guestA's gA, VLAN 2 on its end of a veth
# whose router end is "tr0", under which the router's port is "tr0.2";
# guestB's gB the same with VLAN 3 and a lower "trb" (the port "tr0.3" --
# a port's name is the prefix and its tag, whatever its lower).  Both:
# internet <-> router(up0).
wire() {
	for n in $R $A $G $I; do
		ip netns del "$n" 2>/dev/null
		ip netns add "$n" || skip "cannot create a network namespace"
	done
	if [ "$1" = tap ]; then
		PA=swmt0 PB=swmt1
		ip link add gA type veth peer name $PA
		ip link set gA netns $A; ip link set $PA netns $R
		ip link add gB type veth peer name $PB
		ip link set gB netns $G; ip link set $PB netns $R
	else
		PA=tr0.2 PB=tr0.3
		ip link add lA type veth peer name tr0
		ip link set lA netns $A; ip link set tr0 netns $R
		ip link add lB type veth peer name trb
		ip link set lB netns $G; ip link set trb netns $R
		ip -n $R link set tr0 up; ip -n $R link set trb up
		ip -n $A link set lA up; ip -n $G link set lB up
		ip -n $R link add link tr0 name $PA type vlan id 2
		ip -n $R link add link trb name $PB type vlan id 3
		ip -n $A link add link lA name gA type vlan id 2
		ip -n $G link add link lB name gB type vlan id 3
	fi
	ip link add iI type veth peer name up0
	ip link set iI netns $I; ip link set up0 netns $R

	ip -n $R addr add 100.64.0.1/30 dev $PA;    ip -n $R link set $PA up
	ip -n $R addr add 100.64.0.5/30 dev $PB;    ip -n $R link set $PB up
	ip -n $R addr add 203.0.113.254/24 dev up0; ip -n $R link set up0 up
	ip -n $R link set lo up
	ip -n $A addr add 100.64.0.2/30 dev gA; ip -n $A link set gA up
	ip -n $A route add default via 100.64.0.1
	ip -n $G addr add 100.64.0.6/30 dev gB; ip -n $G link set gB up
	ip -n $G route add default via 100.64.0.5
	# The internet host has NO route back to the client block: a client
	# can only get a reply if its source was masqueraded to the uplink's.
	ip -n $I addr add 203.0.113.1/24 dev iI; ip -n $I link set iI up

	ip netns exec $R sysctl -q -w net.ipv4.ip_forward=1
	# Defeat rp_filter so the anti-spoof cases prove the nftables rules,
	# not the kernel's reverse-path check.
	ip netns exec $R sysctl -q -w net.ipv4.conf.all.rp_filter=0
	ip netns exec $R sysctl -q -w "net.ipv4.conf.$PA.rp_filter=0" \
	    2>/dev/null
}

# One run: $1 the wiring, $2 the ports' prefix, $3 the uplink named for
# the masquerade (or none).
run() {
	_m=$1
	wire "$1"
	if ip netns exec $R "$B/net_apply" "$2" $3; then
		pass "$_m: the ruleset applies"
	else
		fail "$_m: net_nat_ensure failed to apply the ruleset"
	fi
	if reach $A 203.0.113.1; then
		pass "$_m: a client reaches the internet, masqueraded"
	else
		fail "$_m: a client cannot reach the internet"
	fi
	if reach $A 100.64.0.6; then
		fail "$_m: a client reached another client"
	else
		pass "$_m: a client cannot reach another client"
	fi
	if reach $A 100.64.0.1; then
		fail "$_m: a client reached a router address"
	else
		pass "$_m: a client cannot reach the router"
	fi
	if arrives $A 100.64.0.2; then
		pass "$_m: a client's own datagram reaches the internet"
	else
		fail "$_m: a client's own datagram was lost"
	fi
	if arrives $A 8.8.8.8; then
		fail "$_m: a datagram from outside the block reached the internet"
	else
		pass "$_m: a datagram from outside the block is dropped"
	fi
	if arrives $A 100.64.0.0; then
		fail "$_m: a datagram from the /30's .0 reached the internet"
	else
		pass "$_m: a datagram from the /30's .0 is dropped: .2 alone"
	fi

	# The uplink closed (net_nat_uplink_close), as a router closes it
	# before it takes an address.  The internet host routes the client
	# block via the router, the way a LAN host could.
	ip -n $I route add 100.64.0.0/10 via 203.0.113.254
	if reach $I 203.0.113.254 && reach $I 100.64.0.2; then
		pass "$_m: open uplink: the internet reaches the router and a client"
	else
		fail "$_m: open uplink: the baseline is wrong"
	fi
	if ip netns exec $R "$B/net_apply" uplink "$2"; then
		pass "$_m: the uplink closes"
	else
		fail "$_m: net_nat_uplink_close failed to apply"
	fi
	if reach $I 203.0.113.254; then
		fail "$_m: closed uplink: the internet opened one to the router"
	else
		pass "$_m: closed uplink: the internet opens nothing to the router"
	fi
	if reach $R 203.0.113.1; then
		pass "$_m: closed uplink: the router's own connection gets its reply"
	else
		fail "$_m: closed uplink: the router's reply was dropped"
	fi
	if reach $I 100.64.0.2; then
		fail "$_m: closed uplink: the internet reached a client"
	else
		pass "$_m: closed uplink: the internet reaches no client"
	fi
	if reach $A 203.0.113.1; then
		pass "$_m: closed uplink: a client still reaches the internet"
	else
		fail "$_m: closed uplink: a client lost the internet"
	fi
	# A launch re-runs net_nat_ensure, which flushes its own chains only.
	if ip netns exec $R "$B/net_apply" "$2" $3 &&
	    ! reach $I 203.0.113.254; then
		pass "$_m: closed uplink: re-applying the rules leaves it closed"
	else
		fail "$_m: closed uplink: re-applying the rules opened it"
	fi
}

run tap swmt
run vlan tr0. up0

# The net VM's bare trunk device, "tr0" itself, is no port: a frame that
# comes up it untagged opens nothing through the router.
ip -n $R addr add 10.99.0.1/30 dev tr0
ip -n $A addr add 10.99.0.2/30 dev lA
ip -n $A route replace 203.0.113.0/24 via 10.99.0.1 dev lA
if reach $A 203.0.113.1; then
	fail "vlan: the bare trunk opened a connection through the router"
else
	pass "vlan: the bare trunk opens nothing through the router"
fi

tally_done
