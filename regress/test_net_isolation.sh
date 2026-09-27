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
# with two clients, an uplink and a second device; we push real traffic
# and prove a client reaches the internet (masqueraded) but not another
# client, not the router, not a private or link-local range, and cannot
# spoof its source -- not even from its own /30's other addresses; that
# an invalid packet is dropped; and that nothing goes to the client block
# out a device that is no port.
#
# Then the uplink closed as a router closes it (net_nat_uplink_close): the
# internet opens nothing into the router or through it to a client, and
# the router's and the clients' own connections still get their replies.
#
# Twice: as dom0 runs it, the clients on taps under "swmt", the masquerade
# out any device; and as the net VM runs it, the clients on VLAN
# devices under "tr0." -- each client a tag, its lower device "tr0" -- and
# a client's packet out the uplink alone, by name.  In the net VM's run a
# frame untagged on the bare "tr0" crosses the open router, and opens
# nothing once the uplink is closed.
#
# Each negative row stands beside a positive one of the same path: the
# router reaches what a client may not, and a receiver says "ready"
# before anything is sent to it.
#
# Needs root (network namespaces), ip(8), and ping.  All work is in
# throwaway netns removed on exit; the host is never touched.

B="${1:-../build/regress}"
. "$(dirname "$0")/tally.sh"
PLAN=53

command -v ip >/dev/null 2>&1 || skip "iproute2 (ip) not installed"
command -v ping >/dev/null 2>&1 || skip "ping not installed"
[ "$(id -u)" = 0 ] || skip "needs root for network namespaces"
[ -x "$B/net_apply" ] && [ -x "$B/net_udp" ] || skip "net helpers not built"

R=swmisoR$$; A=swmisoA$$; G=swmisoG$$; I=swmisoI$$; J=swmisoJ$$
T=$(mktemp -d "${TMPDIR:-/tmp}/netiso.XXXXXX") || skip "no temp directory"
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	for n in $R $A $G $I $J; do ip netns del "$n" 2>/dev/null; done
	rm -rf "$T"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

reach() { ip netns exec "$1" ping -c1 -W1 "$2" >/dev/null 2>&1; }

# A receiver in netns $1 (net_udp $2 ...), its pid in _rpid, started and
# said ready -- or a failure of the row it stands for, not a lost packet.
receiver() {
	_ns=$1
	shift
	: > "$T/ready"
	ip netns exec "$_ns" "$B/net_udp" "$@" > "$T/ready" & _rpid=$!
	_i=0
	while [ $_i -lt 20 ] && ! grep -q ready "$T/ready"; do
		sleep 0.1
		_i=$((_i + 1))
	done
	grep -q ready "$T/ready"
}

# A datagram from source $2 in netns $1 to host $3 (default the internet
# host) in netns $4 (default I): 0 when it arrived, 1 when it did not,
# 2 when the receiver or the sender failed -- which no row reads as
# dropped.
arrives() {
	receiver "${4:-$I}" recv 4445 || { wait $_rpid; return 2; }
	if ! ip netns exec "$1" "$B/net_udp" spoof "$2" "${3:-203.0.113.1}" \
	    4445; then
		wait $_rpid
		return 2
	fi
	wait $_rpid
}

# Whether a datagram (arrives $@) was sent and did not arrive.
dropped() {
	arrives "$@"
	[ $? = 1 ]
}

# An ICMP message of type $2 from netns $1 to the internet host: 0 when
# it arrived.
icmp_arrives() {
	receiver $I icmprecv "$2" || { wait $_rpid; return 2; }
	ip netns exec "$1" "$B/net_udp" icmp "$2" 203.0.113.1
	wait $_rpid
}

# The rows a run has not reached, when its wiring fails: the suite ends.
wire_failed() {
	fail "$1"
	skip_note "no wire to test" $((PLAN - PASS - FAIL - SKIPPED))
	tally_done
}

# Fresh namespaces and wires.  $1 "tap": guestA <-> router(swmt0), guestB
# <-> router(swmt1).  $1 "vlan": guestA's gA, VLAN 2 on its end of a veth
# whose router end is "tr0", under which the router's port is "tr0.2";
# guestB's gB the same with VLAN 3 and a lower "trb" (the port "tr0.3" --
# a port's name is the prefix and its tag, whatever its lower).  Both:
# internet I <-> router(up0), and a second network J <-> router(up1).
# rp_filter off everywhere, so the anti-spoof and invalid cases prove the
# nftables rules, not a reverse-path check (a new netns takes the host's
# IPv4 settings): all and the default before any device comes in (a
# device moved in takes the netns's default), and each port by its /proc
# path (a port's name has a dot, which sysctl(8) reads as a separator).
wire() {
	for n in $R $A $G $I $J; do
		ip netns del "$n" 2>/dev/null
		ip netns add "$n" || wire_failed "cannot create netns $n"
		ip netns exec "$n" sh -c 'cd /proc/sys/net/ipv4/conf &&
		    echo 0 > all/rp_filter && echo 0 > default/rp_filter' ||
		    wire_failed "cannot turn rp_filter off in $n"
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
	ip link add iJ type veth peer name up1
	ip link set iJ netns $J; ip link set up1 netns $R

	ip -n $R addr add 100.64.0.1/30 dev $PA;    ip -n $R link set $PA up
	ip -n $R addr add 100.64.0.5/30 dev $PB;    ip -n $R link set $PB up
	ip -n $R addr add 203.0.113.254/24 dev up0; ip -n $R link set up0 up
	ip -n $R addr add 198.51.100.254/24 dev up1; ip -n $R link set up1 up
	ip -n $R link set lo up
	ip -n $A addr add 100.64.0.2/30 dev gA; ip -n $A link set gA up
	ip -n $A route add default via 100.64.0.1
	ip -n $G addr add 100.64.0.6/30 dev gB; ip -n $G link set gB up
	ip -n $G route add default via 100.64.0.5
	# The internet host has NO route back to the client block: a client
	# can only get a reply if its source was masqueraded to the uplink's.
	# It holds one address in each private and link-local range too, which
	# the router routes to it, and two resolvers'.
	ip -n $I addr add 203.0.113.1/24 dev iI; ip -n $I link set iI up
	for _p in 10.0.0.1 172.16.0.1 192.168.0.1 169.254.0.1 192.168.0.53 \
	    172.16.0.53; do
		ip -n $I addr add $_p/32 dev iI
		ip -n $R route add $_p/32 via 203.0.113.1
	done
	# The second network: a host, and an address of the client block the
	# router routes to it -- as a released port's would be, by default.
	ip -n $J addr add 198.51.100.1/24 dev iJ; ip -n $J link set iJ up
	ip -n $J link set lo up
	ip -n $J addr add 100.64.0.100/32 dev lo
	ip -n $R route add 100.64.0.100/32 via 198.51.100.1

	ip netns exec $R sysctl -q -w net.ipv4.ip_forward=1
	for _d in $PA $PB; do
		ip netns exec $R sh -c \
		    "echo 0 > /proc/sys/net/ipv4/conf/$_d/rp_filter" ||
		    wire_failed "cannot turn rp_filter off on $_d"
	done
}

# A datagram from the client in $1 (its own .2, 100.64.0.2 or .6) to $2:$3
# from source port $4, a receiver bound to $6 alone in netns $5: 0 when it
# arrived, 1 when not, 2 when the receiver or the sender failed.  A fresh
# source port a row, so no conntrack entry of another row is reused.
at() {
	receiver "$5" recvat "$6" "$3" || { wait $_rpid; return 2; }
	_src=100.64.0.2
	[ "$1" = "$G" ] && _src=100.64.0.6
	if ! ip netns exec "$1" "$B/net_udp" spoof $_src "$2" "$3" "$4"; then
		wait $_rpid
		return 2
	fi
	wait $_rpid
}
dropped_at() {
	at "$@"
	[ $? = 1 ]
}

# The clients' resolver, as the net VM runs it: net_nat_dns for the
# ports $1, out the uplink $2.  A client's DNS to any tag's gateway goes to
# the resolver -- UDP and TCP, the answer from the gateway -- and nothing
# else does: not the resolver's 53 direct, not the gateway's 54, not a
# client's 53, not from the LAN, not out another device; a change drops
# the old flow at once; none empties it.
dns_rows() {
	ip netns exec $R "$B/net_apply" dns "$1" "$2" 192.168.0.53 ||
	    fail "vlan: net_nat_dns failed to apply"
	if at $A 100.64.0.1 53 7101 $I 192.168.0.53; then
		pass "vlan: a client's DNS to its gateway reaches the resolver"
	else
		fail "vlan: a client's DNS to its gateway did not reach the resolver"
	fi
	if receiver $I echoat 192.168.0.53 53 &&
	    ip netns exec $A "$B/net_udp" ask 100.64.0.1 53; then
		wait $_rpid
		pass "vlan: its answer comes back, from the gateway's 53"
	else
		wait $_rpid
		fail "vlan: no answer from the gateway's 53"
	fi
	if receiver $I listenat 192.168.0.53 53 &&
	    ip netns exec $A "$B/net_udp" connect 100.64.0.1 53; then
		wait $_rpid
		pass "vlan: TCP to the gateway's 53 reaches the resolver"
	else
		wait $_rpid
		fail "vlan: TCP to the gateway's 53 did not reach the resolver"
	fi
	if at $A 100.64.0.5 53 7102 $I 192.168.0.53; then
		pass "vlan: another tag's gateway's 53 is the same resolver"
	else
		fail "vlan: another tag's gateway's 53 did not reach the resolver"
	fi
	if dropped_at $A 192.168.0.53 53 7103 $I 192.168.0.53; then
		pass "vlan: the resolver's 53 direct is dropped (RFC 1918)"
	else
		fail "vlan: a client reached the resolver direct"
	fi
	if dropped_at $A 100.64.0.1 54 7104 $I 192.168.0.53; then
		pass "vlan: the gateway's 54 goes nowhere: 53 alone"
	else
		fail "vlan: the gateway's 54 went on"
	fi
	if dropped_at $A 100.64.0.6 53 7105 $I 192.168.0.53; then
		pass "vlan: another client's 53 is not the resolver, and dropped"
	else
		fail "vlan: another client's 53 went on"
	fi
	if at $A 203.0.113.1 53 7106 $I 203.0.113.1; then
		pass "vlan: an address outside the block ending .1: not the resolver"
	else
		fail "vlan: 203.0.113.1:53 did not go where it was sent"
	fi
	# From the second network, routing the block via the router: no port.
	ip -n $J route add 100.64.0.0/10 via 198.51.100.254
	if dropped_at $J 100.64.0.1 53 7107 $I 192.168.0.53; then
		pass "vlan: from the LAN, a gateway's 53 is not the resolver"
	else
		fail "vlan: the LAN reached the resolver through a gateway"
	fi
	ip -n $J route del 100.64.0.0/10
	# A resolver out another device than the uplink: none reached.
	ip netns exec $R "$B/net_apply" dns "$1" "$2" 198.51.100.1
	if dropped_at $A 100.64.0.1 53 7108 $J 198.51.100.1; then
		pass "vlan: a resolver out another device is not reached"
	else
		fail "vlan: a resolver out another device was reached"
	fi
	# A change: the old flow (the same source port) is dropped at once,
	# a new one reaches the new resolver.
	ip netns exec $R "$B/net_apply" dns "$1" "$2" 192.168.0.53
	at $A 100.64.0.1 53 7109 $I 192.168.0.53; _a=$?
	ip netns exec $R "$B/net_apply" dns "$1" "$2" 172.16.0.53
	dropped_at $A 100.64.0.1 53 7109 $I 192.168.0.53; _b=$?
	at $A 100.64.0.1 53 7110 $I 172.16.0.53; _c=$?
	if [ $_a = 0 ] && [ $_b = 0 ] && [ $_c = 0 ]; then
		pass "vlan: a new resolver: the old flow dropped, the new one reached"
	else
		fail "vlan: a new resolver" "old $_a, stale $_b, new $_c"
	fi
	ip netns exec $R "$B/net_apply" dns "$1" "$2" 0
	if dropped_at $A 100.64.0.1 53 7111 $I 172.16.0.53; then
		pass "vlan: no resolver: a gateway's 53 goes nowhere"
	else
		fail "vlan: with no resolver a gateway's 53 went on"
	fi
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
	# Outside the block, and a .2: only the block's rule drops it.
	if dropped $A 198.51.100.2; then
		pass "$_m: a datagram from outside the block is dropped"
	else
		fail "$_m: a datagram from outside the block reached the internet"
	fi
	if dropped $A 100.64.0.0; then
		pass "$_m: a datagram from the /30's .0 is dropped: .2 alone"
	else
		fail "$_m: a datagram from the /30's .0 reached the internet"
	fi
	# An echo reply no request asked for: conntrack keeps no entry for
	# it, so it is invalid -- and with no entry, no masquerade either.
	icmp_arrives $A 0
	_rep=$?
	icmp_arrives $A 8
	_req=$?
	if [ $_rep = 1 ] && [ $_req = 0 ]; then
		pass "$_m: an invalid echo reply is dropped; a request arrives"
	else
		fail "$_m: the request was lost, or the invalid reply arrived" \
		    "reply: $_rep request: $_req (0 arrived, 1 not, 2 no receiver)"
	fi
	if reach $R 10.0.0.1 && reach $R 172.16.0.1 &&
	    reach $R 192.168.0.1 && reach $R 169.254.0.1; then
		pass "$_m: the router reaches each private and link-local range"
	else
		fail "$_m: the router does not reach the private ranges"
	fi
	_lan=""
	for _p in 10.0.0.1 172.16.0.1 192.168.0.1 169.254.0.1; do
		reach $A $_p && _lan="$_lan $_p"
	done
	if [ -z "$_lan" ]; then
		pass "$_m: a client reaches no private or link-local range"
	else
		fail "$_m: a client reached$_lan"
	fi
	# The second device, the second network routing the block back: dom0
	# masquerades out any device, so a client reaches it; the net VM
	# sends a client's packet out its uplink alone.
	ip -n $J route add 100.64.0.0/10 via 198.51.100.254
	if [ -z "$3" ]; then
		if reach $R 198.51.100.1 && reach $A 198.51.100.1; then
			pass "$_m: no uplink named: a client reaches up1"
		else
			fail "$_m: no uplink named: a client did not reach up1"
		fi
	elif reach $R 198.51.100.1 && ! reach $A 198.51.100.1; then
		pass "$_m: a client's packet goes out the uplink alone"
	else
		fail "$_m: a client reached out a device that is not the uplink"
	fi
	ip -n $J route del 100.64.0.0/10

	if [ "$_m" = vlan ]; then
		dns_rows "$2" "$3"
	elif dropped_at $A 100.64.0.1 53 7001 $I 192.168.0.53; then
		pass "$_m: dom0 sends no client's DNS on: its gateway's 53 is dropped"
	else
		fail "$_m: a client's DNS to its dom0 gateway went on"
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
	# An address of the block routed out a device that is no port: the
	# router's own datagram reaches it, nothing is forwarded to it.
	if arrives $R 198.51.100.254 100.64.0.100 $J &&
	    dropped $I 203.0.113.1 100.64.0.100 $J; then
		pass "$_m: nothing goes to the client block out a device no port"
	else
		fail "$_m: a packet to the block went out a device that is no port"
	fi
	if [ "$_m" = vlan ]; then
		bare && _bare=yes || _bare=no
		if [ "$_bare" = yes ]; then
			pass "$_m: open uplink: the bare trunk crosses the router"
		else
			fail "$_m: open uplink: the bare trunk's baseline is wrong"
		fi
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
	if [ "$_m" = vlan ]; then
		if [ "$_bare" = yes ] && ! bare; then
			pass "$_m: closed uplink: the bare trunk opens nothing"
		else
			fail "$_m: closed uplink: the bare trunk opened a connection"
		fi
	fi
}

# The net VM's bare trunk device, "tr0" itself, is no port: a frame that
# comes up it untagged, from outside the block, to the internet host,
# which routes it back.  0 when the ping came back.
bare() {
	ip -n $R addr replace 10.99.0.1/30 dev tr0
	ip -n $A addr replace 10.99.0.2/30 dev lA
	ip -n $I route replace 10.99.0.0/30 via 203.0.113.254
	ip -n $A route replace 203.0.113.1/32 via 10.99.0.1 dev lA
	reach $A 203.0.113.1
	_r=$?
	ip -n $A route del 203.0.113.1/32
	return $_r
}

run tap swmt
run vlan tr0. up0

tally_done
