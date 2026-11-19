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
# test_byol_dhcp -- byol's dhcpcd service, timed: the conf swmtool fill
# byol-update writes in /etc/sv/dhcpcd, run by Void's run line, in a net
# and mount namespace of its own against dhcp_serve on the far end of a
# veth (dc0 here, ds0 in the server's namespace).  dhcpcd starts before
# dc0 is up, as at boot before the carrier.  The host's dhcpcd, its
# control socket and lease files (a tmpfs on /run/dhcpcd and
# /var/db/dhcpcd here), its config (-f /dev/null) and its hooks (a stub,
# -c) are not touched; --nodev, as udev never sees this namespace's
# links.
#
#   conf       the update writes /etc/sv/dhcpcd/conf.
#   lease      dhcpcd puts dhcp_serve's 10.9.0.50 on dc0.
#   time       dc0 up to address under 4 s: an ARP probe of the address
#	       (RFC 5227) alone takes 4 s or more after the ACK, and no
#	       fixed wait for the carrier.
#
# usage: sh test_byol_dhcp.sh [builddir]  (root)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
SWMTOOL="$(cd "$(dirname "$0")/.." && pwd)/build/installer/swmtool"

# The ms of the boot clock.
now_ms() {
	awk '{ printf "%d\n", $1 * 1000 }' /proc/uptime
}

# In the namespaces: the server's own net namespace (a sleeper holds it),
# the veth across, the server on ds0, the service on every link, dc0
# brought up after it.  Every file goes in $W; the results as KEY=value
# lines in $W/res.
if [ "${2:-}" = inner ]; then
	W=$3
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
	nsenter -t "$S" -n "$B/dhcp_serve" ds0 ok 3600 30 \
	    > "$W/serve.log" 2>&1 &
	V=$!
	printf '#!/bin/sh\nexit 0\n' > "$W/hook"
	chmod 755 "$W/hook"
	# Void's /etc/sv/dhcpcd/run: its conf, then its line.
	OPTS=
	. "$W/root/etc/sv/dhcpcd/conf"
	# shellcheck disable=SC2086
	dhcpcd -B ${OPTS:--M -q} --nodev -f /dev/null -c "$W/hook" \
	    > "$W/log" 2>&1 &
	D=$!
	sleep 0.5
	t0=$(now_ms)
	ip link set dc0 up
	_a=
	_n=0
	while [ "$_n" -lt 300 ]; do
		_a=$(ip -4 -o addr show dev dc0 | awk '{ print $4 }')
		[ -n "$_a" ] && break
		sleep 0.05
		_n=$((_n + 1))
	done
	t1=$(now_ms)
	echo "MS=$((t1 - t0))" > "$W/res"
	echo "ADDR=$_a" >> "$W/res"
	kill "$D" "$V" "$S" 2> /dev/null
	wait "$D" 2> /dev/null
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=3

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
for _p in unshare nsenter ip dhcpcd awk; do
	command -v "$_p" > /dev/null 2>&1 || skip "no $_p"
done
[ -x "$B/dhcp_serve" ] || skip "dhcp_serve not built"
[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"

W=$(mktemp -d "${TMPDIR:-/tmp}/byoldhcp.XXXXXX")
chmod 755 "$W"
cleanup() {
	trap : INT TERM HUP
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# A byol root as an install leaves it, updated: the conf written.
R="$W/root"
mkdir -p "$W/tree" "$R/etc/sv/swm-wl" "$R/etc/scrotwmos" \
    "$R/usr/lib/scrotwmos"
echo "0.0.2 2026-11-11" > "$W/tree/VERSION"
printf "SWM_USER='marco'\nSWM_KEYBOARD='us'\n" > "$R/etc/sv/swm-wl/run"
printf 'modkey = Mod4\n' > "$R/etc/scrotwmos/swm-wl.conf"
if "$SWMTOOL" fill byol-update "$W/tree" "$R" > "$W/out" 2>&1 &&
    [ -r "$R/etc/sv/dhcpcd/conf" ]; then
	pass "byol-update: /etc/sv/dhcpcd/conf written"
else
	cat "$W/out"
	fail "byol-update: no /etc/sv/dhcpcd/conf"
	mkdir -p "$R/etc/sv/dhcpcd"
	touch "$R/etc/sv/dhcpcd/conf"
fi

timeout 60 unshare --net --mount --fork sh "$0" "$B" inner "$W"
[ -r "$W/res" ] || skip "the namespaces did not run"
grep -q '^SETUP=no' "$W/res" && skip "no veth across the namespaces"
. "$W/res"

if [ "${ADDR:-}" = 10.9.0.50/24 ]; then
	pass "the service: 10.9.0.50/24 on dc0"
else
	sed 's/^/    /' "$W/serve.log" "$W/log" 2>/dev/null | tail -20
	fail "the service: no lease on dc0 (${ADDR:-none})"
fi
if [ -n "${ADDR:-}" ] && [ "${MS:-99999}" -lt 4000 ]; then
	pass "the service: dc0 up to address in ${MS} ms, under 4 s"
else
	fail "the service: dc0 up to address in ${MS:-?} ms, not under 4 s"
fi
tally_done
