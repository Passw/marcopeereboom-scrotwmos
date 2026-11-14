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
# test_byol_lan0 -- byol's bridge lan0 for its VMs: what the install
# finds (swmtool fill byol-lan0, its plan step) and what the box does at
# boot (the conf fill byol-update writes in /etc/sv/dhcpcd, run by Void's
# run line), in a net and mount namespace of its own: a veth, dc0 here and
# ds0 in a server's namespace, dhcp_serve on ds0.  The host's network,
# dhcpcd, its control socket and lease files (a tmpfs on /run/dhcpcd and
# /var/db/dhcpcd here), its config (-f /dev/null) and its hooks (a stub,
# -c) are not touched.  A Wi-Fi uplink, which no namespace can make, is
# test_appliance's (byol_uplink, on a fake /sys).
#
#   install    dc0 the default route's link, as the stick leaves it after
#	       its DHCP: byol-lan0 writes dc0's MAC into the service's
#	       lan0, and bridge.conf allows lan0.
#   none       no default route: byol-lan0 writes neither, says none.
#   boot       the conf with that lan0: dc0 in the bridge lan0, lan0 with
#	       dc0's MAC, dhcpcd on lan0 alone: its lease, 10.9.0.50, on
#	       lan0, none on dc0.
#   again      the conf again (runsv's restart of dhcpcd): lan0 there,
#	       dc0 still in it, dhcpcd still told lan0.
#   nomac      the service's lan0 a MAC no link has: no bridge, dhcpcd
#	       on every link, its lease on dc0.
#   noadd      ip link add failing (no bridge module): dc0 in no bridge,
#	       no lan0, dhcpcd on every link, its lease on dc0.
#
# usage: sh test_byol_lan0.sh [builddir]  (root)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
SWMTOOL="$(cd "$(dirname "$0")/.." && pwd)/build/installer/swmtool"

# In the namespaces; each result a KEY=value line in $W/res.
if [ "${2:-}" = inner ]; then
	W=$3
	R=$W/root
	for _d in /run/dhcpcd /var/db/dhcpcd; do
		mkdir -p "$_d" && mount -t tmpfs tmpfs "$_d" ||
		    { echo "SETUP=no" > "$W/res"; exit 0; }
		chown _dhcpcd "$_d" 2>/dev/null
	done
	mount -t sysfs sysfs /sys	# this net namespace's links
	ip link set lo up
	unshare --net sleep 60 &
	S=$!
	sleep 0.2
	ip link add dc0 type veth peer name ds0 &&
	    ip link set ds0 netns "$S" &&
	    nsenter -t "$S" -n ip link set ds0 up ||
	    { echo "SETUP=no" > "$W/res"; kill "$S"; exit 0; }
	MAC=$(cat /sys/class/net/dc0/address)
	echo "MAC=$MAC" > "$W/res"

	# The install: the stick's lease on dc0, its default route.
	ip link set dc0 up
	ip addr add 10.9.0.2/24 dev dc0
	ip route add default via 10.9.0.1 dev dc0
	"$SWMTOOL" fill byol-lan0 "$R" > "$W/fill.out" 2>&1
	echo "FILL=$?" >> "$W/res"
	# No default route: none.
	ip route del default
	"$SWMTOOL" fill byol-lan0 "$W/none" > "$W/none.out" 2>&1
	echo "NONE=$?" >> "$W/res"

	# The boot: dc0 down and bare, then Void's run line on the conf.
	ip addr flush dev dc0
	ip link set dc0 down
	nsenter -t "$S" -n "$B/dhcp_serve" ds0 ok 3600 90 \
	    > "$W/serve.log" 2>&1 &
	V=$!
	printf '#!/bin/sh\nexit 0\n' > "$W/hook"
	chmod 755 "$W/hook"
	cd "$R/etc/sv/dhcpcd" || exit 0
	OPTS=
	. ./conf
	echo "OPTS1='$OPTS'" >> "$W/res"
	# shellcheck disable=SC2086
	dhcpcd -B ${OPTS:--M -q} -f /dev/null -c "$W/hook" > "$W/log" 2>&1 &
	D=$!
	_n=0
	_a=
	while [ "$_n" -lt 200 ]; do
		_a=$(ip -4 -o addr show dev lan0 2>/dev/null |
		    awk '{ print $4 }')
		[ -n "$_a" ] && break
		sleep 0.05
		_n=$((_n + 1))
	done
	echo "ADDR=$_a" >> "$W/res"
	echo "NICADDR=$(ip -4 -o addr show dev dc0 | awk '{ print $4 }')" \
	    >> "$W/res"
	echo "MASTER=$(basename "$(readlink /sys/class/net/dc0/master)")" \
	    >> "$W/res"
	echo "BRMAC=$(cat /sys/class/net/lan0/address 2>/dev/null)" \
	    >> "$W/res"
	[ -d /sys/class/net/lan0/bridge ] && echo "BRIDGE=yes" >> "$W/res"
	kill "$D" 2> /dev/null
	wait "$D" 2> /dev/null

	# Again, as runsv starts dhcpcd again.
	OPTS=
	. ./conf > "$W/again.out" 2>&1
	echo "OPTS2='$OPTS'" >> "$W/res"
	echo "MASTER2=$(basename "$(readlink /sys/class/net/dc0/master)")" \
	    >> "$W/res"
	echo "BRIDGES=$(ls -d /sys/class/net/*/bridge | wc -l)" >> "$W/res"

	# The fallbacks: lan0 and dc0 bare again, dhcpcd on every link.
	ip link set dc0 nomaster
	ip link del lan0
	ip addr flush dev dc0
	ip link set dc0 down
	# lease DIR KEY: dhcpcd on the conf in DIR, its words and dc0's lease
	lease() {
		cd "$1" || return
		OPTS=
		. ./conf > "$W/$2.out" 2>&1
		echo "${2}_OPTS='$OPTS'" >> "$W/res"
		# shellcheck disable=SC2086
		dhcpcd -B ${OPTS:--M -q} -f /dev/null -c "$W/hook" \
		    > "$W/$2.log" 2>&1 &
		_d=$!
		_n=0
		_a=
		while [ "$_n" -lt 200 ]; do
			_a=$(ip -4 -o addr show dev dc0 2>/dev/null |
			    awk '{ print $4 }')
			[ -n "$_a" ] && break
			sleep 0.05
			_n=$((_n + 1))
		done
		echo "${2}_ADDR=$_a" >> "$W/res"
		echo "${2}_MASTER=$(basename "$(readlink \
		    /sys/class/net/dc0/master)" 2>/dev/null)" >> "$W/res"
		[ -e /sys/class/net/lan0 ] && echo "${2}_LAN0=yes" >> "$W/res"
		kill "$_d" 2> /dev/null
		wait "$_d" 2> /dev/null
		ip link set dc0 nomaster 2> /dev/null
		ip link del lan0 2> /dev/null
		ip addr flush dev dc0
		ip link set dc0 down
	}
	# lan0 names a MAC no link has.
	mkdir -p "$W/nomac"
	cp "$R/etc/sv/dhcpcd/conf" "$W/nomac/conf"
	echo 02:00:00:00:00:99 > "$W/nomac/lan0"
	lease "$W/nomac" NOMAC
	# The bridge cannot be made: ip link add fails, as with no bridge
	# module.
	mkdir -p "$W/bin"
	IP=$(command -v ip)
	printf '#!/bin/sh\ncase "$*" in\n*"link add"*)\n\techo "ip: no bridge" >&2\n\texit 2 ;;\nesac\nexec %s "$@"\n' \
	    "$IP" > "$W/bin/ip"
	chmod 755 "$W/bin/ip"
	PATH="$W/bin:$PATH"
	lease "$R/etc/sv/dhcpcd" NOADD
	PATH="${PATH#"$W/bin:"}"
	kill "$V" "$S" 2> /dev/null
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=9

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
for _p in unshare nsenter ip dhcpcd awk; do
	command -v "$_p" > /dev/null 2>&1 || skip "no $_p"
done
[ -x "$B/dhcp_serve" ] || skip "dhcp_serve not built"
[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"

W=$(mktemp -d "${TMPDIR:-/tmp}/byollan0.XXXXXX")
chmod 755 "$W"
cleanup() {
	trap : INT TERM HUP
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# A byol root as an install leaves it, updated: the conf written.
R="$W/root"
mkdir -p "$W/tree" "$W/none" "$R/etc/sv/swm-wl" "$R/etc/scrotwmos" \
    "$R/usr/lib/scrotwmos"
echo "0.0.2 2026-11-11" > "$W/tree/VERSION"
printf "SWM_USER='marco'\nSWM_KEYBOARD='us'\n" > "$R/etc/sv/swm-wl/run"
printf 'modkey = Mod4\n' > "$R/etc/scrotwmos/swm-wl.conf"
"$SWMTOOL" fill byol-update "$W/tree" "$R" > "$W/out" 2>&1 ||
    { cat "$W/out"; skip "byol-update failed"; }

timeout 120 unshare --net --mount --fork sh "$0" "$B" inner "$W"
[ -r "$W/res" ] || skip "the namespaces did not run"
grep -q '^SETUP=no' "$W/res" && skip "no veth across the namespaces"
. "$W/res"

if [ "${FILL:-}" = 0 ] &&
    [ "$(cat "$R/etc/sv/dhcpcd/lan0" 2>/dev/null)" = "$MAC" ] &&
    [ "$(cat "$R/etc/qemu/bridge.conf" 2>/dev/null)" = "allow lan0" ] &&
    grep -qx "lan0: dc0, $MAC" "$W/fill.out"; then
	pass "install: dc0's MAC in the service's lan0, bridge.conf allows lan0"
else
	cat "$W/fill.out"
	fail "install: no lan0 for the wired uplink"
fi
if [ "${NONE:-}" = 0 ] && [ ! -e "$W/none/etc/sv/dhcpcd/lan0" ] &&
    [ ! -e "$W/none/etc/qemu/bridge.conf" ] &&
    grep -qx "lan0: none, no uplink" "$W/none.out"; then
	pass "none: no default route, no lan0, said"
else
	cat "$W/none.out"
	fail "none: a lan0 with no uplink"
fi
if [ "${BRIDGE:-}" = yes ] && [ "${MASTER:-}" = lan0 ] &&
    [ "${BRMAC:-}" = "$MAC" ]; then
	pass "boot: dc0 in the bridge lan0, lan0 with dc0's MAC"
else
	fail "boot: no bridge (${BRIDGE:-no}, master ${MASTER:-none})"
fi
if [ "${OPTS1:-}" = "-M -q -A --nodelay lan0" ]; then
	pass "boot: dhcpcd told lan0 alone ($OPTS1)"
else
	fail "boot: dhcpcd's words: ${OPTS1:-none}"
fi
if [ "${ADDR:-}" = 10.9.0.50/24 ] && [ -z "${NICADDR:-}" ]; then
	pass "boot: the lease 10.9.0.50/24 on lan0, none on dc0"
else
	sed 's/^/    /' "$W/serve.log" "$W/log" 2>/dev/null | tail -20
	fail "boot: lan0 ${ADDR:-none}, dc0 ${NICADDR:-none}"
fi
if [ "${OPTS2:-}" = "-M -q -A --nodelay lan0" ] &&
    [ "${MASTER2:-}" = lan0 ] && [ "${BRIDGES:-}" = 1 ]; then
	pass "again: one lan0, dc0 in it, dhcpcd told lan0"
else
	cat "$W/again.out"
	fail "again: ${OPTS2:-none}, master ${MASTER2:-none}, ${BRIDGES:-?} bridges"
fi
if [ ! -s "$W/again.out" ]; then
	pass "again: the conf says nothing (lan0 made once)"
else
	cat "$W/again.out"
	fail "again: the conf complained"
fi
for _k in NOMAC NOADD; do
	eval "_o=\${${_k}_OPTS:-} _a=\${${_k}_ADDR:-} _m=\${${_k}_MASTER:-}"
	eval "_l=\${${_k}_LAN0:-no}"
	case $_k in
	NOMAC) _w="lan0 a MAC no link has" ;;
	*) _w="ip link add failing" ;;
	esac
	if [ "$_o" = "-M -q -A --nodelay" ] && [ "$_a" = 10.9.0.50/24 ] &&
	    [ -z "$_m" ] && [ "$_l" = no ]; then
		pass "$_w: no lan0, dhcpcd on every link, the lease on dc0"
	else
		sed 's/^/    /' "$W/$_k.out" "$W/$_k.log" 2>/dev/null | tail -20
		fail "$_w: '$_o', dc0 ${_a:-none}, master ${_m:-none}, lan0 $_l"
	fi
done
tally_done
