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
# test_net_dhcp.sh -- the dom0 DHCP client on a real wire.  A server netns
# runs dhcp_serve on one end of a veth; a client netns runs the monitor's
# side (net_dhcp_run: net_dhcp_start, net_dhcp_dispatch, as privsep.c) on
# the other, and the engine it execs.  Each leg bends the server and checks
# what lands on the client's interface, its routes and its resolver file,
# how the engine ended, and that it ran as its own uid, under seccomp, in
# its own netns.
#
# Needs root (network namespaces) and ip(8).  All work is in throwaway
# netns removed on exit; the host is never touched.
#
# usage: test_net_dhcp.sh [BUILDDIR/regress]

B="${1:-../build/regress}"
. "$(dirname "$0")/tally.sh"
PLAN=40

command -v ip >/dev/null 2>&1 || skip "iproute2 (ip) not installed"
[ "$(id -u)" = 0 ] || skip "needs root for network namespaces"
[ -x "$B/net_dhcp_run" ] && [ -x "$B/dhcp_serve" ] || skip "dhcp helpers not built"

S=swmdhcpS$$; C=swmdhcpC$$
W=$(mktemp -d "${TMPDIR:-/tmp}/netdhcp.XXXXXX")
SRV=; RUN=
cleanup() {
	# A second signal ends what cleanup runs, never cleanup.
	trap : INT TERM HUP
	[ -n "$RUN" ] && kill "$RUN" 2>/dev/null
	[ -n "$SRV" ] && kill "$SRV" 2>/dev/null
	ip netns del "$S" 2>/dev/null
	ip netns del "$C" 2>/dev/null
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The wire could not be built: nothing after it would mean anything.
broken() {
	fail "the test wire: $1"
	tally_done
}

# Wait up to $2 tenths of a second for pattern $1 in the run log.
await() {
	_n=0
	while [ $_n -lt "$2" ]; do
		grep -q "$1" "$W/run.log" 2>/dev/null && return 0
		sleep 0.1
		_n=$((_n + 1))
	done
	return 1
}

# Fresh namespaces: the client's, and the server's with ds0 at 10.9.0.1/24
# wired to the client's dc0.
wire() {
	ip netns del "$S" 2>/dev/null
	ip netns del "$C" 2>/dev/null
	ip netns add "$S" && ip netns add "$C" ||
	    skip "cannot create a network namespace"
	ip -n "$S" link add ds0 type veth peer name dc0 netns "$C" &&
	    ip -n "$S" addr add 10.9.0.1/24 dev ds0 &&
	    ip -n "$S" link set ds0 up && ip -n "$S" link set lo up ||
	    broken "cannot wire the veth"
}

# <mode> <lease> <seconds>: a fresh wire, the server up, the client running
# in the background (its pid in RUN) for <seconds>.
leg() {
	wire
	: > "$W/resolv"
	ip netns exec "$S" "$B/dhcp_serve" ds0 "$1" "$2" $(($3 + 2)) \
	    > "$W/srv.log" 2>&1 &
	SRV=$!
	_n=0
	until grep -q "up on" "$W/srv.log" 2>/dev/null; do
		sleep 0.1
		_n=$((_n + 1))
		[ $_n -lt 50 ] || broken "the server did not come up"
	done
	timeout $(($3 + 15)) ip netns exec "$C" "$B/net_dhcp_run" dc0 \
	    "$W/resolv" "$3" > "$W/run.log" 2>&1 &
	RUN=$!
}

# The client and the server are done; an engine killed by a signal (a
# seccomp kill) is a failure of whatever leg it was.
finish() {
	wait "$RUN"
	RUN=
	kill "$SRV" 2>/dev/null
	wait "$SRV" 2>/dev/null
	SRV=
	if grep -q "engine killed by signal" "$W/run.log"; then
		show
		fail "$1: the engine was killed by a signal"
	else
		pass "$1: the engine ended without a signal"
	fi
}

addr() { ip -n "$C" -4 -o addr show dev dc0 2>/dev/null | awk '{print $4}'; }
show() { sed 's/^/    /' "$W/run.log" "$W/srv.log"; }

# --- ok: a lease lands, whole ------------------------------------------------
leg ok 3600 5
_ino=$(ls -i "$W/resolv" | awk '{print $1}')
if await "run: bound" 40; then
	pass "ok: the client is bound"
else
	show; fail "ok: no lease in 4s"
fi
[ "$(addr)" = 10.9.0.50/24 ] && pass "ok: 10.9.0.50/24 is on the NIC" ||
    fail "ok: the NIC holds '$(addr)', not 10.9.0.50/24"
ip -n "$C" route show default | grep -q "default via 10.9.0.1 dev dc0" &&
    pass "ok: the default route is via the router" ||
    fail "ok: no default route via 10.9.0.1" "$(ip -n "$C" route)"
[ "$(grep -c '^nameserver' "$W/resolv")" = 2 ] &&
    grep -qx "nameserver 10.9.0.53" "$W/resolv" &&
    grep -qx "nameserver 9.9.9.9" "$W/resolv" &&
    [ "$(ls -i "$W/resolv" | awk '{print $1}')" = "$_ino" ] &&
    pass "ok: the resolver file names both servers, written in place" ||
    fail "ok: the resolver file is wrong or replaced" "$(cat "$W/resolv")"
grep -qx "run: dns 10.9.0.53 refused none" "$W/run.log" &&
    pass "ok: the switch's clients' resolver would be the first server" ||
    { show; fail "ok: the clients' resolver is not the first server"; }
ip -n "$C" -6 addr show dev dc0 | grep -q inet6 &&
    fail "ok: the NIC has an IPv6 address" ||
    pass "ok: IPv6 is off on the NIC"
await "run: engine uid" 30
grep -q "run: engine uid 499999 seccomp 2 nonewprivs 1 netns own" \
    "$W/run.log" &&
    pass "ok: the engine runs as uid 499999, seccomp filter, no new privs, own netns" ||
    { show; fail "ok: the engine's sandbox is not as built"; }
finish ok
grep -q "engine stopped" "$W/run.log" && [ -z "$(addr)" ] &&
    ! grep -q '^nameserver' "$W/resolv" &&
    pass "ok: stopping the engine takes the address and the servers away" ||
    fail "ok: the lease outlived the engine" "addr '$(addr)'"

# --- nak: a NAK binds nothing, and the client starts over ---------------------
leg nak 3600 7
finish nak
grep -q "REQUEST -> NAK" "$W/srv.log" && pass "nak: the server said NAK" ||
    { show; fail "nak: the server never saw a REQUEST"; }
! grep -q "run: bound" "$W/run.log" && [ -z "$(addr)" ] &&
    pass "nak: nothing is bound, no address" ||
    { show; fail "nak: a NAK'd lease was applied"; }
[ "$(grep -c 'DISCOVER' "$W/srv.log")" -ge 2 ] &&
    pass "nak: the client starts over with a new DISCOVER" ||
    { show; fail "nak: the client did not start over"; }

# --- badrouter: the monitor refuses a lease the engine hands it ---------------
leg badrouter 3600 4
if await "refused a lease from the engine" 40; then
	pass "badrouter: the monitor refuses the record"
else
	show; fail "badrouter: the monitor did not refuse the record"
fi
[ -z "$(addr)" ] && [ -z "$(ip -n "$C" route show default)" ] &&
    pass "badrouter: nothing was applied, not even for a moment" ||
    fail "badrouter: something was applied" "addr '$(addr)'"
finish badrouter

# --- baddns: one bad name server costs that server, not the lease -------------
leg baddns 3600 4
if await "run: bound 10.9.0.50/24 router 10.9.0.1 dns 1 ntp 1" 40 &&
    grep -qx "nameserver 9.9.9.9" "$W/resolv" &&
    ! grep -q "127.0.0.53" "$W/resolv"; then
	pass "baddns: bound with the one good name server"
else
	show; fail "baddns: the lease or its name servers are wrong"
fi
grep -qx "run: dns 9.9.9.9 refused none" "$W/run.log" &&
    pass "baddns: the clients' resolver is the one the parse kept" ||
    { show; fail "baddns: the clients' resolver is not 9.9.9.9"; }
finish baddns

# --- badntp: a loopback time server costs that server, not the lease ---------
leg badntp 3600 4
await "run: bound 10.9.0.50/24 router 10.9.0.1 dns 2 ntp 0" 40 &&
    pass "badntp: 127.0.0.123 dropped at bind, the lease kept" ||
    { show; fail "badntp: the loopback time server was kept, or no lease"; }
finish badntp

# --- the clients' resolver from a lease: refused servers, no server ---------
leg refdns 3600 4
if await "run: dns" 40 &&
    grep -qx "run: dns 10.9.0.53 refused 169.254.1.1" "$W/run.log"; then
	pass "refdns: 169.254 refused as a resolver, the next one taken"
else
	show; fail "refdns: the refused server was taken, or no other"
fi
finish refdns
leg ownaddr 3600 4
if await "run: dns" 40 &&
    grep -qx "run: dns none refused 10.9.0.50" "$W/run.log" &&
    grep -q "run: bound 10.9.0.50" "$W/run.log"; then
	pass "ownaddr: the lease's own address refused: none, the lease kept"
else
	show; fail "ownaddr: a refused resolver was taken, or the lease lost"
fi
finish ownaddr
leg nodns 3600 4
if await "run: dns" 40 &&
    grep -qx "run: dns none refused none" "$W/run.log"; then
	pass "nodns: a lease with no server: no resolver"
else
	show; fail "nodns: a resolver came from nowhere"
fi
finish nodns

# --- change: a renewal that moves the address ---------------------------------
leg change 8 8
_ino=$(ls -i "$W/resolv" | awk '{print $1}')
if await "run: bound 10.9.0.60" 80; then
	pass "change: the renewal moves the client to 10.9.0.60"
else
	show; fail "change: no move to 10.9.0.60"
fi
[ "$(addr)" = 10.9.0.60/24 ] && pass "change: only the new address is on the NIC" ||
    fail "change: the NIC holds '$(addr)'"
ip -n "$C" route show default | grep -q "default via 10.9.0.1 dev dc0" &&
    [ "$(ls -i "$W/resolv" | awk '{print $1}')" = "$_ino" ] &&
    pass "change: the default route is back, the resolver file the same file" ||
    fail "change: the route is gone or the file replaced" "$(ip -n "$C" route)"
finish change

# --- silent2: the server stops answering, the lease runs out ------------------
leg silent2 6 14
if await "run: lost" 130; then
	pass "silent2: the lease expires when the server goes silent"
else
	show; fail "silent2: the lease never expired"
fi
awk '/run: lost/ { l = 1 } l && /^run: dns none refused none$/ { f = 1 }
    END { exit !f }' "$W/run.log" &&
    pass "silent2: the lease gone, no resolver" ||
    { show; fail "silent2: a resolver outlived the lease"; }
[ -z "$(addr)" ] && ! grep -q '^nameserver' "$W/resolv" &&
    pass "silent2: the expired lease is off the NIC and the resolver file" ||
    fail "silent2: the expired lease stayed" "addr '$(addr)'"
[ "$(grep -c 'REQUEST -> ACK' "$W/srv.log")" = 2 ] &&
    grep -q "REQUEST, silent" "$W/srv.log" &&
    pass "silent2: the client renewed once, then kept asking" ||
    { show; fail "silent2: the renewal did not run as scripted"; }
finish silent2

# --- unplug: the NIC goes away under a bound engine ---------------------------
leg ok 3600 6
if await "run: bound" 40; then
	ip -n "$C" link del dc0
	if await "engine exited 3: its NIC is gone" 30; then
		pass "unplug: the engine ends, saying its NIC is gone"
	else
		show; fail "unplug: the engine outlived its NIC"
	fi
else
	show; fail "unplug: never bound, so never unplugged"
fi
grep -c '^nameserver' "$W/resolv" | grep -qx 0 &&
    pass "unplug: the resolver file is emptied" ||
    fail "unplug: the resolver file still names servers"
finish unplug

# --- pick: no physical wired NIC, so the monitor takes none -------------------
wire
ip -n "$C" link add dm0 type dummy && ip -n "$C" link set dm0 up ||
    broken "cannot add a dummy"
timeout 15 ip netns exec "$C" "$B/net_dhcp_run" - "$W/resolv" 1 \
    > "$W/run.log" 2>&1
grep -q "run: start failed" "$W/run.log" &&
    pass "pick: a veth and a dummy are no NIC to take" ||
    { show; fail "pick: the monitor took a virtual interface"; }

tally_done
