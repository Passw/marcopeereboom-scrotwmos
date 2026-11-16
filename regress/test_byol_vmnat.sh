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
# test_byol_vmnat -- byol's NAT bridge vmnat0 (swmtool vmnat, its
# service's run), in a net and mount namespace of its own, the host's;
# a guest's namespace on the bridge by a veth (gh0 here, its port; gg0
# there, 10.83.87.5/24, its default route the gateway), a LAN host's by
# another (oh0 here, 192.0.2.1/24; oo0 there, 192.0.2.2/24), and a
# session client's on a port (swmt0 here, 100.64.0.5/30; cc0 there,
# 100.64.0.6/30), the session NAT's rules laid by nat_ensure.  The
# host's network, ruleset and /etc are not touched.
#
#   made      swmtool vmnat, the service's, laid and watching: vmnat0 a
#	      bridge, its MAC 02:00:0a:53:57:01, 10.83.87.1/24, up; IPv6
#	      off on it; IPv4 forwarding on
#   again     a second one beside it: laid, the same address alone
#   out       the guest reaches the LAN host, which has no route to the
#	      subnet: masqueraded
#   in        the LAN host's route to the subnet via the host taken, the
#	      host's gateway address reached by it; the guest not
#   spoof     the guest's packet from 10.9.9.9, routed back to it: no
#	      reply
#   ipv6      IPv6 on vmnat0 by hand, routed: the gateway reached, no
#	      IPv6 host past it
#   client    a session client takes in the guest's echo requests while
#	      the session's rules are not there (its count, one way);
#	      with them, none; nor the LAN host's,
#	      routing the client block via the host
#   dns       the host's resolv.conf the test's (an overlay on /etc): a
#	      guest's query to the gateway's 53 answered by the host's
#	      resolver, dns_serve on 192.0.2.2 in O, said at the start,
#	      and one over TCP; resolv.conf replaced by rename, said, the
#	      next query 192.0.2.3's; the LAN host's query to the
#	      gateway the host's own dns_serve's there, sent on to none;
#	      a link to a loopback stub alone, "no DNS" said, the guest's
#	      query dropped, the host's own on the gateway not reached;
#	      the stub written again, the same, then the link's target
#	      replaced: the resolver back, "no DNS" said once
#   healed    the watch stopped, the table swm-nat gone (nat_ensure -d, a
#	      flush with no nft): the guest cut off, the LAN host and IPv6
#	      through, the LAN host's requests into the client (so
#	      LANCLIENT 0 is the rule's), a ping of the LAN host's into
#	      the guest answered; the watch on: the rules laid again and
#	      said, one line (none before), that ping's flow flushed and
#	      its next request dropped, the guest out, the LAN-in, spoof
#	      and IPv6 drops back, the guest's query answered again
#
# The watch runs in a PID namespace of its own (unshare --kill-child):
# the test gone, it is.  Each wait blocks on the write it waits for
# (tail -f into a FIFO), never a timer's poll.
#
# The bridge's drop of an invalid packet is test_net_nat's (its rules
# read back): no tool here makes one.
#
# usage: sh test_byol_vmnat.sh [builddir]  (root)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
SWMTOOL="$(cd "$(dirname "$0")/.." && pwd)/build/installer/swmtool"

# In the namespaces; each result a KEY=value line in $W/res.
if [ "${2:-}" = inner ]; then
	W=$3
	mount -t sysfs sysfs /sys	# this net namespace's links
	ip link set lo up
	. "$(dirname "$0")/wait.sh"	# waitfor, waitline
	# peer LINK PEER: a namespace of its own, a sleep's, its pid in $P,
	# its line on a FIFO once in it; a veth LINK here, PEER there and
	# up.  0, or 1.
	peer() {
		mkfifo "$W/peer.fifo" || return 1
		unshare --net sh -c 'echo in > "$1"; exec sleep 180' sh \
		    "$W/peer.fifo" &
		P=$!
		timeout 10 head -n 1 "$W/peer.fifo" > /dev/null
		_r=$?
		rm -f "$W/peer.fifo"
		[ "$_r" = 0 ] &&
		    ip link add "$1" type veth peer name "$2" &&
		    ip link set "$2" netns "$P" &&
		    nsenter -t "$P" -n ip link set "$2" up &&
		    ip link set "$1" up
	}
	# at PID CMD...: CMD in PID's net namespace.
	at() {
		_t=$1
		shift
		nsenter -t "$_t" -n "$@"
	}
	# reach PID ADDR [ping words]: one ping from PID's namespace
	# answered.
	reach() {
		_t=$1 _a=$2
		shift 2
		at "$_t" ping -c 1 -W 2 "$@" "$_a" > /dev/null 2>&1
	}
	# said KEY COND: KEY=yes in the results when COND holds.
	said() {
		eval "$2" && echo "$1=yes" >> "$W/res"
	}
	# vmnat_kill PID: the watcher under unshare PID killed.  unshare
	# --fork ignores TERM while it waits, and the watcher, its PID
	# namespace's init, takes from here no signal it has no handler
	# for but KILL and STOP: KILL to it, and unshare ends with it.
	vmnat_kill() {
		kill -KILL $(pgrep -P "$1") 2> /dev/null
		wait "$1" 2> /dev/null
	}
	# gone: every process of the test's ended.
	gone() {
		vmnat_kill "$U"
		kill $PIDS 2> /dev/null
	}
	setup_no() {
		echo "SETUP=no" >> "$W/res"
		gone
		exit 0
	}
	# ask KEY PID [dnstcp]: one A query from PID's namespace to the
	# gateway's 53, UDP, or TCP with dnstcp (netprobe, the gateway its
	# resolv.conf's in a mount namespace of its own); KEY=yes when
	# answered.
	ask() {
		at "$2" unshare --mount sh -c 'mount --bind "$1" \
		    /etc/resolv.conf && exec "$2" q "$3" probe.test' sh \
		    "$W/gw.resolv" "$B/netprobe" "${3:-dns}" > "$W/ask.out" 2>&1
		grep -q 'DNS[A-Z]*-OK' "$W/ask.out" && echo "$1=yes" >> "$W/res"
	}
	# queries KEY: KEY_Q=<the queries each dns_serve took so far>, .2's,
	# .3's and the gateway's.
	queries() {
		_a=$(grep -c ' type 1$' "$W/dns2.out")
		_b=$(grep -c ' type 1$' "$W/dns3.out")
		_c=$(grep -c ' type 1$' "$W/dnsgw.out")
		echo "$1_Q='$_a $_b $_c'" >> "$W/res"
	}
	# nth ERE N: the Nth line of the watch's to match ERE, 10 s at most.
	nth() {
		waitfor "$W/vmnat.out" 10 "/$1/ && ++c == $2 { f = 1; exit }
		    END { exit !f }"
	}

	# The host's resolv.conf the test's, on an overlay of /etc: its
	# resolver O's dns_serve on 192.0.2.2.  None of the host's touched.
	if ! { mkdir -p "$W/etc.up" "$W/etc.work" &&
	    mount --make-rprivate / &&
	    mount -t overlay -o lowerdir=/etc,upperdir="$W/etc.up" \
	    -o workdir="$W/etc.work" overlay /etc; }; then
		echo "ETC=no" > "$W/res"
		exit 0
	fi
	rm -f /etc/resolv.conf
	echo "nameserver 192.0.2.2" > /etc/resolv.conf

	# The service's swmtool vmnat: it lays, says so, then watches.  In
	# a PID namespace of its own, its unshare's ($U) child: unshare
	# gone, it is killed.  $V the watcher, for its stop and its go.
	PIDS=
	unshare --pid --kill-child "$SWMTOOL" vmnat > "$W/vmnat.out" 2>&1 &
	U=$!
	waitline "$W/vmnat.out" 10 NAT
	echo "RUN=$?" > "$W/res"
	V=$(pgrep -P "$U")
	{
		echo "MAC=$(cat /sys/class/net/vmnat0/address 2>/dev/null)"
		[ -d /sys/class/net/vmnat0/bridge ] && echo "BRIDGE=yes"
		echo "FLAGS=$(cat /sys/class/net/vmnat0/flags 2>/dev/null)"
		echo "V6OFF=$(cat /proc/sys/net/ipv6/conf/vmnat0/disable_ipv6 \
		    2>/dev/null)"
		echo "FWD=$(cat /proc/sys/net/ipv4/ip_forward)"
	} >> "$W/res"
	unshare --pid --kill-child "$SWMTOOL" vmnat > "$W/again.out" 2>&1 &
	_v=$!
	waitline "$W/again.out" 10 NAT
	echo "AGAIN=$?" >> "$W/res"
	vmnat_kill "$_v"
	echo "ADDRS='$(ip -4 -o addr show dev vmnat0 | awk '{ print $4 }' |
	    tr '\n' ' ')'" >> "$W/res"

	peer gh0 gg0 || setup_no
	G=$P PIDS="$PIDS $P"
	peer oh0 oo0 || setup_no
	O=$P PIDS="$PIDS $P"
	peer swmt0 cc0 || setup_no
	C=$P PIDS="$PIDS $P"
	ip link set gh0 master vmnat0 &&
	    at "$G" ip link set lo up &&
	    at "$G" ip addr add 10.83.87.5/24 dev gg0 &&
	    at "$G" ip route add default via 10.83.87.1 &&
	    ip addr add 192.0.2.1/24 dev oh0 &&
	    at "$O" ip addr add 192.0.2.2/24 dev oo0 &&
	    ip addr add 100.64.0.5/30 dev swmt0 &&
	    at "$C" ip addr add 100.64.0.6/30 dev cc0 &&
	    at "$C" ip route add default via 100.64.0.5 || setup_no

	# out: no route back to the subnet there, so a reply is the
	# masquerade's.
	said OUT 'reach "$G" 192.0.2.2'
	# in: the LAN host routes the subnet via the host.
	at "$O" ip route add 10.83.87.0/24 via 192.0.2.1
	echo "ROUTE=$?" >> "$W/res"
	said GW 'reach "$O" 10.83.87.1'
	said IN 'reach "$O" 10.83.87.5'
	# spoof: a source not the subnet's, its reply routed back to it.
	at "$G" ip addr add 10.9.9.9/32 dev gg0 &&
	    ip route add 10.9.9.9/32 via 10.83.87.5 dev vmnat0 &&
	    at "$O" ip route add 10.9.9.0/24 via 192.0.2.1 &&
	    echo "SPOOFSET=yes" >> "$W/res"
	said SPOOF 'reach "$G" 192.0.2.2 -I 10.9.9.9'
	# ipv6: on vmnat0 by hand, each side routed.
	echo 0 > /proc/sys/net/ipv6/conf/vmnat0/disable_ipv6 &&
	    echo 1 > /proc/sys/net/ipv6/conf/all/forwarding &&
	    ip -6 addr add fd00:1::1/64 dev vmnat0 nodad &&
	    ip -6 addr add fd00:2::1/64 dev oh0 nodad &&
	    at "$G" ip -6 addr add fd00:1::5/64 dev gg0 nodad &&
	    at "$G" ip -6 route add default via fd00:1::1 &&
	    at "$O" ip -6 addr add fd00:2::2/64 dev oo0 nodad &&
	    at "$O" ip -6 route add fd00:1::/64 via fd00:2::1 &&
	    echo "V6SET=yes" >> "$W/res"
	said V6GW 'reach "$G" fd00:1::1 -6'
	said V6 'reach "$G" fd00:2::2 -6'
	# client: the echo requests the client takes in, one way: its reply
	# to 10.83.87.x the session's own LAN drop may stop, its count no.
	# Before the session's rules, then with them.
	echos() {
		at "$C" awk '/^Icmp:/ { if (!c) { for (i = 1; i <= NF; i++)
		    if ($i == "InEchos") c = i } else print $c }' /proc/net/snmp
	}
	# probe KEY PID: KEY=<the echo requests PID's three pings brought>.
	probe() {
		_b=$(echos)
		at "$2" ping -c 3 -i 0.2 -W 1 100.64.0.6 > /dev/null 2>&1
		echo "$1=$(($(echos) - _b))" >> "$W/res"
	}
	probe CLIENT0 "$G"
	"$B/nat_ensure" swmt > "$W/ensure.out" 2>&1
	echo "ENSURE=$?" >> "$W/res"
	probe CLIENT "$G"
	at "$O" ip route add 100.64.0.0/10 via 192.0.2.1
	echo "LANROUTE=$?" >> "$W/res"
	probe LANCLIENT "$O"

	# dns: the guests' resolver, their gateway's 53 sent on to the
	# host's (O's dns_serve on .2 and .3), a dns_serve of the host's own
	# on the gateway to show a query not sent on.  Each change of
	# resolv.conf waited on by its line, the Nth.
	at "$O" ip addr add 192.0.2.3/24 dev oo0
	at "$O" "$B/dns_serve" 192.0.2.2 198.51.100.2 170 > "$W/dns2.out" \
	    2>&1 &
	PIDS="$PIDS $!"
	at "$O" "$B/dns_serve" 192.0.2.3 198.51.100.3 170 > "$W/dns3.out" \
	    2>&1 &
	PIDS="$PIDS $!"
	"$B/dns_serve" 10.83.87.1 198.51.100.1 170 > "$W/dnsgw.out" 2>&1 &
	PIDS="$PIDS $!"
	for _f in dns2 dns3 dnsgw; do
		waitline "$W/$_f.out" 10 "up on" || setup_no
	done
	echo "nameserver 10.83.87.1" > "$W/gw.resolv"
	said DNS_SAID 'grep -q "guests. resolver 192\.0\.2\.2, the host" \
	    "$W/vmnat.out"'
	ask DNS "$G"
	queries DNS
	# tcp: a query over TCP through the same DNAT, the resolver's.
	ask TCP "$G" dnstcp
	_a=$(grep -c ' type 1 tcp$' "$W/dns2.out")
	_b=$(grep -c ' type 1 tcp$' "$W/dnsgw.out")
	echo "TCP_Q='$_a $_b'" >> "$W/res"
	# moved: resolv.conf replaced by rename, the next query the new one's.
	echo "nameserver 192.0.2.3" > /etc/resolv.conf.new &&
	    mv /etc/resolv.conf.new /etc/resolv.conf
	said MOVED_SAID 'nth "guests. resolver 192\\.0\\.2\\.3" 1'
	ask MOVED "$G"
	queries MOVED
	# lan: the LAN host's query to the gateway, not the vmnat0 subnet's:
	# the host's own dns_serve's, never sent on.
	ask LAN "$O"
	queries LAN
	# stub: a link to a loopback stub alone: no DNS, said; a query to the
	# gateway dropped, not the host's own dns_serve's.
	mkdir -p "$W/stub"
	echo "nameserver 127.0.0.53" > "$W/stub/resolv.conf"
	ln -s "$W/stub/resolv.conf" /etc/resolv.conf.new &&
	    mv -T /etc/resolv.conf.new /etc/resolv.conf
	said STUB_SAID 'nth "no DNS: the host has no resolver a guest can use" 1'
	ask STUB "$G"
	queries STUB
	# follow: the stub written again, still none; then the link's target
	# replaced by rename in its own directory: the resolver back, the
	# "no DNS" line said once.
	printf '# again\nnameserver 127.0.0.53\n' > "$W/stub/resolv.conf"
	echo "nameserver 192.0.2.2" > "$W/stub/resolv.conf.new" &&
	    mv "$W/stub/resolv.conf.new" "$W/stub/resolv.conf"
	said FOLLOW_SAID 'nth "guests. resolver 192\\.0\\.2\\.2" 2'
	echo "NODNS=$(grep -c 'no DNS' "$W/vmnat.out")" >> "$W/res"
	ask FOLLOW "$G"
	queries FOLLOW

	# healed: the watch stopped, the table swm-nat gone (nat_ensure -d,
	# a flush with no nft); then the watch on again: it lays the rules
	# again, says so once, flushes the flow the LAN host opened in
	# meanwhile, and every drop is back.
	kill -STOP "$V"
	"$B/nat_ensure" -d > "$W/flush.out" 2>&1
	echo "FLUSH=$?" >> "$W/res"
	# The LAN host's route to the subnet: its reach of the guest, then
	# gone, so a reply to the guest is the masquerade's alone.
	said IN_FLUSHED 'reach "$O" 10.83.87.5'
	at "$O" ip route del 10.83.87.0/24
	said FLUSHED 'reach "$G" 192.0.2.2'
	said V6_FLUSHED 'reach "$G" fd00:2::2 -6'
	probe LANCLIENT_FLUSHED "$O"
	# A flow in, opened while gone: the LAN host's pings, one id, each
	# answered; ping -O says each one not answered.
	at "$O" ip route add 10.83.87.0/24 via 192.0.2.1
	at "$O" ping -O -n -i 0.2 10.83.87.5 > "$W/inflow.out" 2>&1 &
	_p=$!
	said INFLOW 'waitline "$W/inflow.out" 10 "bytes from"'
	echo "LAID0=$(grep -c 'laid again' "$W/vmnat.out")" >> "$W/res"
	kill -CONT "$V"
	said HEALSAID 'waitline "$W/vmnat.out" 10 "rules flushed, laid again"'
	# The heal's flush of it: its next request a new flow, dropped.
	_l=$(wc -l < "$W/inflow.out")
	said INFLOW_CUT "waitfor '$W/inflow.out' 10 'NR > $_l &&
	    /no answer yet/ { f = 1; exit } END { exit !f }'"
	kill "$_p"
	wait "$_p" 2> /dev/null
	at "$O" ip route del 10.83.87.0/24
	said HEALED 'reach "$G" 192.0.2.2'
	at "$O" ip route add 10.83.87.0/24 via 192.0.2.1
	said IN_HEALED 'reach "$O" 10.83.87.5'
	said SPOOF_HEALED 'reach "$G" 192.0.2.2 -I 10.9.9.9'
	said V6_HEALED 'reach "$G" fd00:2::2 -6'
	ask DNS_HEALED "$G"
	queries DNS_HEALED
	echo "LAID1=$(grep -c 'laid again' "$W/vmnat.out")" >> "$W/res"
	gone
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=27

[ "$(id -u)" = 0 ] || skip "not root"
[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
[ -x "$B/nat_ensure" ] || skip "no nat_ensure (make -C regress)"
for _h in dns_serve netprobe; do
	[ -x "$B/$_h" ] || skip "no $_h (make -C regress)"
done
for _c in ip unshare nsenter ping pgrep; do
	command -v "$_c" > /dev/null 2>&1 || skip "no $_c"
done
W=$(mktemp -d "${TMPDIR:-/tmp}/byolvmnat.XXXXXX") || exit 1
trap 'rm -rf "${W:?}"' EXIT

timeout 180 unshare --net --mount --fork sh "$0" "$B" inner "$W"
[ -r "$W/res" ] || skip "the namespaces did not run"
. "$W/res"
[ "${ETC:-}" = no ] && skip "no overlay on /etc"

_f=${FLAGS:-0x0}
if [ "${RUN:-}" = 0 ] && [ "${BRIDGE:-}" = yes ] &&
    [ "${MAC:-}" = 02:00:0a:53:57:01 ] && [ "${_f%[13579bdf]}" != "$_f" ]; then
	pass "made: vmnat0 a bridge, its MAC 02:00 and the gateway's, up"
else
	cat "$W/vmnat.out"
	fail "made: run ${RUN:-?}, bridge ${BRIDGE:-no}, MAC ${MAC:-none}, flags $_f"
fi
[ "${V6OFF:-}" = 1 ] && [ "${FWD:-}" = 1 ] &&
    pass "made: IPv6 off on vmnat0, IPv4 forwarding on" ||
    fail "made: disable_ipv6 ${V6OFF:-?}, ip_forward ${FWD:-?}"
grep -qx 'vmnat0: 10.83.87.1/24, NAT' "$W/vmnat.out" &&
    pass "made: one status line" || fail "made: said" "$(cat "$W/vmnat.out")"
[ "${AGAIN:-}" = 0 ] && [ "${ADDRS:-}" = "10.83.87.1/24 " ] &&
    pass "again: a second laid, 10.83.87.1/24 its one address" ||
    fail "again: exit ${AGAIN:-?}, addresses '${ADDRS:-}'" \
    "$(cat "$W/again.out")"
grep -q '^SETUP=no' "$W/res" && skip "no veth across the namespaces"
[ "${OUT:-}" = yes ] &&
    pass "out: the guest reaches a LAN host with no route back" ||
    fail "out: no reply"
[ "${ROUTE:-}" = 0 ] && [ "${GW:-}" = yes ] &&
    pass "in: the LAN host's route via the host, the gateway reached" ||
    fail "in: route ${ROUTE:-?}, gateway ${GW:-no}"
[ "${ROUTE:-}" = 0 ] && [ "${GW:-}" = yes ] && [ "${IN:-}" != yes ] &&
    pass "in: the LAN host opens nothing to the guest" ||
    fail "in: the LAN host reached the guest, or no route to prove it"
[ "${SPOOFSET:-}" = yes ] && [ "${SPOOF:-}" != yes ] &&
    pass "spoof: a source not the subnet's, no reply" ||
    fail "spoof: set ${SPOOFSET:-no}, reply ${SPOOF:-no}"
[ "${V6SET:-}" = yes ] && [ "${V6GW:-}" = yes ] && [ "${V6:-}" != yes ] &&
    pass "ipv6: the gateway on the bridge reached, nothing through it" ||
    fail "ipv6: set ${V6SET:-no}, gateway ${V6GW:-no}, through ${V6:-no}"
[ "${CLIENT0:-0}" = 3 ] &&
    pass "client: three echo requests in, no session rules (the control)" ||
    fail "client: ${CLIENT0:-?} echo requests in with no session rules"
# Without the session's in-port drop (net_nat_ensure's last rule) the
# guest's requests are forwarded into swmt0, masqueraded as its gateway:
# CLIENT is 3, and this fails.
[ "${ENSURE:-}" = 0 ] && [ "${CLIENT0:-0}" = 3 ] &&
    [ "${CLIENT:-}" = 0 ] &&
    pass "client: with the session's rules, no request of the guest's in" ||
    fail "client: ensure ${ENSURE:-?}, ${CLIENT:-?} requests in" \
    "$(cat "$W/ensure.out")"
[ "${ENSURE:-}" = 0 ] && [ "${LANROUTE:-}" = 0 ] &&
    [ "${LANCLIENT:-}" = 0 ] &&
    pass "client: a LAN host routing the block via the host, none in" ||
    fail "client: route ${LANROUTE:-?}, ${LANCLIENT:-?} LAN requests in"
[ "${DNS_SAID:-}" = yes ] && [ "${DNS:-}" = yes ] &&
    [ "${DNS_Q:-}" = "1 0 0" ] &&
    pass "dns: the guest asks its gateway, the host's resolver answers; said" ||
    fail "dns: said ${DNS_SAID:-no}, answered ${DNS:-no}, queries ${DNS_Q:-?}" \
    "$(cat "$W/vmnat.out" "$W/ask.out")"
[ "${TCP:-}" = yes ] && [ "${TCP_Q:-}" = "1 0" ] &&
    pass "dns: a query over TCP through the same DNAT, the resolver's" ||
    fail "dns: tcp: answered ${TCP:-no}, queries ${TCP_Q:-?}" \
    "$(cat "$W/ask.out")"
[ "${MOVED_SAID:-}" = yes ] && [ "${MOVED:-}" = yes ] &&
    [ "${MOVED_Q:-}" = "1 1 0" ] &&
    pass "dns: resolv.conf replaced by rename: said, the next query the new one's" ||
    fail "dns: moved: said ${MOVED_SAID:-no}, answered ${MOVED:-no}, queries ${MOVED_Q:-?}" \
    "$(cat "$W/vmnat.out")"
[ "${LAN:-}" = yes ] && [ "${LAN_Q:-}" = "1 1 1" ] &&
    pass "dns: the LAN host's query to the gateway the host's own, sent on to none" ||
    fail "dns: lan: answered ${LAN:-no}, queries ${LAN_Q:-?}"
[ "${STUB_SAID:-}" = yes ] && [ "${STUB:-}" != yes ] &&
    [ "${STUB_Q:-}" = "1 1 1" ] &&
    pass "dns: a loopback stub alone: no DNS, said; the guest's query dropped" ||
    fail "dns: stub: said ${STUB_SAID:-no}, answered ${STUB:-no}, queries ${STUB_Q:-?}" \
    "$(cat "$W/vmnat.out")"
[ "${FOLLOW_SAID:-}" = yes ] && [ "${NODNS:-}" = 1 ] &&
    [ "${FOLLOW:-}" = yes ] && [ "${FOLLOW_Q:-}" = "2 1 1" ] &&
    pass "dns: the link's target replaced: its resolver answers; no DNS said once" ||
    fail "dns: follow: said ${FOLLOW_SAID:-no}, no DNS ${NODNS:-?} times, answered ${FOLLOW:-no}, queries ${FOLLOW_Q:-?}" \
    "$(cat "$W/vmnat.out")"
[ "${FLUSH:-}" = 0 ] && [ "${FLUSHED:-}" != yes ] &&
    pass "healed: the table gone, the guest cut off" ||
    fail "healed: table ${FLUSH:-?}, yet a reply" "$(cat "$W/flush.out")"
[ "${IN_FLUSHED:-}" = yes ] &&
    pass "healed: gone, the LAN host reaches the guest (control)" ||
    fail "healed: gone, the LAN host still cut off"
[ "${V6_FLUSHED:-}" = yes ] &&
    pass "healed: gone, IPv6 through (control)" ||
    fail "healed: gone, IPv6 still cut off"
[ "${LANCLIENT_FLUSHED:-}" = 3 ] &&
    pass "healed: gone, the LAN host's requests in (control)" ||
    fail "healed: gone, ${LANCLIENT_FLUSHED:-?} LAN requests in"
[ "${HEALSAID:-}" = yes ] && [ "${HEALED:-}" = yes ] &&
    pass "healed: the watch lays the rules again, said; the guest out" ||
    fail "healed: said ${HEALSAID:-no}, out ${HEALED:-no}" \
    "$(cat "$W/vmnat.out")"
[ "${HEALED:-}" = yes ] && [ "${IN_HEALED:-}" != yes ] &&
    [ "${SPOOF_HEALED:-}" != yes ] && [ "${V6_HEALED:-}" != yes ] &&
    pass "healed: the LAN-in, spoof and IPv6 drops back" ||
    fail "healed: in ${IN_HEALED:-no}, spoof ${SPOOF_HEALED:-no}, v6 ${V6_HEALED:-no}"
[ "${DNS_HEALED:-}" = yes ] && [ "${DNS_HEALED_Q:-}" = "3 1 1" ] &&
    pass "healed: the DNS rule laid again, the guest's query answered" ||
    fail "healed: dns: answered ${DNS_HEALED:-no}, queries ${DNS_HEALED_Q:-?}"
[ "${LAID0:-}" = 0 ] && [ "${LAID1:-}" = 1 ] &&
    pass "healed: no 'laid again' line before the heal, one after" ||
    fail "healed: ${LAID0:-?} lines before, ${LAID1:-?} after" \
    "$(cat "$W/vmnat.out")"
[ "${INFLOW:-}" = yes ] && [ "${INFLOW_CUT:-}" = yes ] &&
    pass "healed: the flow the LAN host opened in while gone, cut" ||
    fail "healed: flow in ${INFLOW:-no}, cut ${INFLOW_CUT:-no}" \
    "$(tail -5 "$W/inflow.out" 2>/dev/null)"
tally_done
