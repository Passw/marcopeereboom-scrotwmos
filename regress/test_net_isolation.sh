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
# with two guest taps and an uplink; we push real traffic and prove a nat
# guest reaches the internet (masqueraded) but not another guest, not the
# host, and cannot spoof its source.  Guest-facing veths are named "swmt*"
# so the interface-keyed rules match them exactly as they match real taps.
#
# Then the uplink closed as the dom0 closes it (net_nat_uplink_close): the
# internet opens nothing into the router or through it to a guest, and the
# router's and the guests' own connections still get their replies.
#
# Needs root (network namespaces), ip(8), and ping.  All work is in
# throwaway netns removed on exit; the host is never touched.

B="${1:-../build/regress}"
. "$(dirname "$0")/tally.sh"
PLAN=13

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

for n in $R $A $G $I; do
	ip netns add "$n" || skip "cannot create a network namespace"
done

# guestA <-> router(swmt0), guestB <-> router(swmt1), internet <-> router(up0).
ip link add gA type veth peer name swmt0
ip link set gA netns $A; ip link set swmt0 netns $R
ip link add gB type veth peer name swmt1
ip link set gB netns $G; ip link set swmt1 netns $R
ip link add iI type veth peer name up0
ip link set iI netns $I; ip link set up0 netns $R

ip -n $R addr add 100.64.0.1/30 dev swmt0;    ip -n $R link set swmt0 up
ip -n $R addr add 100.64.0.5/30 dev swmt1;    ip -n $R link set swmt1 up
ip -n $R addr add 203.0.113.254/24 dev up0;   ip -n $R link set up0 up
ip -n $R link set lo up
ip -n $A addr add 100.64.0.2/30 dev gA; ip -n $A link set gA up
ip -n $A route add default via 100.64.0.1
ip -n $G addr add 100.64.0.6/30 dev gB; ip -n $G link set gB up
ip -n $G route add default via 100.64.0.5
# The internet host has NO route back to the guest block: a guest can only
# get a reply if its source was masqueraded to the uplink address.
ip -n $I addr add 203.0.113.1/24 dev iI; ip -n $I link set iI up

ip netns exec $R sysctl -q -w net.ipv4.ip_forward=1
# Defeat rp_filter so the anti-spoof case proves the nftables rule, not the
# kernel's reverse-path check (which the host may run in loose mode anyway).
ip netns exec $R sysctl -q -w net.ipv4.conf.all.rp_filter=0
ip netns exec $R sysctl -q -w net.ipv4.conf.swmt0.rp_filter=0 2>/dev/null

if ip netns exec $R "$B/net_apply"; then
	pass "the ruleset applies"
else
	fail "net_nat_ensure failed to apply the ruleset"
fi

reach() { ip netns exec "$1" ping -c1 -W1 "$2" >/dev/null 2>&1; }

if reach $A 203.0.113.1; then
	pass "guest reaches the internet, masqueraded"
else
	fail "guest cannot reach the internet"
fi
if reach $A 100.64.0.6; then
	fail "guest reached another guest"
else
	pass "guest cannot reach another guest"
fi
if reach $A 100.64.0.1; then
	fail "guest reached a host address"
else
	pass "guest cannot reach the host"
fi

# UDP: a legitimately-sourced datagram reaches the internet (masqueraded);
# a spoofed-source datagram is dropped by the anti-spoof rule.
ip netns exec $I "$B/net_udp" recv 4445 & rpid=$!
sleep 1
ip netns exec $A "$B/net_udp" spoof 100.64.0.2 203.0.113.1 4445
if wait $rpid; then
	pass "a legit guest datagram reaches the internet"
else
	fail "a legit guest datagram was lost"
fi

ip netns exec $I "$B/net_udp" recv 4445 & rpid=$!
sleep 1
ip netns exec $A "$B/net_udp" spoof 8.8.8.8 203.0.113.1 4445
if wait $rpid; then
	fail "a spoofed-source datagram reached the internet"
else
	pass "a spoofed-source datagram is dropped"
fi

# --- the uplink closed (net_nat_uplink_close), as the dom0 closes it before
# it takes an address.  The internet host routes the guest block via the
# router, the way a LAN host could.
ip -n $I route add 100.64.0.0/10 via 203.0.113.254
if reach $I 203.0.113.254 && reach $I 100.64.0.2; then
	pass "open uplink: the internet reaches the router and, routed, a guest"
else
	fail "open uplink: the baseline is wrong (the legs below prove nothing)"
fi
if ip netns exec $R "$B/net_apply" uplink; then
	pass "the uplink closes"
else
	fail "net_nat_uplink_close failed to apply"
fi
if reach $I 203.0.113.254; then
	fail "closed uplink: the internet opened a connection to the router"
else
	pass "closed uplink: the internet opens nothing to the router"
fi
if reach $R 203.0.113.1; then
	pass "closed uplink: the router's own connection out gets its reply"
else
	fail "closed uplink: the router's reply was dropped"
fi
if reach $I 100.64.0.2; then
	fail "closed uplink: the internet reached a guest through the router"
else
	pass "closed uplink: the internet reaches no guest through the router"
fi
if reach $A 203.0.113.1; then
	pass "closed uplink: a guest still reaches the internet"
else
	fail "closed uplink: a guest lost the internet"
fi
# A guest launch re-runs net_nat_ensure, which flushes its own chains only.
if ip netns exec $R "$B/net_apply" && ! reach $I 203.0.113.254; then
	pass "closed uplink: re-applying the guest rules leaves it closed"
else
	fail "closed uplink: re-applying the guest rules opened it"
fi

tally_done
