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
# test_byol_vmnat -- byol's NAT bridge vmfull0 (swmtool vmnat, its
# service's run), in a net and mount namespace of its own, the host's;
# a guest's namespace on the bridge by a veth (swmq0a0b0c0 here, its
# port, named as swmtool vm run names a VM's tap; gg0 there,
# 10.83.87.5/24, its default route the gateway), a LAN host's by
# another (oh0 here, 192.0.2.1/24; oo0 there, 192.0.2.2/24), and a
# session client's on a port (swmt0 here, 100.64.0.5/30; cc0 there,
# 100.64.0.6/30), the session NAT's rules laid by nat_ensure.  The
# host's network, ruleset and /etc are not touched.
#
#   made      swmtool vmnat, the service's, laid and watching: vmfull0 a
#	      bridge, its MAC 02:00:0a:53:57:01, 10.83.87.1/24, up; IPv6
#	      off on it; IPv4 forwarding on
#   again     a second one beside it: laid, the same address alone
#   out       the guest reaches the LAN host, which has no route to the
#	      subnet: masqueraded
#   in        the LAN host's route to the subnet via the host taken, the
#	      host's gateway address reached by it; the guest not
#   spoof     the guest's packet from 10.9.9.9, routed back to it: no
#	      reply
#   ipv6      IPv6 on vmfull0 by hand, routed: none from the guest's
#	      port, the gateway's either (the pins)
#   pin       the guests' YAMLs, G's and H's (52:54:00:0a:0b:0c at .5,
#	      0d:0e:0f at .6), read at the start, both pinned, said; G's
#	      source .9, not its own, dropped; H off the bridge, G answering
#	      for H's .6: the host reaches no .6; G's unasked ARP claiming
#	      the gateway's .1: not H's entry (H takes unasked ARP); G with
#	      a MAC no guest has cut off, its own again through; later, G's
#	      port a container's (swmc0a0b0c0), the container's MAC and
#	      address from H's port cut off; after the heal, the pins back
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
#   fwd       a VM's YAML (a tmpfs on /var/lib): vm port adds tcp:8080:80,
#	      the watch's HUP lays it, said; the LAN host and the host
#	      itself reach 192.0.2.1:8080, the guest's listener on 80; a
#	      spoofed source of the subnet's sends the guest no segment;
#	      the guest's own
#	      connect to it (hairpin) not its forward; the box's own udp
#	      53 refused; a port the host listens on (udp 5353) refused,
#	      then, its socket gone, the LAN host's unanswered query's flow
#	      flushed at the add of udp 5353 to the guest's dns_serve on
#	      53, which answers the next; after the heal
#	      the forward is back, and a session's client on its port, its
#	      session's rules gone, reaches none (the guest's log); vm port
#	      rm and the HUP: gone, its flows flushed, said; then a
#	      container's YAML on that address, ct port's forward, the
#	      same, list -v saying it; a broken YAML beside it skipped and
#	      said, the forward laid still; its YAML gone, none kept
#   vtap      a VM's tap on lan0 (swmq4455aa0, a veth here): its own
#	      MAC's frames through, IPv4 and IPv6; another MAC's, a DHCP
#	      offer, a router's advertisement and a DHCPv6 server's none
#   tapmac    a VM's tap's MAC set to H's (as its fd's holder may), the
#	      watch stopped: the host's pings of H not sent out it; the
#	      watch on: the tap deleted, said, H answers again
#   fwdn      8, 11 and 64 forwards in H's YAML: laid on the HUP, laid
#	      again by the heal after the table's flush, the run up, the
#	      last forward reached
#   guest     a VM's guest on vmguest0 and a carrier's subnet of the
#	      host's (100.72.5.0/24): neither it nor the LAN reached,
#	      vmfull0's G reaches it; its DNS to the resolver on the LAN
#	      answered; a forward into it from the LAN and from vmfull0
#	      answered, the replies through
#   old       vmnat0, a bridge of vmnat's mark no vm_brs names, deleted at
#	      a new vmnat's start, said; a bridge of another MAC left
#   fail      a new vmnat whose lay fails (bridge-in another hook's):
#	      said, vmfull0 down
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
# The inner run's most, and its namespaces' holders' life: they outlive it.
RUN_S=300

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
		unshare --net sh -c 'echo in > "$1"; exec sleep "$2"' sh \
		    "$W/peer.fifo" "$RUN_S" &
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
	# segs PID: the TCP segments PID's namespace took so far.
	segs() {
		at "$1" awk '/^Tcp:/ { if (!c) { for (i = 1; i <= NF; i++)
		    if ($i == "InSegs") c = i } else print $c }' /proc/net/snmp
	}
	# fwd_probe PID [PORT]: netprobe's TCP verdict on the host's
	# 192.0.2.1:PORT (8080) from PID's namespace (empty: the host's
	# own), the listener a moment from up: tried each 0.2 s, 5 s at
	# most.
	fwd_probe() {
		_i=0
		while :; do
			_v=$(${1:+at "$1"} "$B/netprobe" n tcp 192.0.2.1 \
			    "${2:-8080}" 2>&1)
			[ "$_v" = "NETPROBE n TCP-OK" ] || [ $_i -ge 25 ] &&
			    break
			_i=$((_i + 1))
			sleep 0.2
		done
		printf '%s' "$_v"
	}
	# vmnat_kill PID: the watcher under unshare PID killed.  unshare
	# --fork ignores TERM while it waits, and the watcher, its PID
	# namespace's init, takes from here no signal it has no handler
	# for but KILL and STOP: KILL to it, and unshare ends with it.
	vmnat_kill() {
		kill -KILL $(pgrep -P "$1") 2> /dev/null
		wait "$1" 2> /dev/null
		[ "$1" != "${U:-}" ] || UGONE=1
	}
	# gone: every process of the test's ended.
	gone() {
		vmnat_kill "$U"
		kill $PIDS 2> /dev/null
	}
	setup_no() {	# a step failed: said, with vmnat's state then (its
			# run up, or its exit: unshare's, its child's)
		if [ -n "${UGONE:-}" ]; then
			_vs="stopped by the test"
		elif [ -n "${V:-}" ] && kill -0 "$V" 2> /dev/null; then
			_vs=up
		elif [ -n "${U:-}" ]; then
			wait "$U"
			_vs="exited $?"
		else
			_vs="not started"
		fi
		echo "SETUP=no SETUP_VMNAT='$_vs'" >> "$W/res"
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
	# vm_yaml NAME MAC3 HOST: NAME's YAML, its NIC on vmfull0 MAC
	# 52:54:00:MAC3 at 10.83.87.HOST.
	vm_yaml() {
		printf '%s\n' "netdev: bridge,id=n1,br=vmfull0" \
		    "device: virtio-net-pci,netdev=n1,mac=52:54:00:$2" \
		    "vmfull0: 10.83.87.$3" > "/var/lib/scrotwmos/vm/$1.yaml"
	}
	# hexs WORDS: WORDS' bytes as frame_send takes them, a MAC's colons
	# gone.
	hexs() {
		printf '%s' "$*" | tr -d ': '
	}
	# txt STR: STR's bytes in hex.
	txt() {
		printf '%s' "$1" | od -An -tx1 | tr -d ' \n'
	}
	# ipsum HEX: the 16-bit ones' complement sum of HEX, an IPv4
	# header with its checksum 0000, in hex.
	ipsum() {
		printf '%s' "$1" | awk 'function h(x, j, v) { v = 0
		    for (j = 1; j <= length(x); j++)
			v = v * 16 + index("0123456789abcdef",
			    tolower(substr(x, j, 1))) - 1
		    return v }
		    { for (i = 1; i <= length($0); i += 4)
		    s += h(substr($0, i, 4)) } END {
		    while (s > 65535) s = int(s / 65536) + s % 65536
		    printf "%04x", 65535 - s }'
	}
	# seen MARK SENDER HEX: the frames H takes holding MARK while
	# SENDER's namespace sends HEX on its link, three times.
	seen() {
		_m=$(txt "$1")
		at "$H" "$B/frame_send" -r hg0 "$1" 3 > "$W/seen.out" 2>&1 &
		_r=$!
		sleep 0.5
		for _i in 1 2 3; do
			at "$2" "$B/frame_send" "$3" "$4" 2> /dev/null
		done
		wait "$_r"
		cat "$W/seen.out"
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
	# The guests' YAMLs and services the test's, a tmpfs each: the
	# watch reads no forward of the host's VMs and containers, and vm
	# port's HUP reaches no vmnat of the host's.
	# /var/service a link (Void's, to /run/runit/runsvdir/current),
	# its target the one masked; under runbox, /run its own, none there
	# and no host vmnat to reach.
	if ! { mount -t tmpfs tmpfs /var/lib &&
	    { [ ! -d /var/service ] ||
	    mount -t tmpfs tmpfs "$(readlink -f /var/service)"; }; }; then
		echo "VARLIB=no" > "$W/res"
		exit 0
	fi

	# The guests pinned (net_nat_bridge_pin): G a VM's YAML, its NIC on
	# vmfull0 52:54:00:0a:0b:0c at 10.83.87.5, H another's, 0d:0e:0f at
	# .6, read at vmnat's start.
	mkdir -p /var/lib/scrotwmos/vm || setup_no
	vm_yaml g 0a:0b:0c 5
	vm_yaml h 0d:0e:0f 6

	# The service's swmtool vmnat: it lays, says so, then watches.  In
	# a PID namespace of its own, its unshare's ($U) child: unshare
	# gone, it is killed.  $V the watcher, for its stop and its go.
	PIDS=
	unshare --pid --kill-child "$SWMTOOL" vmnat > "$W/vmnat.out" 2>&1 &
	U=$!
	waitline "$W/vmnat.out" 10 "host alone"
	echo "RUN=$?" > "$W/res"
	V=$(pgrep -P "$U")
	{
		echo "MAC=$(cat /sys/class/net/vmfull0/address 2>/dev/null)"
		[ -d /sys/class/net/vmfull0/bridge ] && echo "BRIDGE=yes"
		echo "FLAGS=$(cat /sys/class/net/vmfull0/flags 2>/dev/null)"
		echo "V6OFF=$(cat /proc/sys/net/ipv6/conf/vmfull0/disable_ipv6 \
		    2>/dev/null)"
		echo "FWD=$(cat /proc/sys/net/ipv4/ip_forward)"
		echo "OTHERS='$(for _b in vmguest0 vmisolated0; do
		    printf '%s %s %s ' "$_b" \
		    "$(cat /sys/class/net/$_b/address 2>/dev/null)" \
		    "$(ip -4 -o addr show dev $_b | awk '{ print $4 }')"
		    done)'"
	} >> "$W/res"
	echo "GEN0=$("$B/nat_ensure" -l)" >> "$W/res"
	unshare --pid --kill-child "$SWMTOOL" vmnat > "$W/again.out" 2>&1 &
	_v=$!
	waitline "$W/again.out" 10 "host alone"
	echo "AGAIN=$?" >> "$W/res"
	# Its first lay filled the generation the live rules did not name.
	echo "GEN1=$("$B/nat_ensure" -l)" >> "$W/res"
	vmnat_kill "$_v"
	echo "ADDRS='$(ip -4 -o addr show dev vmfull0 | awk '{ print $4 }' |
	    tr '\n' ' ')'" >> "$W/res"

	peer swmq0a0b0c0 gg0 || setup_no
	G=$P PIDS="$PIDS $P"
	at "$G" ip link set gg0 address 52:54:00:0a:0b:0c || setup_no
	peer swmq0d0e0f0 hg0 || setup_no
	H=$P PIDS="$PIDS $P"
	ip link set swmq0d0e0f0 master vmfull0 &&
	    at "$H" ip link set hg0 address 52:54:00:0d:0e:0f &&
	    at "$H" ip addr add 10.83.87.6/24 dev hg0 || setup_no
	peer oh0 oo0 || setup_no
	O=$P PIDS="$PIDS $P"
	peer swmt0 cc0 || setup_no
	C=$P PIDS="$PIDS $P"
	ip link set swmq0a0b0c0 master vmfull0 &&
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
	    ip route add 10.9.9.9/32 via 10.83.87.5 dev vmfull0 &&
	    at "$O" ip route add 10.9.9.0/24 via 192.0.2.1 &&
	    echo "SPOOFSET=yes" >> "$W/res"
	said SPOOF 'reach "$G" 192.0.2.2 -I 10.9.9.9'
	# ipv6: on vmfull0 by hand, each side routed.
	echo 0 > /proc/sys/net/ipv6/conf/vmfull0/disable_ipv6 &&
	    echo 1 > /proc/sys/net/ipv6/conf/all/forwarding &&
	    ip -6 addr add fd00:1::1/64 dev vmfull0 nodad &&
	    ip -6 addr add fd00:2::1/64 dev oh0 nodad &&
	    at "$G" ip -6 addr add fd00:1::5/64 dev gg0 nodad &&
	    at "$G" ip -6 route add default via fd00:1::1 &&
	    at "$O" ip -6 addr add fd00:2::2/64 dev oo0 nodad &&
	    at "$O" ip -6 route add fd00:1::/64 via fd00:2::1 &&
	    echo "V6SET=yes" >> "$W/res"
	said V6GW 'reach "$G" fd00:1::1 -6'
	said V6 'reach "$G" fd00:2::2 -6'

	# pin: G and H said pinned at the start; H reaches the gateway.
	said PIN_SAID 'grep -qx "vmnat: 2 guests pinned" "$W/vmnat.out"'
	said PIN_H 'reach "$H" 10.83.87.1'
	# A source not its own address: G's from 10.83.87.9, H's.
	at "$G" ip addr add 10.83.87.9/32 dev gg0
	said PIN_IP 'reach "$G" 10.83.87.1 -I 10.83.87.9'
	at "$G" ip addr del 10.83.87.9/32 dev gg0
	# ARP: H off the bridge, G answers for H's .6, and claims the
	# gateway's .1 to H; the host reaches no .6, H's neighbor .1 stays
	# the bridge's MAC.
	ip link set swmq0d0e0f0 down
	at "$G" ip addr add 10.83.87.6/32 dev gg0
	ip neigh flush dev vmfull0 2> /dev/null
	said PIN_ARP 'ping -c 1 -W 2 10.83.87.6 > /dev/null 2>&1'
	at "$G" ip addr del 10.83.87.6/32 dev gg0
	ip link set swmq0d0e0f0 up
	# H takes an unasked ARP (arp_accept), its table empty: G's claim of
	# the gateway's .1, sent (arping's own word), would be its entry.
	if command -v arping > /dev/null 2>&1; then
		at "$H" sysctl -qw net.ipv4.conf.hg0.arp_accept=1
		at "$H" ip neigh flush dev hg0
		at "$G" ip addr add 10.83.87.1/32 dev gg0
		at "$G" arping -c 2 -U -I gg0 -s 10.83.87.1 10.83.87.1 > \
		    "$W/arping.out" 2>&1
		at "$G" ip addr del 10.83.87.1/32 dev gg0
		grep -q 'Sent 2 probes' "$W/arping.out" &&
		    echo "ARPSENT=yes" >> "$W/res"
		echo "PIN_GW='$(at "$H" ip neigh show 10.83.87.1 |
		    awk '{ print $5 }')'" >> "$W/res"
	else
		echo "ARPSENT=none" >> "$W/res"
	fi
	# A MAC no guest has: G's own address, a new MAC, cut off.
	at "$G" ip link set gg0 address 52:54:00:00:00:99
	said PIN_MAC 'reach "$G" 10.83.87.1'
	at "$G" ip link set gg0 address 52:54:00:0a:0b:0c
	said PIN_BACK 'reach "$G" 10.83.87.1'
	# Frames as a guest may write them (frame_send), H the witness:
	# its own IPv4 seen (the control); another ethertype, a 0.0.0.0
	# source, a VLAN tag, a probe whose sender MAC is not its source:
	# none.  A probe's own: seen.
	_g=$(hexs 52:54:00:0a:0b:0c) _h=$(hexs 52:54:00:0d:0e:0f)
	_bc=ffffffffffff
	ip4() {	# ip4 SRC DST MARK: an IPv4 UDP frame's network part
		_u=$(txt "$3")
		_hd="45000024000040004011""0000""$1$2"
		printf '%s%s%s' "$(printf '%s' "$_hd" | cut -c1-20)" \
		    "$(ipsum "$_hd")" "$(printf '%s' "$_hd" | cut -c25-)"
		printf '15b315b30010%04x%s' 0 "$_u"
	}
	echo "FR_OWN=$(seen SWMPINA "$G" gg0 \
	    "$_bc$_g""0800$(ip4 0a535705 ffffffff SWMPINA)")" >> "$W/res"
	echo "FR_TYPE=$(seen SWMPINB "$G" gg0 \
	    "$_bc$_g""88b5$(txt SWMPINB)")" >> "$W/res"
	echo "FR_ZERO=$(seen SWMPINC "$G" gg0 \
	    "$_bc$_g""0800$(ip4 00000000 ffffffff SWMPINC)")" >> "$W/res"
	echo "FR_VLAN=$(seen SWMPIND "$G" gg0 \
	    "$_bc$_g""81000005""0800$(ip4 0a535705 ffffffff SWMPIND)")" \
	    >> "$W/res"
	_arp="0001080006040001"
	echo "FR_PROBE=$(seen SWMPINE "$G" gg0 \
	    "$_bc$_g""0806$_arp$_g""00000000000000000000""0a535705$(txt SWMPINE)")" \
	    >> "$W/res"
	echo "FR_FPROBE=$(seen SWMPINF "$G" gg0 \
	    "$_bc$_g""0806$_arp$_h""00000000000000000000""0a535705$(txt SWMPINF)")" \
	    >> "$W/res"
	# Link-local destinations, H's MAC forged: not learned on G's port
	# (H's entry stays H's port's), for STP's group, slow protocols'
	# and LLDP's.
	at "$H" ping -c 1 -W 2 10.83.87.1 > /dev/null 2>&1
	for _d in 0180c2000000 0180c2000002 0180c200000e; do
		at "$G" "$B/frame_send" gg0 "$_d$_h""88cc$(txt SWMPING)" \
		    2> /dev/null
	done
	# Probes from MACs no guest has: none learned.
	for _x in 01 02 03 04 05 06 07 08; do
		_f=02aabbcc00$_x
		at "$G" "$B/frame_send" gg0 "$_bc$_f""0806$_arp$_f""00000000000000000000""0a535705" \
		    2> /dev/null
	done
	echo "FR_FLOOD=$(bridge fdb show br vmfull0 2> /dev/null |
	    grep -c '^02:aa:bb:cc:00:0')" >> "$W/res"
	echo "FR_FDB='$(bridge fdb show br vmfull0 2> /dev/null |
	    awk '$1 == "52:54:00:0d:0e:0f" { print $3 }' | tr '\n' ' ')'" \
	    >> "$W/res"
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
	DGW=$!
	PIDS="$PIDS $!"
	for _f in dns2 dns3 dnsgw; do
		waitline "$W/$_f.out" 10 "up on" || setup_no
	done
	# A link-local destination's frame up to the host as from G's port,
	# past vmfull0's rules: a query from a forged 10.83.87.77 to the
	# gateway's 53 -- the host's dns_serve there takes none.
	_q="12340100000100000000000005$(txt probe)04$(txt test)0000010001"
	_ud="15b3003500240000$_q"
	_hd="4500003800004000401100000a53574d0a535701"
	_hd="$(printf '%s' "$_hd" | cut -c1-20)$(ipsum "$_hd")$(printf '%s' \
	    "$_hd" | cut -c25-)"
	_b=$(grep -c ' type 1$' "$W/dnsgw.out")
	for _d in 0180c2000003 0180c200000e; do
		at "$G" "$B/frame_send" gg0 "$_d$(hexs 52:54:00:0a:0b:0c)0800$_hd$_ud" \
		    2> /dev/null
	done
	sleep 1
	echo "FR_HOST=$(($(grep -c ' type 1$' "$W/dnsgw.out") - _b))" >> "$W/res"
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
	# lan: the LAN host's query to the gateway, not the vmfull0 subnet's:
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

	# fwd: the guest a VM's YAML (the tmpfs on /var/lib, none of the
	# host's).  vm port's forward, tcp 8080 to the guest's 80, then the
	# watch's HUP, as vmnat's service would take it: laid, said.  The
	# LAN host reaches the host's 192.0.2.1:8080, the host its own, the
	# guest's listener answering.
	[ -f /var/lib/scrotwmos/vm/g.yaml ] || setup_no
	"$SWMTOOL" vm port g add tcp:8080:80 > "$W/port.out" 2>&1
	echo "PORT=$?" >> "$W/res"
	grep -qx '  - tcp:8080:80' /var/lib/scrotwmos/vm/g.yaml &&
	    echo "PORTYAML=yes" >> "$W/res"
	kill -HUP "$V"
	said FWD_SAID 'nth "vmnat: 1 forward$" 1'
	at "$G" "$B/bulk_serve" 0.0.0.0 80 5 120 > "$W/bulk.out" 2>&1 &
	PIDS="$PIDS $!"
	echo "FWDLAN='$(fwd_probe "$O")'" >> "$W/res"
	echo "FWDSELF='$(fwd_probe "")'" >> "$W/res"
	# spoof: the LAN host's connect from 10.83.87.9, the subnet's, its
	# route to the host by that source: no segment reaches the guest.
	at "$O" ip addr add 10.83.87.9/32 dev oo0 &&
	    at "$O" ip route add 192.0.2.1/32 dev oo0 src 10.83.87.9 &&
	    echo "SPOOFFWDSET=yes" >> "$W/res"
	# the earlier probes' last segments in first: G's count still.
	_s=$(segs "$G") _t=-1
	while [ "$_s" != "$_t" ]; do
		_t=$_s
		sleep 0.5
		_s=$(segs "$G")
	done
	at "$O" "$B/netprobe" n tcp 192.0.2.1 8080 > /dev/null 2>&1
	echo "SPOOFSEGS=$(($(segs "$G") - _s))" >> "$W/res"
	at "$O" ip route del 192.0.2.1/32
	at "$O" ip addr del 10.83.87.9/32 dev oo0
	# hairpin: the guest's connect to the host's 8080: no forward from
	# vmfull0, so the host's own 8080, none: refused, none in its log.
	_b=$(wc -l < "$W/bulk.out")
	echo "HAIRPIN='$(at "$G" "$B/netprobe" n tcp 192.0.2.1 8080 2>&1)'" \
	    >> "$W/res"
	echo "HAIRPINLOG=$(($(wc -l < "$W/bulk.out") - _b))" >> "$W/res"
	# udp: the box's own port (udp 53) refused, whatever listens; a
	# port the host listens on (a dns_serve of the gateway's on 5353)
	# refused; that dns_serve gone, the LAN host's query to the host's
	# 5353 unanswered, its flow the host's; udp 5353 to the guest's
	# dns_serve on 53, the HUP: that flow flushed, said, and the next
	# query answered by the guest; then removed.
	"$SWMTOOL" vm port g add udp:53:53 > "$W/port53.out" 2>&1
	echo "PORT53=$?" >> "$W/res"
	grep -q "the box's own port" "$W/port53.out" &&
	    echo "PORT53_SAID=yes" >> "$W/res"
	"$B/dns_serve" 10.83.87.1 198.51.100.1 60 5353 > "$W/dnsgw5.out" \
	    2>&1 &
	DGW5=$!
	PIDS="$PIDS $!"
	waitline "$W/dnsgw5.out" 10 "up on" || setup_no
	"$SWMTOOL" vm port g add udp:5353:53 > "$W/port5353.out" 2>&1
	echo "PORTLISTEN=$?" >> "$W/res"
	grep -q "the host listens" "$W/port5353.out" &&
	    echo "PORTLISTEN_SAID=yes" >> "$W/res"
	kill "$DGW5" "$DGW"
	wait "$DGW5" "$DGW" 2> /dev/null
	at "$G" "$B/dns_serve" 10.83.87.5 198.51.100.5 120 > "$W/dnsg.out" \
	    2>&1 &
	PIDS="$PIDS $!"
	waitline "$W/dnsg.out" 10 "up on" || setup_no
	echo "nameserver 192.0.2.1" > "$W/host.resolv"
	hostq() {
		at "$O" unshare --mount sh -c 'mount --bind "$1" \
		    /etc/resolv.conf && exec "$2" q dns probe.test 5353' sh \
		    "$W/host.resolv" "$B/netprobe" > "$W/udp.out" 2>&1
	}
	hostq
	"$SWMTOOL" vm port g add udp:5353:53 > "$W/portudp.out" 2>&1
	echo "PORTUDP=$?" >> "$W/res"
	_l=$(wc -l < "$W/vmnat.out")
	kill -HUP "$V"
	said UDP_SAID 'nth "vmnat: 2 forwards$" 1'
	said FWD_ADD_CT "waitfor '$W/vmnat.out' 10 'NR > $_l &&
	    /flows? of the forwards flushed/ { f = 1; exit } END { exit !f }'"
	hostq
	grep -q 'DNS-OK' "$W/udp.out" && echo "UDPFWD=yes" >> "$W/res"
	echo "UDPQ=$(grep -c ' type 1$' "$W/dnsg.out")" >> "$W/res"
	"$SWMTOOL" vm port g rm udp:5353:53 > /dev/null 2>&1
	kill -HUP "$V"
	said UDP_RM_SAID 'nth "vmnat: 1 forward$" 2'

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
	at "$G" ip addr add 10.83.87.9/32 dev gg0
	said PIN_HEALED 'reach "$G" 10.83.87.1 -I 10.83.87.9'
	at "$G" ip addr del 10.83.87.9/32 dev gg0
	ask DNS_HEALED "$G"
	queries DNS_HEALED
	echo "LAID1=$(grep -c 'laid again' "$W/vmnat.out")" >> "$W/res"
	# fwd healed: the forward back with the rest.  A session's client
	# on its port, the session's rules gone with the table (nat_ensure
	# -d) and not laid again, so the forward's own match alone holds it:
	# its connect to its gateway's 8080 refused, none in the guest's log.
	echo "FWD_HEALED='$(fwd_probe "$O")'" >> "$W/res"
	_b=$(wc -l < "$W/bulk.out")
	echo "FWDCLIENT='$(at "$C" "$B/netprobe" n tcp 100.64.0.5 8080 \
	    2>&1)'" >> "$W/res"
	echo "FWDCLIENTLOG=$(($(wc -l < "$W/bulk.out") - _b))" >> "$W/res"
	# rm'd and the HUP: gone, the LAN host's flows through it flushed
	# and said, its connect to 8080 refused.
	"$SWMTOOL" vm port g rm tcp:8080:80 > "$W/portrm.out" 2>&1
	echo "PORTRM=$?" >> "$W/res"
	_l=$(wc -l < "$W/vmnat.out")
	kill -HUP "$V"
	said FWD_RM_SAID 'nth "vmnat: 0 forwards$" 2'
	said FWD_RM_CT "waitfor '$W/vmnat.out' 10 'NR > $_l &&
	    /flows? of the forwards flushed/ { f = 1; exit } END { exit !f }'"
	echo "FWD_RM='$(at "$O" "$B/netprobe" n tcp 192.0.2.1 8080 2>&1)'" \
	    >> "$W/res"
	# ct: the same through a container's YAML, its forward ct port's,
	# list -v saying it; the VM's YAML gone, so the address is one's.
	rm -f /var/lib/scrotwmos/vm/g.yaml
	mkdir -p /var/lib/scrotwmos/ct &&
	    printf 'net: vmfull0\nmac: %s\nvmfull0: 10.83.87.5\n' \
	    52:54:00:0a:0b:0c > /var/lib/scrotwmos/ct/c.yaml
	# G's port its container's own name (CT_VETH_HOST).
	ip link set swmq0a0b0c0 down &&
	    ip link set swmq0a0b0c0 name swmc0a0b0c0 &&
	    ip link set swmc0a0b0c0 up || setup_no
	"$SWMTOOL" ct port c add tcp:8080:80 > "$W/ctport.out" 2>&1
	echo "CTPORT=$?" >> "$W/res"
	kill -HUP "$V"
	said CT_SAID 'nth "vmnat: 1 forward$" 3'
	echo "CTFWD='$(fwd_probe "$O")'" >> "$W/res"
	# The container's port sending another guest's (H's) MAC and
	# address, H off: cut off.
	ip link set swmq0d0e0f0 down
	at "$G" ip link set gg0 address 52:54:00:0d:0e:0f
	at "$G" ip addr add 10.83.87.6/32 dev gg0
	ip neigh flush dev vmfull0 2> /dev/null
	said PIN_CTOTHER 'reach "$G" 10.83.87.1 -I 10.83.87.6'
	at "$G" ip addr del 10.83.87.6/32 dev gg0
	at "$G" ip link set gg0 address 52:54:00:0a:0b:0c
	ip link set swmq0d0e0f0 up
	# The container's MAC and address from another port (H's): cut off.
	ip link set swmc0a0b0c0 down
	at "$H" ip addr del 10.83.87.6/24 dev hg0
	at "$H" ip link set hg0 address 52:54:00:0a:0b:0c
	at "$H" ip addr add 10.83.87.5/24 dev hg0
	ip neigh flush dev vmfull0 2> /dev/null
	said PIN_CTPORT 'reach "$H" 10.83.87.1'
	at "$H" ip addr del 10.83.87.5/24 dev hg0
	at "$H" ip link set hg0 address 52:54:00:0d:0e:0f
	at "$H" ip addr add 10.83.87.6/24 dev hg0
	ip link set swmc0a0b0c0 up
	"$SWMTOOL" ct list -v | awk 'NR == 1 { for (i = 1; i <= NF; i++) h[$i] = i }
	    $1 == "c" { print $h["forward"] }' > "$W/ctlist.out"
	echo "CTLIST='$(cat "$W/ctlist.out")'" >> "$W/res"
	# closed: a VM's YAML not YAML, its HUP: skipped and said, the
	# container's forward laid still; then the container's YAML gone and
	# the HUP: its forward gone, none kept.
	printf 'x: [\n' > /var/lib/scrotwmos/vm/b.yaml
	kill -HUP "$V"
	said BROKEN_SAID 'nth "vmnat: 1 forward$" 4 &&
	    grep -q "b.yaml: skipped" "$W/vmnat.out"'
	echo "BROKENFWD='$(fwd_probe "$O")'" >> "$W/res"
	rm -f /var/lib/scrotwmos/ct/c.yaml
	kill -HUP "$V"
	said GONE_SAID 'nth "vmnat: 0 forwards$" 3'
	echo "GONEFWD='$(at "$O" "$B/netprobe" n tcp 192.0.2.1 8080 2>&1)'" \
	    >> "$W/res"

	# swmu: a user's containers' ports (vmnat's records, CT_VETH_USER's
	# swmu*) on lan0, a bridge here, L its witness on a port of its own
	# (lh0, no pin of its).  k1 at its static 192.168.77.50, k2 dhcp,
	# its lease .60, k3's port with no record; tu's grants root's.
	_cu=/var/lib/scrotwmos/ct-users _cn=/var/lib/scrotwmos/ct-users-net
	mkdir -p "$_cu/tu/roots/k1" "$_cu/tu/roots/k2" "$_cn/tu" \
	    /run/ct-users-net/tu || setup_no
	chmod 700 "$_cn" "$_cn/tu"
	grant() {	# grant WORDS: tu's record, root's, its lan0 grants
		printf 'uid: 64300\nlan0:\n' > "$_cu/tu.yaml"
		for _l in "$@"; do
			printf '  - "%s"\n' "$_l" >> "$_cu/tu.yaml"
		done
		chmod 644 "$_cu/tu.yaml"
	}
	grant "192.168.77.50/24 via 192.168.77.1" dhcp
	printf 'net:\n  - lan0\nmac:\n  - 52:54:00:44:55:66\nlan0: %s\n' \
	    "192.168.77.50/24 via 192.168.77.1" > "$_cn/tu/k1.yaml"
	printf 'net:\n  - lan0\nmac:\n  - 52:54:00:44:55:77\nlan0: dhcp\n' \
	    > "$_cn/tu/k2.yaml"
	ip link add lan0 type bridge && ip link set lan0 up || setup_no
	peer lh0 ll0 || setup_no
	L=$P PIDS="$PIDS $P"
	peer swmu4455660 u1 || setup_no
	U1=$P PIDS="$PIDS $P"
	peer swmu4455770 u2 || setup_no
	U2=$P PIDS="$PIDS $P"
	peer swmu4455880 u3 || setup_no
	U3=$P PIDS="$PIDS $P"
	for _p in lh0 swmu4455660 swmu4455770 swmu4455880; do
		ip link set "$_p" master lan0 || setup_no
	done
	at "$U1" ip link set u1 address 52:54:00:44:55:66 &&
	    at "$U2" ip link set u2 address 52:54:00:44:55:77 &&
	    at "$U3" ip link set u3 address 52:54:00:44:55:88 || setup_no
	# hup: vmnat's lay again, its "laid" line, the pins in force, the
	# next one.
	hup() {
		_c=$(grep -c '^vmnat: laid$' "$W/vmnat.out")
		kill -HUP "$V"
		nth '^vmnat: laid$' $((_c + 1))
	}
	_pb=$(grep 'guests\{0,1\} pinned' "$W/vmnat.out" | tail -1 |
	    awk '{ print $2 }')
	echo "SW_BASE=$_pb" >> "$W/res"
	hup || setup_no
	echo "SW_PINNED='$(grep 'guests\{0,1\} pinned' "$W/vmnat.out" |
	    tail -1)'" >> "$W/res"
	# seenl MARK SENDER LINK HEX: the frames L takes holding MARK while
	# SENDER's namespace sends HEX on LINK, three times; L's socket
	# polled for before the first.
	seenl() {
		# nsenter itself, not at's subshell: $! the receiver's pid.
		nsenter -t "$L" -n "$B/frame_send" -r ll0 "$1" 3 \
		    > "$W/seenl.out" 2>&1 &
		_r=$!
		_i=0
		while ! ls -l "/proc/$_r/fd" 2> /dev/null | grep -q socket &&
		    [ $_i -lt 50 ]; do
			_i=$((_i + 1))
			sleep 0.1
		done
		for _i in 1 2 3; do
			at "$2" "$B/frame_send" "$3" "$4" 2> /dev/null
		done
		wait "$_r"
		cat "$W/seenl.out"
	}
	# ip4h SRC DST SPORT DPORT HEX: IPv4 UDP's network part, its
	# payload HEX, its lengths its own (a short one is no packet the
	# rules parse); ip4p's payload the text MARK.
	ip4h() {
		_n=$(($(printf '%s' "$5" | wc -c) / 2))
		_hd=$(printf '4500%04x000040004011''0000''%s%s' \
		    $((28 + _n)) "$1" "$2")
		printf '%s%s%s' "$(printf '%s' "$_hd" | cut -c1-20)" \
		    "$(ipsum "$_hd")" "$(printf '%s' "$_hd" | cut -c25-)"
		printf '%s%s%04x%04x%s' "$3" "$4" $((8 + _n)) 0 "$5"
	}
	ip4p() {
		ip4h "$1" "$2" "$3" "$4" "$(txt "$5")"
	}
	# ack SRC DST YIADDR: a DHCPACK frame, SRC's MAC to DST's, giving
	# YIADDR/24 via .1 for an hour.
	ack() {
		_bo="02010600123456780000000000000000""$3"
		_bo="$_bo""c0a84d0100000000$2""00000000000000000000"
		_bo="$_bo$(printf '%0384d' 0)""63825363""350105"
		_bo="$_bo""0104ffffff00""0304c0a84d01""330400000e10""ff"
		printf '%s%s0800%s' "$2" "$1" \
		    "$(ip4h c0a84d01 ffffffff 0043 0044 "$_bo")"
	}
	# acked SENDER LINK FRAME: FRAME sent; the lay after it waited for
	# when vmnat says KEY (empty: a HUP's lay, nothing to say).
	acked() {
		_c=$(grep -c '^vmnat: laid$' "$W/vmnat.out")
		at "$1" "$B/frame_send" "$2" "$3" 2> /dev/null
		[ -n "$4" ] && waitfor "$W/vmnat.out" 10 "/$4/ { f = 1;
		    exit } END { exit !f }"
		[ -n "$4" ] || kill -HUP "$V"
		nth '^vmnat: laid$' $((_c + 1))
	}
	ip6() {		# ip6 SRC NH L4: IPv6 to ff02::fb, its payload L4
		printf '60000000%04x%s40%sff0200000000000000000000000000fb%s' \
		    $(($(printf '%s' "$3" | wc -c) / 2)) "$2" "$1" "$3"
	}
	_m1=$(hexs 52:54:00:44:55:66) _m2=$(hexs 52:54:00:44:55:77)
	_m3=$(hexs 52:54:00:44:55:88) _mx=$(hexs 52:54:00:44:55:99)
	_a50=c0a84d32 _a51=c0a84d33 _a60=c0a84d3c _bc=ffffffffffff
	# The LAN server's MAC, L's frames' own (this sysfs shows no ll0).
	_a61=c0a84d3d _a62=c0a84d3e _ml=020000000077
	# lan0: dhcp's leases, the host's to learn: one forged by another
	# user port (U3's) and one in k2's own namespace (U2 its own
	# server): neither pinned, nothing said.  Then the LAN's server's
	# (L, no user's port): k2's .60.
	acked "$U3" u3 "$(ack "$_m3" "$_m2" "$_a61")" ""
	acked "$U2" u2 "$(ack "$_m2" "$_m2" "$_a62")" ""
	echo "SW_F61=$(seenl SWMUR "$U2" u2 \
	    "$_bc$_m2""0800$(ip4p $_a61 ffffffff 15b3 15b3 SWMUR)")" \
	    >> "$W/res"
	echo "SW_F62=$(seenl SWMUS "$U2" u2 \
	    "$_bc$_m2""0800$(ip4p $_a62 ffffffff 15b3 15b3 SWMUS)")" \
	    >> "$W/res"
	echo "SW_FSAID=$(grep -c "tu's k2: leased" "$W/vmnat.out")" \
	    >> "$W/res"
	acked "$L" ll0 "$(ack "$_ml" "$_m2" "$_a60")" "tu's k2: leased"
	_ll1=fe80000000000000505400fffe445566 _mc=3333000000fb
	{
	echo "SW_OWN=$(seenl SWMUA "$U1" u1 \
	    "$_bc$_m1""0800$(ip4p $_a50 ffffffff 15b3 15b3 SWMUA)")"
	echo "SW_ADDR=$(seenl SWMUB "$U1" u1 \
	    "$_bc$_m1""0800$(ip4p $_a51 ffffffff 15b3 15b3 SWMUB)")"
	echo "SW_MAC=$(seenl SWMUC "$U1" u1 \
	    "$_bc$_mx""0800$(ip4p $_a50 ffffffff 15b3 15b3 SWMUC)")"
	echo "SW_NOPIN=$(seenl SWMUD "$U3" u3 \
	    "$_bc$_m3""0800$(ip4p $_a50 ffffffff 15b3 15b3 SWMUD)")"
	echo "SW_VLAN=$(seenl SWMUE "$U1" u1 \
	    "$_bc$_m1""81000005""0800$(ip4p $_a50 ffffffff 15b3 15b3 SWMUE)")"
	echo "SW_DHCP=$(seenl SWMUF "$U2" u2 \
	    "$_bc$_m2""0800$(ip4p 00000000 ffffffff 0044 0043 SWMUF)")"
	echo "SW_ZERO=$(seenl SWMUG "$U2" u2 \
	    "$_bc$_m2""0800$(ip4p 00000000 ffffffff 15b3 0043 SWMUG)")"
	echo "SW_NOPIND=$(seenl SWMUT "$U3" u3 \
	    "$_bc$_m3""0800$(ip4p 00000000 ffffffff 0044 0043 SWMUT)")"
	echo "SW_MACD=$(seenl SWMUU "$U2" u2 \
	    "$_bc$_mx""0800$(ip4p 00000000 ffffffff 0044 0043 SWMUU)")"
	echo "SW_SRV=$(seenl SWMUH "$U1" u1 \
	    "$_bc$_m1""0800$(ip4p $_a50 ffffffff 0043 0044 SWMUH)")"
	echo "SW_LEASE=$(seenl SWMUI "$U2" u2 \
	    "$_bc$_m2""0800$(ip4p $_a60 ffffffff 15b3 15b3 SWMUI)")"
	echo "SW_ARP=$(seenl SWMUJ "$U1" u1 \
	    "$_bc$_m1""0806$_arp$_m1$_a50""000000000000c0a84d01$(txt SWMUJ)")"
	echo "SW_FARP=$(seenl SWMUK "$U1" u1 \
	    "$_bc$_m1""0806$_arp$_m1$_a60""000000000000c0a84d01$(txt SWMUK)")"
	echo "SW_V6=$(seenl SWMUL "$U1" u1 "$_mc$_m1""86dd$(ip6 $_ll1 11 \
	    "15b315b30010""0000$(txt SWMUL)")")"
	echo "SW_V6SRC=$(seenl SWMUM "$U1" u1 "$_mc$_m1""86dd$(ip6 \
	    fe800000000000000000000000000001 11 \
	    "15b315b30010""0000$(txt SWMUM)")")"
	echo "SW_RA=$(seenl SWMUN "$U1" u1 "$_mc$_m1""86dd$(ip6 $_ll1 3a \
	    "86000000""40000000""00000000""00000000$(txt SWMUN)")")"
	echo "SW_D6=$(seenl SWMUO "$U1" u1 "$_mc$_m1""86dd$(ip6 $_ll1 11 \
	    "022302220010""0000$(txt SWMUO)")")"
	} >> "$W/res"
	{
		ip -s -o link show swmu4455660
		ip -s -o link show lh0
		at "$L" ip -s -o link show ll0
		bridge link show
		tail -30 "$W/vmnat.out"
		ls -la /var/lib/scrotwmos/ct-users-net/tu \
		    /var/lib/scrotwmos/ct-users
		cat /var/lib/scrotwmos/ct-users/tu.yaml
		command -v nft > /dev/null && nft list table bridge \
		    swm-nat 2>&1 | head -120
	} > "$W/swdiag" 2>&1
	# A hostile lease, the LAN server's of k1's static address: refused,
	# said; k2's frames from it none.
	acked "$L" ll0 "$(ack "$_ml" "$_m2" "$_a50")" ""
	_r="tu's k2: a lease refused: a lease of a static address"
	echo "SW_HREF=$(grep -c "$_r" "$W/vmnat.out")" >> "$W/res"
	echo "SW_HLEASE=$(seenl SWMUP "$U2" u2 \
	    "$_bc$_m2""0800$(ip4p $_a50 ffffffff 15b3 15b3 SWMUP)")" \
	    >> "$W/res"
	# Its static no more granted: k1's port sends nothing.
	grant dhcp
	hup || setup_no
	echo "SW_REVOKED=$(seenl SWMUQ "$U1" u1 \
	    "$_bc$_m1""0800$(ip4p $_a50 ffffffff 15b3 15b3 SWMUQ)")" \
	    >> "$W/res"
	echo "SW_PINNED2='$(grep 'guests\{0,1\} pinned' "$W/vmnat.out" |
	    tail -1)'" >> "$W/res"

	# vtap: a VM's NIC on lan0, v's YAML (52:54:00:44:55:aa), its port
	# swmq4455aa0 as swmtool vm run names its tap, V1 behind it: pinned
	# by its MAC alone, its own frames through; another MAC's, a DHCP
	# server's offer (UDP 67 to 68), a router's advertisement and a
	# DHCPv6 server's none -- the host's dhcpcd on lan0 takes none.
	printf '%s\n' "netdev: bridge,id=n0,br=lan0" \
	    "device: virtio-net-pci,netdev=n0,mac=52:54:00:44:55:aa" \
	    > /var/lib/scrotwmos/vm/v.yaml
	peer swmq4455aa0 v1 || setup_no
	V1=$P PIDS="$PIDS $P"
	ip link set swmq4455aa0 master lan0 &&
	    at "$V1" ip link set v1 address 52:54:00:44:55:aa || setup_no
	hup || setup_no
	_mv=$(hexs 52:54:00:44:55:aa) _llv=fe80000000000000505400fffe4455aa
	_a70=c0a84d46
	{
	echo "VT_OWN=$(seenl SWMVA "$V1" v1 \
	    "$_bc$_mv""0800$(ip4p $_a70 ffffffff 15b3 15b3 SWMVA)")"
	echo "VT_V6=$(seenl SWMVB "$V1" v1 "$_mc$_mv""86dd$(ip6 $_llv 11 \
	    "15b315b30010""0000$(txt SWMVB)")")"
	echo "VT_MAC=$(seenl SWMVC "$V1" v1 \
	    "$_bc$_mx""0800$(ip4p $_a70 ffffffff 15b3 15b3 SWMVC)")"
	echo "VT_OFFER=$(seenl SWMVD "$V1" v1 \
	    "$_bc$_mv""0800$(ip4p $_a70 ffffffff 0043 0044 SWMVD)")"
	echo "VT_RA=$(seenl SWMVE "$V1" v1 "$_mc$_mv""86dd$(ip6 $_llv 3a \
	    "86000000""40000000""00000000""00000000$(txt SWMVE)")")"
	echo "VT_D6=$(seenl SWMVF "$V1" v1 "$_mc$_mv""86dd$(ip6 $_llv 11 \
	    "022302220010""0000$(txt SWMVF)")")"
	} >> "$W/res"

	# tapmac: a VM's tap's MAC set to H's, as its fd's holder may
	# (SIOCSIFHWADDR on a tap's fd); its port swmq0e0e0e0, a veth here,
	# X behind it.  The watch stopped: the host's pings of H's .6 go
	# out that port by the bridge's table, and the pins' way out drops
	# them: X takes none.  The watch on: the port deleted, said; H
	# answers again.  X's count is of the pings alone, their payload
	# SWMTM: a broadcast of another guest's in the meantime is none.
	peer swmq0e0e0e0 xg0 || setup_no
	X=$P PIDS="$PIDS $P"
	ip link set swmq0e0e0e0 master vmfull0 || setup_no
	said TM_H0 'ping -c 1 -W 2 10.83.87.6 > /dev/null 2>&1'
	kill -STOP "$V"
	ip neigh replace 10.83.87.6 lladdr 52:54:00:0d:0e:0f dev vmfull0 \
	    nud permanent
	ip link set swmq0e0e0e0 address 52:54:00:0d:0e:0f
	at "$X" "$B/frame_send" -r xg0 SWMTM 3 > "$W/tm.out" 2>&1 &
	_r=$!
	sleep 0.5
	ping -c 3 -i 0.2 -W 1 -p 53574d544d 10.83.87.6 > /dev/null 2>&1
	wait "$_r"
	echo "TM_TAKEN=$(cat "$W/tm.out")" >> "$W/res"
	kill -CONT "$V"
	said TM_SAID 'waitline "$W/vmnat.out" 10 \
	    "swmq0e0e0e0: its MAC set since it was made: deleted"'
	[ -e /sys/class/net/swmq0e0e0e0 ] || echo "TM_GONE=yes" >> "$W/res"
	ip neigh del 10.83.87.6 dev vmfull0 2> /dev/null
	said TM_BACK 'ping -c 1 -W 2 10.83.87.6 > /dev/null 2>&1'

	# guest: G a VM's again, its port's name and YAML (its pin), and K
	# a VM's YAML on vmguest0 (52:54:00:0a:0b:0d at 10.83.86.5, a
	# forward tcp:8090:80), laid on the HUP; a carrier's 100.72.5.0/24
	# a subnet of the host's (oc0 here, .2 in Q), heard: the rules laid
	# again, said.  K reaches neither O's 192.0.2.2 (the host's
	# 192.0.2.0/24) nor Q's .2; G on vmfull0 reaches Q.  K's query to
	# its gateway sent on to the resolver, O's, on the LAN: answered.  A
	# connect to the host's 8090 from O, on the LAN, and from G, on
	# vmfull0: K's listener answers, its replies through.
	ip link set swmc0a0b0c0 down &&
	    ip link set swmc0a0b0c0 name swmq0a0b0c0 &&
	    ip link set swmq0a0b0c0 up || setup_no
	vm_yaml g 0a:0b:0c 5
	printf '%s\n' "netdev: bridge,id=n1,br=vmguest0" \
	    "device: virtio-net-pci,netdev=n1,mac=52:54:00:0a:0b:0d" \
	    "vmguest0: 10.83.86.5" "forward: tcp:8090:80" \
	    > /var/lib/scrotwmos/vm/k.yaml
	hup || setup_no
	peer swmq0a0b0d0 kg0 || setup_no
	K=$P PIDS="$PIDS $P"
	ip link set swmq0a0b0d0 master vmguest0 &&
	    at "$K" ip link set kg0 address 52:54:00:0a:0b:0d &&
	    at "$K" ip link set lo up &&
	    at "$K" ip addr add 10.83.86.5/24 dev kg0 &&
	    at "$K" ip route add default via 10.83.86.1 || setup_no
	_c=$(grep -c "subnets changed: rules laid" "$W/vmnat.out")
	peer oc0 qq0 || setup_no
	Q=$P PIDS="$PIDS $P"
	ip addr add 100.72.5.1/24 dev oc0 &&
	    at "$Q" ip addr add 100.72.5.2/24 dev qq0 || setup_no
	said GU_HEARD 'nth "subnets changed: rules laid" $((_c + 1))'
	said GU_NOLAN '! reach "$K" 192.0.2.2'
	said GU_NOCG '! reach "$K" 100.72.5.2'
	said GU_CGFULL 'reach "$G" 100.72.5.2'
	echo "nameserver 10.83.86.1" > "$W/gw.resolv"
	ask GU_DNS "$K"
	at "$K" "$B/bulk_serve" 0.0.0.0 80 5 120 > "$W/kbulk.out" 2>&1 &
	PIDS="$PIDS $!"
	echo "GU_FWDLAN='$(fwd_probe "$O" 8090)'" >> "$W/res"
	echo "GU_FWDFULL='$(fwd_probe "$G" 8090)'" >> "$W/res"
	# K's forward gone with its YAML: fwdn's 64 are the box's most.
	rm -f /var/lib/scrotwmos/vm/k.yaml

	# fwdn: H's YAML with N forwards, tcp 20001 on to its 80, N 8, 11
	# and VM_FWD_MAX's 64: laid on the HUP, said; then the table gone
	# (nat_ensure -d) and the heal's lay, every rule in one transaction
	# before, past its buffer: the run still up, the last forward
	# reached.
	at "$H" "$B/bulk_serve" 0.0.0.0 80 5 120 > "$W/hbulk.out" 2>&1 &
	PIDS="$PIDS $!"
	at "$H" ip route replace default via 10.83.87.1
	for _n in 8 11 64; do
		{
			printf '%s\n' "netdev: bridge,id=n1,br=vmfull0" \
			    "device: virtio-net-pci,netdev=n1,mac=52:54:00:0d:0e:0f" \
			    "vmfull0: 10.83.87.6" "forward:"
			_i=1
			while [ $_i -le $_n ]; do
				printf '  - tcp:%d:80\n' $((20000 + _i))
				_i=$((_i + 1))
			done
		} > /var/lib/scrotwmos/vm/h.yaml
		hup || setup_no
		grep -qx "vmnat: $_n forwards" "$W/vmnat.out" &&
		    echo "FN_SAID_$_n=yes" >> "$W/res"
		echo "FN_LAID_$_n='$(fwd_probe "$O" $((20000 + _n)))'" \
		    >> "$W/res"
		kill -STOP "$V"
		"$B/nat_ensure" -d > /dev/null 2>&1
		kill -CONT "$V"
		echo "FN_HEAL_$_n='$(fwd_probe "$O" $((20000 + _n)))'" \
		    >> "$W/res"
		kill -0 "$V" 2> /dev/null && echo "FN_UP_$_n=yes" >> "$W/res"
	done

	# old: a bridge of vmnat's mark (02:00 and an address of
	# 10.83.84.0/22) no vm_brs names, vmnat0 as an update leaves it up
	# till the reboot, and a bridge of another MAC: at a new vmnat's
	# start the first deleted, said, the second left.
	ip link add vmnat0 address 02:00:0a:53:57:01 type bridge &&
	    ip link set vmnat0 up &&
	    ip link add br9 address 02:00:c0:00:02:09 type bridge || setup_no
	unshare --pid --kill-child "$SWMTOOL" vmnat > "$W/old.out" 2>&1 &
	_v=$!
	waitline "$W/old.out" 10 "host alone"
	grep -qx "vmnat0: vmnat's, none of its bridges now: deleted, its guests off it" \
	    "$W/old.out" && [ ! -e /sys/class/net/vmnat0 ] &&
	    [ -e /sys/class/net/br9 ] && echo "OLD_GONE=yes" >> "$W/res"
	vmnat_kill "$_v"

	# fail: the watch gone, vmfull0 up; the table gone, bridge-in another
	# hook's (nat_ensure -b): a new vmnat's lay fails, said, and
	# vmfull0 taken down.
	vmnat_kill "$U"
	"$B/nat_ensure" -d && "$B/nat_ensure" -b bridge-in || setup_no
	echo "FL_FLAGS0=$(cat /sys/class/net/vmfull0/flags)" >> "$W/res"
	unshare --pid --kill-child "$SWMTOOL" vmnat > "$W/fail.out" 2>&1 &
	_f=$!
	said FL_SAID 'waitline "$W/fail.out" 10 "down till the rules are laid"'
	echo "FL_FLAGS=$(cat /sys/class/net/vmfull0/flags)" >> "$W/res"
	vmnat_kill "$_f"
	gone
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=73

[ "$(id -u)" = 0 ] || skip "not root"
[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
[ -x "$B/nat_ensure" ] || skip "no nat_ensure (make -C regress)"
for _h in dns_serve netprobe frame_send; do
	[ -x "$B/$_h" ] || skip "no $_h (make -C regress)"
done
for _c in ip unshare nsenter ping pgrep bridge od; do
	command -v "$_c" > /dev/null 2>&1 || skip "no $_c"
done
W=$(mktemp -d "${TMPDIR:-/tmp}/byolvmnat.XXXXXX") || exit 1
trap 'rm -rf "${W:?}"' EXIT

timeout "$RUN_S" unshare --net --mount --fork sh "$0" "$B" inner "$W"
[ -r "$W/res" ] || skip "the namespaces did not run"
. "$W/res"
[ "${ETC:-}" = no ] && skip "no overlay on /etc"
[ "${VARLIB:-}" = no ] && skip "no tmpfs on /var/lib or /var/service"

_f=${FLAGS:-0x0}
if [ "${RUN:-}" = 0 ] && [ "${BRIDGE:-}" = yes ] &&
    [ "${MAC:-}" = 02:00:0a:53:57:01 ] && [ "${_f%[13579bdf]}" != "$_f" ]; then
	pass "made: vmfull0 a bridge, its MAC 02:00 and the gateway's, up"
else
	cat "$W/vmnat.out"
	fail "made: run ${RUN:-?}, bridge ${BRIDGE:-no}, MAC ${MAC:-none}, flags $_f"
fi
[ "${V6OFF:-}" = 1 ] && [ "${FWD:-}" = 1 ] &&
    pass "made: IPv6 off on vmfull0, IPv4 forwarding on" ||
    fail "made: disable_ipv6 ${V6OFF:-?}, ip_forward ${FWD:-?}"
grep -qx 'vmfull0: 10.83.87.1/24, internet and LAN' "$W/vmnat.out" &&
    grep -qx 'vmguest0: 10.83.86.1/24, internet, no LAN' "$W/vmnat.out" &&
    grep -qx 'vmisolated0: 10.83.85.1/24, host alone' "$W/vmnat.out" &&
    pass "made: a status line each bridge" ||
    fail "made: said" "$(cat "$W/vmnat.out")"
_o="vmguest0 02:00:0a:53:56:01 10.83.86.1/24 "
_o="${_o}vmisolated0 02:00:0a:53:55:01 10.83.85.1/24 "
[ "${OTHERS:-}" = "$_o" ] &&
    pass "made: vmguest0 and vmisolated0, each its MAC and gateway" ||
    fail "made: the other bridges '${OTHERS:-}'"
[ "${AGAIN:-}" = 0 ] && [ "${ADDRS:-}" = "10.83.87.1/24 " ] &&
    pass "again: a second laid, 10.83.87.1/24 its one address" ||
    fail "again: exit ${AGAIN:-?}, addresses '${ADDRS:-}'" \
    "$(cat "$W/again.out")"
# A setup step failed: a fail, vmnat's log and state said, not a skip.
if grep -q '^SETUP=no' "$W/res"; then
	sed 's/^/    /' "$W/vmnat.out"
	fail "setup: a step failed, vmnat ${SETUP_VMNAT:-?}"
	tally_done
fi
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
[ "${V6SET:-}" = yes ] && [ "${V6GW:-}" != yes ] && [ "${V6:-}" != yes ] &&
    pass "ipv6: none from a guest's port, the gateway's either (the pins)" ||
    fail "ipv6: set ${V6SET:-no}, gateway ${V6GW:-no}, through ${V6:-no}"
[ "${PIN_SAID:-}" = yes ] && [ "${PIN_H:-}" = yes ] &&
    pass "pin: two guests pinned at the start, said; H's own reaches the gateway" ||
    fail "pin: said ${PIN_SAID:-no}, H ${PIN_H:-no}" "$(cat "$W/vmnat.out")"
[ "${PIN_IP:-}" != yes ] &&
    pass "pin: a guest's source not its own: dropped" ||
    fail "pin: from .9 through"
[ "${PIN_ARP:-}" != yes ] &&
    pass "pin: H off, G answering for H's .6: the host reaches no .6" ||
    fail "pin: G took H's .6"
if [ "${ARPSENT:-}" = none ]; then
	skip_note "no arping: G's ARP claim of the gateway's .1 not sent" 1
else
	[ "${ARPSENT:-}" = yes ] && [ "${PIN_GW:-}" != 52:54:00:0a:0b:0c ] &&
	    pass "pin: G's ARP claiming the gateway's .1, sent: not H's entry" ||
	    fail "pin: sent ${ARPSENT:-no}, H's neighbor .1 ${PIN_GW:-?}" \
	    "$(cat "$W/arping.out")"
fi
[ "${FR_OWN:-0}" -ge 1 ] && [ "${FR_TYPE:-}" = 0 ] && [ "${FR_ZERO:-}" = 0 ] &&
    [ "${FR_VLAN:-}" = 0 ] &&
    pass "pin: a guest's own IPv4 frame seen; another type, a 0.0.0.0 source, a VLAN tag: none" ||
    fail "pin: own ${FR_OWN:-?}, type ${FR_TYPE:-?}, 0.0.0.0 ${FR_ZERO:-?}, vlan ${FR_VLAN:-?}"
[ "${FR_PROBE:-0}" -ge 1 ] && [ "${FR_FPROBE:-}" = 0 ] &&
    pass "pin: a probe's own seen; one whose sender MAC is not its source: none" ||
    fail "pin: probe ${FR_PROBE:-?}, forged ${FR_FPROBE:-?}"
[ "${GEN0:-}" = 0 ] && [ "${GEN1:-}" = 1 ] &&
    pass "pin: a second vmnat's first lay fills the generation the rules do not name" ||
    fail "pin: generation ${GEN0:-?} before, ${GEN1:-?} after"
[ "${SW_PINNED:-}" = "vmnat: $((${SW_BASE:-0} + 2)) guests pinned" ] &&
    [ "${SW_OWN:-0}" -ge 1 ] && [ "${SW_ADDR:-}" = 0 ] &&
    [ "${SW_MAC:-}" = 0 ] && [ "${SW_NOPIN:-}" = 0 ] &&
    [ "${SW_VLAN:-}" = 0 ] &&
    pass "swmu: a user's port's own IPv4 seen; a spoofed address, a spoofed MAC, a port with no pin, a VLAN tag: none" ||
    { cat "$W/swdiag"; false; } ||
    fail "swmu: pinned '${SW_PINNED:-}', own ${SW_OWN:-?}, address ${SW_ADDR:-?}, MAC ${SW_MAC:-?}, no pin ${SW_NOPIN:-?}, vlan ${SW_VLAN:-?}"
[ "${SW_DHCP:-0}" -ge 1 ] && [ "${SW_ZERO:-}" = 0 ] &&
    [ "${SW_NOPIND:-}" = 0 ] && [ "${SW_MACD:-}" = 0 ] &&
    [ "${SW_SRV:-}" = 0 ] && [ "${SW_LEASE:-0}" -ge 1 ] &&
    pass "swmu: DHCP 68 to 67 from 0.0.0.0 seen, a lease's address seen; one from a port with no pin or a spoofed MAC, other 0.0.0.0, a server's 67: none" ||
    { grep 'lan0: ' "$W/vmnat.out"; false; } ||
    fail "swmu: dhcp ${SW_DHCP:-?}, no pin's ${SW_NOPIND:-?}, a spoofed MAC's ${SW_MACD:-?}, other 0.0.0.0 ${SW_ZERO:-?}, server ${SW_SRV:-?}, lease ${SW_LEASE:-?}"
[ "${SW_ARP:-0}" -ge 1 ] && [ "${SW_FARP:-}" = 0 ] &&
    pass "swmu: its own ARP seen; one claiming k2's address: none" ||
    fail "swmu: arp ${SW_ARP:-?}, forged ${SW_FARP:-?}"
[ "${SW_V6:-0}" -ge 1 ] && [ "${SW_V6SRC:-}" = 0 ] &&
    [ "${SW_RA:-}" = 0 ] && [ "${SW_D6:-}" = 0 ] &&
    pass "swmu: IPv6 from its MAC's link-local seen; another source, a router advertisement, a DHCPv6 server's: none" ||
    fail "swmu: v6 ${SW_V6:-?}, source ${SW_V6SRC:-?}, ra ${SW_RA:-?}, dhcpv6 ${SW_D6:-?}"
[ "${SW_F61:-}" = 0 ] && [ "${SW_F62:-}" = 0 ] && [ "${SW_FSAID:-}" = 0 ] &&
    pass "swmu: a lease forged by another user's port and in the container's own namespace: no pin, nothing said" ||
    fail "swmu: forged: port's ${SW_F61:-?}, own namespace's ${SW_F62:-?}, said ${SW_FSAID:-?}"
[ "${SW_HLEASE:-}" = 0 ] && [ "${SW_HREF:-}" = 1 ] &&
    [ "${SW_REVOKED:-}" = 0 ] &&
    [ "${SW_PINNED2:-}" = "vmnat: $((${SW_BASE:-0} + 1)) guests pinned" ] &&
    pass "swmu: a lease of a static's address not k2's; a revoked grant's port sends nothing" ||
    fail "swmu: hostile lease ${SW_HLEASE:-?} (said ${SW_HREF:-?}), revoked ${SW_REVOKED:-?}, pinned '${SW_PINNED2:-}'"
[ "${FR_FLOOD:-}" = 0 ] &&
    pass "pin: probes from MACs no guest has: none learned" ||
    fail "pin: ${FR_FLOOD:-?} made-up MACs learned"
[ -n "${FR_FDB:-}" ] && ! printf '%s' "$FR_FDB" | grep -q swmq0a0b0c0 &&
    pass "pin: link-local frames forging H's MAC: H's entry not G's port's" ||
    fail "pin: H's MAC learned on '${FR_FDB:-none}'"
[ "${FR_HOST:-}" = 0 ] &&
    pass "pin: a link-local frame's forged query to the gateway: the host takes none" ||
    fail "pin: the host took ${FR_HOST:-?} forged queries"
[ "${PIN_MAC:-}" != yes ] && [ "${PIN_BACK:-}" = yes ] &&
    pass "pin: a MAC no guest has cut off; its own again, through" ||
    fail "pin: new MAC ${PIN_MAC:-no}, back ${PIN_BACK:-no}"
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
[ "${PIN_HEALED:-}" != yes ] &&
    pass "healed: the pins laid again with the rest: a source not its own dropped" ||
    fail "healed: a source not its own through"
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
[ "${PORT:-}" = 0 ] && [ "${PORTYAML:-}" = yes ] &&
    [ "${FWD_SAID:-}" = yes ] &&
    pass "fwd: vm port adds tcp:8080:80 to the YAML; the HUP lays it, said" ||
    fail "fwd: port ${PORT:-?}, YAML ${PORTYAML:-no}, said ${FWD_SAID:-no}" \
    "$(cat "$W/port.out")"
[ "${FWD_ADD_CT:-}" = yes ] &&
    pass "fwd: the LAN host's unanswered flow to 5353 flushed at the add, said" ||
    fail "fwd: add: no flow flushed said" "$(cat "$W/vmnat.out")"
[ "${FWDLAN:-}" = "NETPROBE n TCP-OK" ] &&
    pass "fwd: the LAN host reaches the host's 8080, the guest's 80 answers" ||
    fail "fwd: LAN host ${FWDLAN:-?}"
[ "${FWDSELF:-}" = "NETPROBE n TCP-OK" ] &&
    pass "fwd: the host's own connect to its 8080, the guest's 80 answers" ||
    fail "fwd: the host's own ${FWDSELF:-?}"
[ "${SPOOFFWDSET:-}" = yes ] && [ "${SPOOFSEGS:-}" = 0 ] &&
    pass "fwd: a LAN source of the subnet's, spoofed: no segment in" ||
    fail "fwd: spoof: set ${SPOOFFWDSET:-no}, ${SPOOFSEGS:-?} segments in"
[ -n "${HAIRPIN:-}" ] && [ "${HAIRPIN:-}" != "NETPROBE n TCP-OK" ] &&
    [ "${HAIRPINLOG:-}" = 0 ] &&
    pass "fwd: hairpin: the guest's connect to the host's 8080 not its own" ||
    fail "fwd: hairpin ${HAIRPIN:-?}, ${HAIRPINLOG:-?} in its log"
[ "${PORTUDP:-}" = 0 ] && [ "${UDP_SAID:-}" = yes ] &&
    [ "${UDPFWD:-}" = yes ] && [ "${UDPQ:-}" = 1 ] &&
    [ "${UDP_RM_SAID:-}" = yes ] &&
    pass "fwd: udp 5353 to the guest's resolver, the LAN host's query answered" ||
    fail "fwd: udp: port ${PORTUDP:-?}, said ${UDP_SAID:-no}," \
    "answered ${UDPFWD:-no}, queries ${UDPQ:-?}, rm ${UDP_RM_SAID:-no}" \
    "$(cat "$W/udp.out" 2>/dev/null)"
[ "${PORT53:-}" = 2 ] && [ "${PORT53_SAID:-}" = yes ] &&
    [ "${PORTLISTEN:-}" = 1 ] && [ "${PORTLISTEN_SAID:-}" = yes ] &&
    pass "fwd: the box's own udp 53 refused, and a port the host listens on, said" ||
    fail "fwd: udp 53: ${PORT53:-?}, said ${PORT53_SAID:-no}; 5353:" \
    "${PORTLISTEN:-?}, said ${PORTLISTEN_SAID:-no}" \
    "$(cat "$W/port53.out" "$W/port5353.out")"
[ "${FWD_HEALED:-}" = "NETPROBE n TCP-OK" ] &&
    pass "fwd: the rules flushed and laid again, the forward with them" ||
    fail "fwd: healed ${FWD_HEALED:-?}"
[ -n "${FWDCLIENT:-}" ] && [ "${FWDCLIENT:-}" != "NETPROBE n TCP-OK" ] &&
    [ "${FWDCLIENTLOG:-}" = 0 ] &&
    pass "fwd: a session's client on its port, no session rules: no forward" ||
    fail "fwd: the session's client ${FWDCLIENT:-?}, ${FWDCLIENTLOG:-?} in" \
    "the guest's log"
[ "${PORTRM:-}" = 0 ] && [ "${FWD_RM_SAID:-}" = yes ] &&
    [ "${FWD_RM_CT:-}" = yes ] &&
    [ "${FWD_RM:-}" != "NETPROBE n TCP-OK" ] && [ -n "${FWD_RM:-}" ] &&
    pass "fwd: rm and the HUP: none laid, the LAN host's 8080 not reached" ||
    { grep -E 'forward|skipped|socket' "$W/vmnat.out"
    fail "fwd: rm ${PORTRM:-?}, said ${FWD_RM_SAID:-no}, flows" \
    "${FWD_RM_CT:-no}, ${FWD_RM:-?}"; }
[ "${CTPORT:-}" = 0 ] && [ "${CT_SAID:-}" = yes ] &&
    [ "${CTFWD:-}" = "NETPROBE n TCP-OK" ] &&
    [ "${CTLIST:-}" = tcp:8080:80 ] &&
    pass "fwd: a container's forward, ct port's: laid, reached, list -v" ||
    fail "fwd: ct port ${CTPORT:-?}, said ${CT_SAID:-no}, reach" \
    "${CTFWD:-?}, list ${CTLIST:-?}" "$(cat "$W/ctport.out")"
[ "${PIN_CTOTHER:-}" != yes ] &&
    pass "pin: a container's port sending another guest's MAC and address: cut off" ||
    fail "pin: the container's port took H's MAC"
[ "${PIN_CTPORT:-}" != yes ] &&
    pass "pin: a container's MAC and address from another port: cut off" ||
    fail "pin: the container's MAC took H's port"
[ "${BROKEN_SAID:-}" = yes ] && [ "${BROKENFWD:-}" = "NETPROBE n TCP-OK" ] &&
    pass "fwd: a YAML not read skipped and said, the rest laid" ||
    fail "fwd: broken: said ${BROKEN_SAID:-no}, ${BROKENFWD:-?}"
[ "${GONE_SAID:-}" = yes ] && [ -n "${GONEFWD:-}" ] &&
    [ "${GONEFWD:-}" != "NETPROBE n TCP-OK" ] &&
    pass "fwd: a YAML gone, its forward gone: none kept" ||
    { grep -E 'forward|skipped|socket' "$W/vmnat.out"
    fail "fwd: gone: said ${GONE_SAID:-no}, ${GONEFWD:-?}"; }
[ "${VT_OWN:-0}" -ge 1 ] && [ "${VT_V6:-0}" -ge 1 ] &&
    [ "${VT_MAC:-}" = 0 ] &&
    pass "vtap: a VM's tap on lan0 pinned by its MAC: its own through, another MAC's none" ||
    fail "vtap: own ${VT_OWN:-?}, IPv6 ${VT_V6:-?}, another MAC ${VT_MAC:-?}"
[ "${VT_OFFER:-}" = 0 ] && [ "${VT_RA:-}" = 0 ] && [ "${VT_D6:-}" = 0 ] &&
    pass "vtap: a VM's DHCP offer, router's advertisement, DHCPv6 server's on lan0: none" ||
    fail "vtap: offer ${VT_OFFER:-?}, ra ${VT_RA:-?}, dhcpv6 ${VT_D6:-?}"
[ "${TM_H0:-}" = yes ] && [ "${TM_TAKEN:-}" = 0 ] &&
    pass "tapmac: a tap's MAC set to H's: the host's frames for H not sent out it" ||
    fail "tapmac: H first ${TM_H0:-no}, the tap took ${TM_TAKEN:-?}"
[ "${TM_SAID:-}" = yes ] && [ "${TM_GONE:-}" = yes ] &&
    [ "${TM_BACK:-}" = yes ] &&
    pass "tapmac: the tap deleted, said; H answers again" ||
    fail "tapmac: said ${TM_SAID:-no}, gone ${TM_GONE:-no}, back ${TM_BACK:-no}"
_ok=1 _why=
for _n in 8 11 64; do
	eval "_s=\${FN_SAID_$_n:-no} _l=\${FN_LAID_$_n:-?}"
	eval "_h=\${FN_HEAL_$_n:-?} _u=\${FN_UP_$_n:-no}"
	[ "$_s" = yes ] && [ "$_l" = "NETPROBE n TCP-OK" ] &&
	    [ "$_h" = "NETPROBE n TCP-OK" ] && [ "$_u" = yes ] ||
	    { _ok=0; _why="$_why $_n: said $_s, laid $_l, healed $_h, up $_u;"; }
done
[ "$_ok" = 1 ] &&
    pass "fwdn: 8, 11 and 64 forwards laid and healed, the last reached" ||
    fail "fwdn:$_why" "$(grep -E 'laid|forward' "$W/vmnat.out" | tail -10)"
[ "${GU_HEARD:-}" = yes ] && [ "${GU_NOLAN:-}" = yes ] &&
    [ "${GU_NOCG:-}" = yes ] && [ "${GU_CGFULL:-}" = yes ] &&
    pass "guest: a carrier's 100.72.5.0/24 heard; vmguest0's K reaches neither it nor the host's 192.0.2.0/24, vmfull0's G does" ||
    fail "guest: heard ${GU_HEARD:-no}, LAN dropped ${GU_NOLAN:-no}, CGNAT dropped ${GU_NOCG:-no}, vmfull0 through ${GU_CGFULL:-no}"
[ "${GU_DNS:-}" = yes ] &&
    pass "guest: K's query sent on to the resolver on the LAN, answered" ||
    fail "guest: K's query" "$(cat "$W/ask.out" 2>/dev/null)"
[ "${GU_FWDLAN:-}" = "NETPROBE n TCP-OK" ] &&
    pass "guest: a forward into K, the LAN host's connect answered, its replies through" ||
    fail "guest: LAN host's connect ${GU_FWDLAN:-?}"
[ "${GU_FWDFULL:-}" = "NETPROBE n TCP-OK" ] &&
    pass "guest: a forward into K, vmfull0's G's connect answered, its replies through" ||
    fail "guest: G's connect ${GU_FWDFULL:-?}"
[ "${OLD_GONE:-}" = yes ] &&
    pass "old: vmnat0, vmnat's mark and none of vm_brs, deleted at the start, said; br9 left" ||
    fail "old: vmnat0 not deleted" "$(cat "$W/old.out" 2>/dev/null)"
_f=${FL_FLAGS:-0x1}
[ "${FL_SAID:-}" = yes ] && [ "${_f%[13579bdf]}" = "$_f" ] &&
    pass "fail: a lay that fails takes vmfull0 down, said" ||
    fail "fail: said ${FL_SAID:-no}, flags ${FL_FLAGS0:-?} to $_f" \
    "$(cat "$W/fail.out" 2>/dev/null)"
tally_done
