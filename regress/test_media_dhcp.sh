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
# test_media_dhcp -- the stick's DHCP try (media-init), timed: links_up,
# dhcp_run and dhcp_take taken from the script itself, not copied, and
# run in a net and mount namespace of their own against dhcp_serve on
# the far end of a veth (dc0 here, ds0 in the server's namespace).  The
# host's dhcpcd is never reached: a tmpfs on /run (its control socket)
# and on /var/db/dhcpcd (its leases), and the hooks a stub (-c), so no
# file of the host's /etc is written.  The inner half refuses to run in
# the namespaces it was started from.
#
#   arp        links_up: arp_ignore 1, arp_announce 2 (all, default).
#   links up   links_up brings dc0 up: its carrier there before the try.
#   lease      dhcp_take puts dhcp_serve's 10.9.0.50 on dc0 and logs
#	       "dhcp: 10.9.0.50/24 no ARP check".
#   discover   the first DISCOVER under 1 s after the start, and dhcpcd
#	       says no "delaying" (--nodelay).
#   time       start to address under 4 s: an ARP probe of the address
#	       (RFC 5227) alone takes 4 s or more after the ACK.
#   renew      dhcp_run -b, the dhcpcd that stays: the address held, its
#	       REQUEST answered, no ARP probe said in its log.
#   no server  a try with no answer ends with no address in 20 s or less.
#   late NIC   a link made after links_up is up after it runs again.
#   callers    net_try and net_ask run links_up before the pick and the
#	       try, and run dhcpcd only through dhcp_run or dhcp_take.
#
# usage: sh test_media_dhcp.sh [builddir]  (root)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
MEDIA_INIT="$(cd "$(dirname "$0")" && pwd)/../scripts/appliance/media-init"

# CLOCK_MONOTONIC in ms, dhcp_serve's clock (root reads timer_list).
now_ms() {
	awk '/^now at/ { printf "%d\n", $3 / 1000000; exit }' /proc/timer_list
}

# The ms of dhcp_serve's first line of kind $2 in log $1; empty: none.
seen_ms() {
	sed -n "s/^dhcp_serve: seen \([0-9]*\) $2.*/\1/p" "$1" | head -1
}

# The address on dc0, or nothing.
addr() {
	ip -4 -o addr show dev "${1:-dc0}" | awk '{ print $4 }' | head -1
}

# The namespaces' half.  Every file in $W; results as KEY=value in $W/res.
if [ "${2:-}" = inner ]; then
	W=${3:-}
	if [ -z "$W" ] || [ -z "${4:-}" ] || [ -z "${5:-}" ] ||
	    [ "$(readlink /proc/self/ns/mnt)" = "$4" ] ||
	    [ "$(readlink /proc/self/ns/net)" = "$5" ]; then
		echo "inner: not in namespaces of its own; refused" >&2
		exit 1
	fi
	LOG=$W/log
	mount --make-rprivate /
	mount -t tmpfs tmpfs /run
	mount -t tmpfs tmpfs /var/db/dhcpcd 2>/dev/null ||
	    { mkdir -p /var/db/dhcpcd && mount -t tmpfs tmpfs /var/db/dhcpcd; }
	mount -t sysfs sysfs /sys	# this net namespace's links
	if [ -e /run/dhcpcd ] || [ -n "$(ls /var/db/dhcpcd)" ]; then
		echo "inner: the host's dhcpcd state still seen; refused" >&2
		exit 1
	fi
	mkdir -p /run/dhcpcd
	chown _dhcpcd /var/db/dhcpcd /run/dhcpcd 2>/dev/null
	ip link set lo up
	unshare --net sleep 120 &
	S=$!
	sleep 0.2
	ip link add dc0 type veth peer name ds0 &&
	    ip link set ds0 netns "$S" &&
	    nsenter -t "$S" -n ip link set ds0 up ||
	    { echo "SETUP=no" > "$W/res"; kill "$S"; exit 0; }
	nsenter -t "$S" -n "$B/dhcp_serve" ds0 ok 3600 30 \
	    > "$W/serve.log" 2>&1 &
	V=$!
	sleep 0.3
	printf '#!/bin/sh\nexit 0\n' > "$W/hook"
	# No udev here: the interfaces as the kernel has them.
	echo nodev > "$W/dhcpcd.conf"
	chmod 755 "$W/hook"
	eval "$(sed -n '/^links_up() {/,/^}/p; /^dhcp_run() {/,/^}/p;
	    /^DHCP_WAIT=/p; /^dhcp_take() {/,/^}/p' "$MEDIA_INIT")"
	links_up 2> /dev/null
	{
		echo "ARP=$(cat /proc/sys/net/ipv4/conf/all/arp_ignore \
		    /proc/sys/net/ipv4/conf/all/arp_announce \
		    /proc/sys/net/ipv4/conf/default/arp_ignore \
		    /proc/sys/net/ipv4/conf/default/arp_announce | tr '\n' ,)"
	} > "$W/res"
	_c=0
	_n=0
	while [ "$_n" -lt 20 ]; do
		_c=$(cat /sys/class/net/dc0/carrier 2>/dev/null || echo 0)
		[ "$_c" = 1 ] && break
		sleep 0.1
		_n=$((_n + 1))
	done
	echo "CARRIER=$_c" >> "$W/res"

	# The try.
	t0=$(now_ms)
	dhcp_take -d -f "$W/dhcpcd.conf" -c "$W/hook" > "$W/take.log" 2>&1
	t1=$(now_ms)
	d=$(seen_ms "$W/serve.log" DISCOVER)
	{
		echo "MS=$((t1 - t0))"
		echo "DISC=$(( ${d:-999999999} - t0 ))"
		echo "ADDR=$(addr)"
	} >> "$W/res"

	# The dhcpcd that stays.
	n0=$(grep -c 'REQUEST -> ACK' "$W/serve.log")
	dhcp_run -b -d -f "$W/dhcpcd.conf" -c "$W/hook" > "$W/renew.log" 2>&1
	_n=0
	while [ "$_n" -lt 30 ] &&
	    [ "$(grep -c 'REQUEST -> ACK' "$W/serve.log")" -le "$n0" ]; do
		sleep 0.1
		_n=$((_n + 1))
	done
	sleep 1
	{
		echo "RENEW_ACK=$(( $(grep -c 'REQUEST -> ACK' \
		    "$W/serve.log") - n0 ))"
		echo "RENEW_ADDR=$(addr)"
	} >> "$W/res"
	dhcpcd -x > /dev/null 2>&1
	sleep 0.5
	kill "$V" 2> /dev/null
	wait "$V" 2> /dev/null

	# No server: the lease, its file and the address gone first.
	ip -4 addr flush dev dc0
	rm -f /var/db/dhcpcd/*
	nsenter -t "$S" -n "$B/dhcp_serve" ds0 silentdisc 3600 40 \
	    > "$W/silent.log" 2>&1 &
	V=$!
	sleep 0.3
	t0=$(now_ms)
	dhcp_take -f "$W/dhcpcd.conf" -c "$W/hook" > "$W/silent-take.log" 2>&1
	t1=$(now_ms)
	{
		echo "NOSRV_MS=$((t1 - t0))"
		echo "NOSRV_ADDR=$(addr)"
		echo "NOSRV_DISC=$(grep -c 'seen .* DISCOVER' "$W/silent.log")"
	} >> "$W/res"
	dhcpcd -x > /dev/null 2>&1
	kill "$V" 2> /dev/null

	# A NIC after links_up: up once it runs again.
	ip link add dc1 type veth peer name ds1 &&
	    ip link set ds1 netns "$S" &&
	    nsenter -t "$S" -n ip link set ds1 up
	echo "LATE_BEFORE=$(cat /sys/class/net/dc1/operstate 2>/dev/null)" \
	    >> "$W/res"
	links_up 2> /dev/null
	ip -o link show dev dc1 | grep -q '[<,]UP[,>]' &&
	    echo "LATE_UP=1" >> "$W/res"
	kill "$S" 2> /dev/null
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=10

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
for _p in unshare nsenter ip dhcpcd awk; do
	command -v "$_p" > /dev/null 2>&1 || skip "no $_p"
done
[ -x "$B/dhcp_serve" ] || skip "dhcp_serve not built"
[ -r "$MEDIA_INIT" ] || skip "no media-init"
[ -r /proc/timer_list ] || skip "no /proc/timer_list"

W=$(mktemp -d "${TMPDIR:-/tmp}/mediadhcp.XXXXXX")
chmod 755 "$W"
cleanup() {
	trap : INT TERM HUP
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

timeout 120 unshare --net --mount --fork sh "$0" "$B" inner "$W" \
    "$(readlink /proc/self/ns/mnt)" "$(readlink /proc/self/ns/net)"
[ -r "$W/res" ] || skip "the namespaces did not run"
grep -q '^SETUP=no' "$W/res" && skip "no veth across the namespaces"
. "$W/res"

# show <file>...: their tails, under a failure.
show() {
	for _f; do
		tail -15 "$W/$_f" 2>/dev/null | sed "s/^/    $_f: /"
	done
}

if [ "${ARP:-}" = 1,2,1,2, ]; then
	pass "links_up: arp_ignore 1, arp_announce 2"
else
	fail "links_up: arp_ignore, arp_announce: ${ARP:-unread}"
fi
if [ "${CARRIER:-0}" = 1 ]; then
	pass "links_up: dc0 up, its carrier there before the DHCP try"
else
	fail "links_up: no carrier on dc0 before the DHCP try"
fi
if [ "${ADDR:-}" = 10.9.0.50/24 ] &&
    grep -q '^dhcp: 10.9.0.50/24 no ARP check$' "$W/take.log"; then
	pass "dhcp_take: 10.9.0.50/24 on dc0, logged with no ARP check"
else
	show serve.log take.log
	fail "dhcp_take: no lease on dc0 (${ADDR:-none}), or no log line"
fi
if [ "${DISC:-999999}" -lt 1000 ] && ! grep -q delaying "$W/take.log"; then
	pass "dhcp_take: the first DISCOVER in ${DISC} ms, no delay"
else
	grep delaying "$W/take.log" | sed 's/^/    /'
	fail "dhcp_take: the first DISCOVER in ${DISC:-?} ms, or a delay"
fi
if [ -n "${ADDR:-}" ] && [ "${MS:-99999}" -lt 4000 ]; then
	pass "dhcp_take: the address in ${MS} ms, under 4 s"
else
	fail "dhcp_take: the address in ${MS:-?} ms, not under 4 s"
fi
if [ "${RENEW_ADDR:-}" = 10.9.0.50/24 ] && [ "${RENEW_ACK:-0}" -ge 1 ] &&
    ! grep -q probing "$W/renew.log"; then
	pass "dhcp_run -b: the address held, its REQUEST answered, no probe"
else
	show renew.log
	fail "dhcp_run -b: ${RENEW_ADDR:-no address}, ${RENEW_ACK:-0} ACK, or a probe"
fi
if [ -z "${NOSRV_ADDR:-}" ] && [ "${NOSRV_DISC:-0}" -ge 1 ] &&
    [ "${NOSRV_MS:-99999}" -le 20000 ]; then
	pass "no server: no address in ${NOSRV_MS} ms, 20 s or less"
else
	show silent.log silent-take.log
	fail "no server: ${NOSRV_ADDR:-no address} in ${NOSRV_MS:-?} ms"
fi
if [ "${LATE_BEFORE:-}" = down ] && [ "${LATE_UP:-0}" = 1 ]; then
	pass "a late NIC: down, then up after links_up again"
else
	fail "a late NIC: ${LATE_BEFORE:-?}, up ${LATE_UP:-0}"
fi
_t=$(sed -n '/^net_try() {/,/^}/p' "$MEDIA_INIT")
_a=$(sed -n '/^net_ask() {/,/^}/p' "$MEDIA_INIT")
if printf '%s\n' "$_t" | grep -q '^[[:space:]]*links_up$' &&
    printf '%s\n' "$_a" | sed -n '/links_up/,$p' | grep -q 'wired_if' &&
    ! printf '%s\n%s\n' "$_t" "$_a" | grep -q '^[^#]*dhcpcd -'; then
	pass "net_try, net_ask: links_up first, dhcpcd only by dhcp_run"
else
	fail "net_try, net_ask: no links_up first, or a dhcpcd of their own"
fi
if [ "$(sed -n '/^dhcp_run() {/,/^}/p' "$MEDIA_INIT" |
    grep -c -- '-A --nodelay')" = 1 ]; then
	pass "dhcp_run: -A --nodelay"
else
	fail "dhcp_run: not -A --nodelay"
fi
tally_done
