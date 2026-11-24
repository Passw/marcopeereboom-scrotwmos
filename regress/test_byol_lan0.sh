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
# -c) are not touched; --nodev, as udev never sees this namespace's
# links.  A Wi-Fi uplink, which no namespace can make, is
# test_appliance's (byol_uplink, on a fake /sys).
#
#   install    dc0 the default route's link, as the stick leaves it after
#	       its DHCP: byol-lan0 writes dc0's MAC into the service's
#	       lan0; no bridge.conf (no user's tap by the helper).
#   none       no default route: byol-lan0 writes neither, says none.
#   boot       the conf with that lan0: dc0 in the bridge lan0, lan0 with
#	       dc0's MAC, dhcpcd on lan0 and the real NICs (a device
#	       link), not dc0 or taps: its lease, 10.9.0.50, on lan0,
#	       none on dc0.
#   tap        a VM's tap in lan0, swmq0a0b0c0 as swmtool vm run names
#	       it, and a user's own tap0: dhcpcd leaves both (its hook
#	       never runs for either).
#   user       a user's bridge br9 and tun tun9: no dhcpcd on them.
#   again      the conf again (runsv's restart of dhcpcd): lan0 there,
#	       dc0 still in it, the same words.
#   wifi       the cable out (ds0 down: no carrier on dc0, lan0 still
#	       up) and wl0, standing in for Wi-Fi, with a server of its
#	       own: wl0's lease, 10.9.0.50, none on lan0.  wl0 a real NIC
#	       to the conf: a tmpfs over its sysfs directory, a device
#	       link in it (fakedev), as no namespace makes one.
#   carrier    a VM up (tap1 in lan0, its fd held open by tap_hold, so
#	       lan0 has carrier with the cable out), lan0-link run as
#	       byol-update lays its service, wl0 leased beside lan0; the
#	       cable out: lan0 down, no lease on it, the default route
#	       via wl0; the cable back: lan0 up, its lease again.
#   nomac     the service's lan0 a MAC no link has: no bridge, dhcpcd
#	       on every link but taps, the bridges, swmt and swmv, its lease
#	       on dc0.
#   noadd      ip link add failing (no bridge module): dc0 in no bridge,
#	       no lan0, dhcpcd on every link but taps, the bridges, swmt and
#	       swmv, its lease on dc0.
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
	# fakedev IF: IF a real NIC to the conf, a device link in a tmpfs
	# over its sysfs directory (this mount namespace's alone).
	fakedev() {
		mount -t tmpfs tmpfs "/sys/class/net/$1" &&
		    ln -s /sys/devices/virtual "/sys/class/net/$1/device"
	}
	# addr IF: IF's IPv4 address, or nothing.
	addr() {
		ip -4 -o addr show dev "$1" 2>/dev/null | awk '{ print $4 }'
	}
	# defs: the links of the default routes, sorted, a space after each.
	defs() {
		ip -4 route show default | awk '{ print $5 }' | sort -u |
		    tr '\n' ' '
	}
	# waitfor COND: COND, a shell test, true, asked each 50 ms to 20 s:
	# 0, or 1.
	waitfor() {
		_n=0
		while ! eval "$1"; do
			[ "$_n" -lt 400 ] || return 1
			sleep 0.05
			_n=$((_n + 1))
		done
	}
	# leased IF...: each IF's lease (an IPv4 address) on it, to 20 s.
	leased() {
		for _i; do
			waitfor "[ -n \"\$(addr $_i)\" ]" || return 1
		done
	}
	# server LINK PEER: a server's net namespace, a sleep's ($SRV), once
	# the sleep is in it; a veth LINK here, PEER there and up.  0, or 1.
	server() {
		unshare --net sleep 120 &
		SRV=$!
		waitfor "[ \"\$(readlink /proc/$SRV/ns/net)\" != \
		    \"\$(readlink /proc/$$/ns/net)\" ]" &&
		    ip link add "$1" type veth peer name "$2" &&
		    ip link set "$2" netns "$SRV" &&
		    nsenter -t "$SRV" -n ip link set "$2" up
	}
	server dc0 ds0 ||
	    { echo "SETUP=no" > "$W/res"; kill "$SRV"; exit 0; }
	S=$SRV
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
	# The hook stub notes each link dhcpcd runs it for.
	printf '#!/bin/sh\necho "$interface $reason" >> %s/hook.log\n' \
	    "$W" > "$W/hook"
	chmod 755 "$W/hook"
	cd "$R/etc/sv/dhcpcd" || exit 0
	OPTS=
	. ./conf
	echo "OPTS1='$OPTS'" >> "$W/res"
	# A VM's tap in lan0, as swmtool vm run names it; a user's own.
	ip tuntap add swmq0a0b0c0 mode tap &&
	    ip link set swmq0a0b0c0 master lan0 up &&
	    ip tuntap add tap0 mode tap && ip link set tap0 master lan0 up &&
	    echo "TAP=yes" >> "$W/res"
	# A user's bridge and tun, up.
	ip link add br9 type bridge && ip link set br9 up &&
	    ip tuntap add tun9 mode tun && ip link set tun9 up &&
	    echo "UBR=yes" >> "$W/res"
	# As Void's run: OPTS unquoted, globbing as the conf left it.
	# shellcheck disable=SC2086
	dhcpcd -B ${OPTS:--M -q} --nodev -f /dev/null -c "$W/hook" \
	    > "$W/log" 2>&1 &
	D=$!
	set +f
	leased lan0
	echo "ADDR=$(addr lan0)" >> "$W/res"
	echo "NICADDR=$(addr dc0)" >> "$W/res"
	echo "MASTER=$(basename "$(readlink /sys/class/net/dc0/master)")" \
	    >> "$W/res"
	echo "BRMAC=$(cat /sys/class/net/lan0/address 2>/dev/null)" \
	    >> "$W/res"
	[ -d /sys/class/net/lan0/bridge ] && echo "BRIDGE=yes" >> "$W/res"
	kill "$D" 2> /dev/null
	wait "$D" 2> /dev/null
	echo "TAPHOOK=$(grep -c '^tap0 \|^swmq0a0b0c0 ' "$W/hook.log" \
	    2>/dev/null)" \
	    >> "$W/res"
	echo "USERHOOK=$(grep -c '^br9 \|^tun9 ' "$W/hook.log" 2>/dev/null)" \
	    >> "$W/res"
	ip link del br9
	ip link del tun9

	# Again, as runsv starts dhcpcd again.
	OPTS=
	. ./conf > "$W/again.out" 2>&1
	set +f
	echo "OPTS2='$OPTS'" >> "$W/res"
	echo "MASTER2=$(basename "$(readlink /sys/class/net/dc0/master)")" \
	    >> "$W/res"
	echo "BRIDGES=$(ls -d /sys/class/net/*/bridge | wc -l)" >> "$W/res"

	# The cable out, the box on Wi-Fi: no carrier on dc0, lan0 still up;
	# wl0 (a veth, ws0 in a second server's namespace) for the Wi-Fi.
	nsenter -t "$S" -n ip link set ds0 down
	if server wl0 ws0 && ip link set wl0 up && fakedev wl0; then
		nsenter -t "$SRV" -n "$B/dhcp_serve" ws0 ok 3600 30 \
		    > "$W/wserve.log" 2>&1 &
		V2=$!
		OPTS=
		. ./conf > "$W/wifi.out" 2>&1
		# shellcheck disable=SC2086
		dhcpcd -B ${OPTS:--M -q} --nodev -f /dev/null -c "$W/hook" \
		    > "$W/wifi.log" 2>&1 &
		D=$!
		set +f
		leased wl0
		echo "WIFI_ADDR=$(addr wl0)" >> "$W/res"
		echo "WIFI_LAN0=$(addr lan0)" >> "$W/res"
		echo "WIFI_UP=$(cat /sys/class/net/lan0/flags)" >> "$W/res"
		kill "$D" "$V2" 2> /dev/null
		wait "$D" "$V2" 2> /dev/null
	fi
	umount /sys/class/net/wl0 2> /dev/null
	ip link del wl0 2> /dev/null
	kill "$SRV" 2> /dev/null
	nsenter -t "$S" -n ip link set ds0 up

	# A VM up, then the cable out: tap1 in lan0, held open as qemu holds
	# its tap, keeps lan0's carrier with dc0's gone; lan0-link, as its
	# service runs it, takes lan0 down; wl0 the Wi-Fi, a server of its
	# own, leased beside lan0 from the start.
	"$B/tap_hold" tap1 > "$W/taphold.log" 2>&1 &
	H=$!
	waitfor '[ -e /sys/class/net/tap1 ]' &&
	    ip link set tap1 master lan0 up
	if server wl0 ws0 && ip link set wl0 up && fakedev wl0; then
		nsenter -t "$SRV" -n "$B/dhcp_serve" ws0 ok 3600 60 \
		    > "$W/cserve.log" 2>&1 &
		V3=$!
		_r=$R/etc/sv/lan0-link/run
		[ -x "$_r" ] &&
		    grep -qx 'exec /usr/local/bin/swmtool lan0-link' "$_r" &&
		    echo "LL_RUN=yes" >> "$W/res"
		"$SWMTOOL" lan0-link > "$W/ll.log" 2>&1 &
		L=$!
		OPTS=
		. ./conf > "$W/carrier.out" 2>&1
		echo "LL_OPTS='$OPTS'" >> "$W/res"
		# shellcheck disable=SC2086
		dhcpcd -B ${OPTS:--M -q} --nodev -f /dev/null -c "$W/hook" \
		    > "$W/carrier.log" 2>&1 &
		D=$!
		set +f
		leased lan0 wl0
		echo "LL_IN_LAN0=$(addr lan0)" >> "$W/res"
		echo "LL_IN_WL0=$(addr wl0)" >> "$W/res"
		echo "LL_IN_CARRIER=$(cat /sys/class/net/lan0/carrier)" \
		    >> "$W/res"
		# The cable out.
		nsenter -t "$S" -n ip link set ds0 down
		waitfor '[ -z "$(addr lan0)" ] && [ "$(defs)" = "wl0 " ]'
		echo "LL_OUT_LAN0=$(addr lan0)" >> "$W/res"
		echo "LL_OUT_WL0=$(addr wl0)" >> "$W/res"
		echo "LL_OUT_DEF='$(defs)'" >> "$W/res"
		echo "LL_OUT_FLAGS=$(cat /sys/class/net/lan0/flags)" >> "$W/res"
		echo "LL_OUT_TAP=$(cat /sys/class/net/tap1/carrier)" >> "$W/res"
		# The cable back.
		nsenter -t "$S" -n ip link set ds0 up
		leased lan0
		echo "LL_BACK_LAN0=$(addr lan0)" >> "$W/res"
		echo "LL_BACK_FLAGS=$(cat /sys/class/net/lan0/flags)" \
		    >> "$W/res"
		kill "$D" "$L" "$V3" 2> /dev/null
		wait "$D" "$L" "$V3" 2> /dev/null
	fi
	umount /sys/class/net/wl0 2> /dev/null
	ip link del wl0 2> /dev/null
	kill "$SRV" "$H" 2> /dev/null
	wait "$H" 2> /dev/null
	ip link set lan0 up

	# The fallbacks: lan0 and dc0 bare again, dhcpcd on every link.
	ip link set dc0 nomaster
	ip link del lan0
	ip link del tap0 2> /dev/null
	ip link del swmq0a0b0c0 2> /dev/null
	ip addr flush dev dc0
	ip link set dc0 down
	# lease DIR KEY: dhcpcd on the conf in DIR, its words and dc0's lease
	lease() {
		cd "$1" || return
		OPTS=
		. ./conf > "$W/$2.out" 2>&1
		echo "${2}_OPTS='$OPTS'" >> "$W/res"
		# shellcheck disable=SC2086
		dhcpcd -B ${OPTS:--M -q} --nodev -f /dev/null -c "$W/hook" \
		    > "$W/$2.log" 2>&1 &
		_d=$!
		set +f
		leased dc0
		echo "${2}_ADDR=$(addr dc0)" >> "$W/res"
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
PLAN=16

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
for _p in unshare nsenter ip dhcpcd awk; do
	command -v "$_p" > /dev/null 2>&1 || skip "no $_p"
done
[ -x "$B/dhcp_serve" ] || skip "dhcp_serve not built"
[ -x "$B/tap_hold" ] || skip "tap_hold not built"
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
    [ ! -e "$R/etc/qemu/bridge.conf" ] &&
    [ ! -s "$W/fill.out" ]; then
	pass "install: dc0's MAC in the service's lan0, no bridge.conf"
else
	cat "$W/fill.out"
	fail "install: no lan0 for the wired uplink"
fi
if [ "${NONE:-}" = 0 ] && [ ! -e "$W/none/etc/sv/dhcpcd/lan0" ] &&
    [ ! -e "$W/none/etc/qemu/bridge.conf" ] &&
    [ ! -s "$W/none.out" ]; then
	pass "none: no default route, no lan0, nothing said"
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
_w='-M -q -A --nodelay -z lan0 -Z dc0,swmq*,tap*,swmc*,swmu*,vmfull0,'
_w="${_w}vmguest0,vmisolated0,"
_w="${_w}swmt*,swmv*"
if [ "${OPTS1:-}" = "$_w" ]; then
	pass "boot: dhcpcd on lan0 and the real NICs, not dc0 or taps ($OPTS1)"
else
	fail "boot: dhcpcd's words: ${OPTS1:-none}"
fi
if [ "${ADDR:-}" = 10.9.0.50/24 ] && [ -z "${NICADDR:-}" ]; then
	pass "boot: the lease 10.9.0.50/24 on lan0, none on dc0"
else
	sed 's/^/    /' "$W/serve.log" "$W/log" 2>/dev/null | tail -20
	fail "boot: lan0 ${ADDR:-none}, dc0 ${NICADDR:-none}"
fi
if [ "${TAP:-}" = yes ] && [ "${TAPHOOK:-}" = 0 ]; then
	pass "tap: swmq0a0b0c0 and tap0 in lan0, no dhcpcd on them"
else
	sed 's/^/    /' "$W/hook.log" 2>/dev/null | tail -20
	fail "tap: taps ${TAP:-not made}, dhcpcd ran on them ${TAPHOOK:-?} \
times"
fi
if [ "${UBR:-}" = yes ] && [ "${USERHOOK:-}" = 0 ]; then
	pass "user: a user's bridge br9 and tun9, no dhcpcd on them"
else
	sed 's/^/    /' "$W/hook.log" 2>/dev/null | tail -20
	fail "user: br9/tun9 ${UBR:-not made}, dhcpcd ran on them ${USERHOOK:-?} times"
fi
if [ "${OPTS2:-}" = "$_w" ] &&
    [ "${MASTER2:-}" = lan0 ] && [ "${BRIDGES:-}" = 1 ]; then
	pass "again: one lan0, dc0 in it, the same words"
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
_f=${WIFI_UP:-0x0}
if [ "${WIFI_ADDR:-}" = 10.9.0.50/24 ] && [ -z "${WIFI_LAN0:-}" ] &&
    [ "${_f%[13579bdf]}" != "$_f" ]; then
	pass "wifi: cable out, lan0 up, the lease 10.9.0.50/24 on wl0"
else
	sed 's/^/    /' "$W/wserve.log" "$W/wifi.out" "$W/wifi.log" \
	    2>/dev/null | tail -20
	fail "wifi: wl0 ${WIFI_ADDR:-none}, lan0 ${WIFI_LAN0:-none} (flags $_f)"
fi
if [ "${LL_RUN:-}" = yes ]; then
	pass "carrier: lan0-link's service as byol-update lays it"
else
	fail "carrier: no /etc/sv/lan0-link/run running swmtool lan0-link"
fi
if [ "${LL_IN_LAN0:-}" = 10.9.0.50/24 ] &&
    [ "${LL_IN_WL0:-}" = 10.9.0.50/24 ] && [ "${LL_IN_CARRIER:-}" = 1 ]; then
	pass "carrier: a VM's tap in lan0, cable in: leases on lan0 and wl0"
else
	sed 's/^/    /' "$W/carrier.out" "$W/carrier.log" "$W/ll.log" \
	    2>/dev/null | tail -20
	fail "carrier: lan0 ${LL_IN_LAN0:-none}, wl0 ${LL_IN_WL0:-none}"
fi
_f=${LL_OUT_FLAGS:-0x1}
if [ -z "${LL_OUT_LAN0:-}" ] && [ "${LL_OUT_DEF:-}" = "wl0 " ] &&
    [ "${LL_OUT_WL0:-}" = 10.9.0.50/24 ] && [ "${LL_OUT_TAP:-}" = 1 ] &&
    [ "${_f%[13579bdf]}" = "$_f" ]; then
	pass "carrier: cable out, VM's tap open: lan0 down, no lease, default via wl0"
else
	sed 's/^/    /' "$W/carrier.log" "$W/ll.log" 2>/dev/null | tail -20
	fail "carrier: cable out: lan0 ${LL_OUT_LAN0:-none} (flags $_f), default via '${LL_OUT_DEF:-}', wl0 ${LL_OUT_WL0:-none}"
fi
_f=${LL_BACK_FLAGS:-0x0}
if [ "${LL_BACK_LAN0:-}" = 10.9.0.50/24 ] &&
    [ "${_f%[13579bdf]}" != "$_f" ]; then
	pass "carrier: cable back: lan0 up, the lease 10.9.0.50/24 on it"
else
	sed 's/^/    /' "$W/carrier.log" "$W/ll.log" 2>/dev/null | tail -20
	fail "carrier: cable back: lan0 ${LL_BACK_LAN0:-none} (flags $_f)"
fi
_d='-M -q -A --nodelay -Z swmq*,tap*,swmc*,swmu*,vmfull0,vmguest0,'
_d="${_d}vmisolated0,swmt*,swmv*"
for _k in NOMAC NOADD; do
	eval "_o=\${${_k}_OPTS:-} _a=\${${_k}_ADDR:-} _m=\${${_k}_MASTER:-}"
	eval "_l=\${${_k}_LAN0:-no}"
	case $_k in
	NOMAC) _w="lan0 a MAC no link has" ;;
	*) _w="ip link add failing" ;;
	esac
	if [ "$_o" = "$_d" ] &&
	    [ "$_a" = 10.9.0.50/24 ] &&
	    [ -z "$_m" ] && [ "$_l" = no ]; then
		pass "$_w: no lan0, dhcpcd on all but the denied, lease on dc0"
	else
		sed 's/^/    /' "$W/$_k.out" "$W/$_k.log" 2>/dev/null | tail -20
		fail "$_w: '$_o', dc0 ${_a:-none}, master ${_m:-none}, lan0 $_l"
	fi
done
tally_done
