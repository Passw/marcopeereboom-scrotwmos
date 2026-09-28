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
# The switch, live, end to end (the trunk's ports,
# uplink, NAT and DNS): real sessions in a real config under the root
# monitor.  A VM with no NIC first, then two switch VMs; the monitor
# starts the net VM's trunk -- swm-vmm -T on the netvm kernel -- once a
# switch port is live, sends it each port, and hands the compositor the
# trunk's bus, which relays the port plan: the trunk's agent brings a
# port's VLAN up on its ADD, with the tag's gateway, and none at boot.
# The uplink: a veth whose one end the monitor moves into a netns of
# its own for the trunk, and whose other end, in a netns of the test's,
# has a DHCP server and a host past it; the net VM holds a lease.  The
# router: each client reaches that host through the net VM's NAT,
# and nothing else -- no gateway, no other client, no LAN -- and a LAN
# host reaches neither gateway nor client through the lease.  The
# resolver: a client's is its gateway, and the net VM sends it on to
# the config's net_dns, over the lease's dead one, a resolver on the
# LAN's side, which answers; a client whose resolv.conf is
# systemd-resolved's link has the gateway's file made where it points.
# The time: the net VM's ntpd asks the config's net_ntp, never the
# lease's server, and dom0 hears the step it took.  A released
# port's DEL goes to the agent, which has PID 1 flush the tag's conntrack
# and whose DROPPED frees the slot.  The trunk killed, the monitor starts
# another and the plan is replayed; stopped, the relay's deadline kills
# it and frees what it held; the monitor gone, so is the trunk.  The
# server hands out a bad lease, which PID 1 refuses, then none, then a
# good one.  Last, a monitor whose stdio is a socket starts its trunk
# with /dev/null there, which the trunk's VMM demands; with no uplink in
# that config, the net VM commits no rules and routes nothing.
#
# Read from the processes and the log, never from counts.  A switch
# client's address is its tag's (the slot + 1): the none VM takes slot 0,
# the two switch VMs slots 1 and 2 (config order), so tags 2 and 3, which
# the monitor's log must say before anything relies on them.  The probe is
# bash's /dev/tcp from the guest, no other tool: a connect refused is a RST
# from the host past the uplink, a round trip through the NAT; a connect
# that times out went nowhere (the net VM's rules drop, and send no ICMP).
#
# usage: sh test_vm_switch.sh <swm-wl>

# Has this pid exited?  kill -0 succeeds on a zombie under loksh, so it
# cannot tell "went on TERM" from "never will"; the kernel's state field
# is shell-independent.  (Same shape as test_vm_session.sh.)
exited() {
	_s=$(sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f1)
	case "$_s" in
	"" | Z)	return 0 ;;
	esac
	return 1
}

# TERM, a bounded wait ($2 tenths of a second), then KILL, then reap.
kill_bounded() {
	[ -n "$1" ] || return 0
	kill "$1" 2>/dev/null || true
	_i=0
	while [ "$_i" -lt "$2" ]; do
		exited "$1" && break
		sleep 0.1
		_i=$((_i + 1))
	done
	kill -9 "$1" 2>/dev/null || true
	wait "$1" 2>/dev/null || true
}

set -u

# The physical path: the monitor walks its tree from /proc/self/exe.
ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"
VMM="$ROOT/build/vmm/swm-vmm"
NO=vmnone
NO_UID=500002
SW=vmsw1
SW_UID=500001
SW2=vmsw2
SW2_UID=500003
TRUNK_UID=499998	# NET_TRUNK_UID, session_uid.h
WIRETEST="$ROOT/build/regress/vm_wire_test"

. "$ROOT/regress/tally.sh"
PLAN=55

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -d "$ROOTFS" ] || skip "no rootfs at $ROOTFS"
[ -e /dev/kvm ] || skip "no /dev/kvm"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
command -v ss > /dev/null 2>&1 || skip "no ss (iproute2)"
command -v setpriv > /dev/null 2>&1 || skip "no setpriv (util-linux)"
cgroup_guard
command -v mkfs.xfs > /dev/null 2>&1 || skip "no mkfs.xfs"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] || skip "no guest-std blob"
# The trunk boots netvm, and the probe needs wtype: either missing is a
# failure here, not a skip.
NETVM=$(awk '$1 == "netvm" { print $4; exit }' "$ROOT/build/kernel/index")
WTYPE="$(command -v wtype 2>/dev/null || true)"

# The plan: 100.64.0.0/10, a /30 an index, host .1, guest .2
# (net_tap_plan); a switch client's index is its tag.
addr() {
	_a=$((0x64400000 + $1 * 4 + $2))
	echo "$((_a >> 24 & 255)).$((_a >> 16 & 255)).$((_a >> 8 & 255)).$((_a & 255))"
}
GW1=$(addr 2 1)
ADDR1=$(addr 2 2)
GW2=$(addr 3 1)
ADDR2=$(addr 3 2)
GW0=$(addr 1 1)		# the socket run's one client, tag 1

# The uplink: a veth.  The monitor takes one end (net_uplink), down,
# with no address and a MAC of ours; the other sits in a netns of its own
# at 10.9.0.1/24, where dhcp_serve hands out 10.9.0.50, with checksums
# filled in (tx off: the VMM hands the net VM a frame as it came, and a
# real NIC's come whole).
UPL="swmu$$a"
UPS="swmu$$b"
UNS="swmups$$"
UPL_MAC=52:54:00:3a:00:01
LEASE=10.9.0.50
DHCPD="$ROOT/build/regress/dhcp_serve"
SRV=""
# A host past the uplink, on the server netns's lo: TEST-NET-2, no
# private range, so a client reaches it only through the net VM's NAT.
NET=198.51.100.1
BULKD="$ROOT/build/regress/bulk_serve"
BULK_BYTES=8388608
BULK=""
# The clients' resolver: the lease names 10.9.0.53 first (dhcp_serve),
# where nothing answers; the config's net_dns names 10.9.0.54, which the
# net VM must take over the lease's, where dns_serve answers any A query
# with the host past the uplink.
DNSD="$ROOT/build/regress/dns_serve"
RESOLVER=10.9.0.54
DNSS=""
# The net VM's time: the config's net_ntp names 10.9.0.124, where
# ntp_serve keeps a clock 181 s ahead -- past the 128 ms the net VM's
# ntpd steps for, and far past any OFFSET dom0 takes.  The lease names
# 10.9.0.123 (dhcp_serve's option 42), where another keeps one 3600 s
# ahead: net_ntp must win, and the step's size says which did.
# The lease's alone has only its unit rows (test_net_dns).
NTPD="$ROOT/build/regress/ntp_serve"
NTPS=10.9.0.123
NTPP=""
NTPC=10.9.0.124
NTPCP=""

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmsw.XXXXXX")
mkdir -p "$ROOT/build/regress"
VOLDIR=$(mktemp -d "$ROOT/build/regress/vmsw.XXXXXX")
CONF="$WORK/swm.conf"
LOG="$WORK/wm.log"
WM_PID=""
MON=""
COMP=""
# Whether pid $1 is still this run's compositor or monitor.
ours() {
	[ -n "$1" ] && sudo -n cat "/proc/$1/cmdline" 2>/dev/null |
	    tr '\0' ' ' | grep -q -- "-f $CONF"
}
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.  sudo relays TERM to the
	# compositor, or to the relay above it (COMP), which does not; the
	# monitor itself only while it is still this run's.
	trap : INT TERM HUP
	ours "$COMP" && sudo -n kill "$COMP" 2>/dev/null
	kill_bounded "$WM_PID" 120
	ours "$MON" && sudo -n kill -9 "$MON" 2>/dev/null
	for _c in "$SW" "$SW2" "$NO" net.trunk; do
		sudo -n rmdir "/sys/fs/cgroup/scrotwm/$_c" 2>/dev/null || true
	done
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
	[ -n "$SRV" ] && sudo -n kill "$SRV" 2>/dev/null
	[ -n "$BULK" ] && sudo -n kill "$BULK" 2>/dev/null
	[ -n "$DNSS" ] && sudo -n kill "$DNSS" 2>/dev/null
	[ -n "$NTPP" ] && sudo -n kill "$NTPP" 2>/dev/null
	[ -n "$NTPCP" ] && sudo -n kill "$NTPCP" 2>/dev/null
	sudo -n ip netns del "$UNS" 2>/dev/null
	sudo -n ip link del "$UPL" 2>/dev/null
	sudo -n umount "$WORK/sw2vol" 2>/dev/null
	rm -rf "$VOLDIR"
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

if [ -z "$NETVM" ] || [ ! -f "$ROOT/build/kernel/$NETVM" ]; then
	fail "no netvm blob: the trunk has no kernel (make kernel)"
	skip_note "no trunk to read" $((PLAN - 1))
	tally_done
fi
# The monitor trusts its tree, and the tree's VMM, only if they and every
# directory above them are root's or the operator's and no group or other
# can write them but a sticky directory (session_tree_file_ok): a
# checkout or a build under umask 002, or under another uid, has no trunk;
# nor has a VMM, or a directory above it, that the trunk's uid cannot run
# or search.
_me=$(id -u)
_gw=""
for _p in "$ROOT/scripts/kernel-verify.sh" "$VMM"; do
	_x=-0
	[ "$_p" = "$VMM" ] && _x=-0001
	_gw="$_gw $(find "$_p" \( -perm /022 -o ! -user 0 ! -user "$_me" \
	    -o ! -perm "$_x" \))"
	_d=$(dirname "$_p")
	while :; do
		_gw="$_gw $(find "$_d" -maxdepth 0 \( -perm /022 ! -perm -1000 \
		    -o ! -user 0 ! -user "$_me" -o ! -perm "$_x" \))"
		[ "$_d" = / ] && break
		_d=$(dirname "$_d")
	done
done
_gw=$(echo $_gw)
if [ -n "$_gw" ]; then
	fail "group- or other-writable, so the monitor starts no trunk:" \
	    $_gw "(chmod go-w)"
	skip_note "no trunk to read" $((PLAN - 1))
	tally_done
fi
if [ -z "$WTYPE" ]; then
	fail "no wtype: the probe cannot be run in a guest"
	skip_note "no probe" $((PLAN - 1))
	tally_done
fi

# The uplink's wire, made fresh -- its end down and bare, or a host agent
# took it and nothing after would mean anything.  0 or 1.
uplink_wire() {
	sudo -n ip netns del "$UNS" 2>/dev/null
	_i=0
	while [ $_i -lt 50 ] && ip link show "$UPL" > /dev/null 2>&1; do
		sleep 0.1
		_i=$((_i + 1))
	done
	command -v ethtool > /dev/null 2>&1 && [ -x "$DHCPD" ] &&
	    [ -x "$BULKD" ] && [ -x "$DNSD" ] && [ -x "$NTPD" ] &&
	    sudo -n ip netns add "$UNS" &&
	    sudo -n ip link add "$UPL" type veth peer name "$UPS" \
	    netns "$UNS" &&
	    sudo -n ip link set "$UPL" address "$UPL_MAC" &&
	    sudo -n ip -n "$UNS" addr add 10.9.0.1/24 dev "$UPS" &&
	    sudo -n ip -n "$UNS" link set "$UPS" up &&
	    sudo -n ip -n "$UNS" link set lo up &&
	    sudo -n ip -n "$UNS" addr add "$NET/32" dev lo &&
	    sudo -n ip -n "$UNS" addr add "$RESOLVER/32" dev lo &&
	    sudo -n ip -n "$UNS" addr add "$NTPS/32" dev lo &&
	    sudo -n ip -n "$UNS" addr add "$NTPC/32" dev lo &&
	    sudo -n ip netns exec "$UNS" ethtool -K "$UPS" tx off tso off \
	    gso off > /dev/null &&
	    ! ip -o link show "$UPL" | grep -q "[<,]UP[,>]" &&
	    [ -z "$(ip -o addr show dev "$UPL")" ]
}
if ! uplink_wire; then
	fail "the uplink's wire: no ethtool, dhcp_serve, bulk_serve, dns_serve" \
	    "or ntp_serve" \
	    "(make check-vm builds them), no veth, or its end in use"
	skip_note "no uplink" $((PLAN - 1))
	tally_done
fi
# In the uplink's server netns.
upns() {
	sudo -n ip netns exec "$UNS" "$@"
}
# dhcp_serve in mode $1 for the run, its sudo's pid in SRV; the last gone.
srv_start() {
	srv_stop
	sudo -n ip netns exec "$UNS" "$DHCPD" "$UPS" "$1" 3600 3600 \
	    > "$WORK/srv.log" 2>&1 &
	SRV=$!
	_i=0
	while [ $_i -lt 50 ] && ! grep -q "up on" "$WORK/srv.log"; do
		sleep 0.1
		_i=$((_i + 1))
	done
}
srv_stop() {
	[ -n "$SRV" ] || return 0
	sudo -n kill "$SRV" 2>/dev/null
	wait "$SRV" 2>/dev/null
	SRV=""
}
# The lease is the net VM's, there: after a flush of the server's
# neighbours, one datagram to it (which the net VM's rules drop, as they
# drop anything new from the LAN) is ARP's question, and the answer comes
# with the link's own MAC.  With the net VM stopped, no answer.
lease_present() {
	upns ip neigh flush all > /dev/null 2>&1
	upns bash -c "echo > /dev/udp/$LEASE/9" 2> /dev/null
	sleep 1
	upns ip neigh show "$LEASE" | grep -q "lladdr $UPL_MAC .*REACHABLE"
}
srv_start ok
sudo -n ip netns exec "$UNS" "$BULKD" "$NET" 7000 "$BULK_BYTES" 3600 \
    > "$WORK/bulk.log" 2>&1 &
BULK=$!
sudo -n ip netns exec "$UNS" "$DNSD" "$RESOLVER" "$NET" 3600 \
    > "$WORK/dns.log" 2>&1 &
DNSS=$!
sudo -n ip netns exec "$UNS" "$NTPD" "$NTPS" 3600 7200 \
    > "$WORK/ntp.log" 2>&1 &
NTPP=$!
sudo -n ip netns exec "$UNS" "$NTPD" "$NTPC" 181 7200 \
    > "$WORK/ntpc.log" 2>&1 &
NTPCP=$!

# The second switch client's resolv.conf made systemd-resolved's link,
# which dangles until its PID 1 makes the gateway's file where it points
# (resolv_bind).  The volume is fresh -- no guest has written it -- so
# the host may mount it this once.
stub_link() {
	mkdir -p "$WORK/sw2vol" && sudo -n mount -o loop,nodev,nosuid,noexec \
	    "$1" "$WORK/sw2vol" || return 1
	sudo -n ln -sfn ../run/systemd/resolve/stub-resolv.conf \
	    "$WORK/sw2vol/etc/resolv.conf"
	_r=$?
	sudo -n umount "$WORK/sw2vol" || return 1
	return $_r
}

# One volume a VM, owned by its session uid.
for _v in "$NO:$NO_UID" "$SW:$SW_UID" "$SW2:$SW2_UID"; do
	_d="$VOLDIR/${_v%%:*}.img"
	if ! sudo -n sh "$ROOT/scripts/mkvolume.sh" "$ROOTFS" "$_d" 2G \
	    > "$WORK/vol.log" 2>&1; then
		sed 's/^/    /' "$WORK/vol.log"
		skip_note "the volume tool failed" "$PLAN"
		tally_done
	fi
	if [ "${_v%%:*}" = "$SW2" ] && ! stub_link "$_d"; then
		skip_note "the second client's resolv.conf not made a link" \
		    "$PLAN"
		tally_done
	fi
	sudo -n chown "${_v#*:}:${_v#*:}" "$_d"
	sudo -n chmod 600 "$_d"
done
chmod 0755 "$VOLDIR"

# Four programs, each bash -c '<body>' with no single quote in the body
# (the config's argsep takes a single-quoted span whole), each under
# BUS_SPAWN_CMD_MAX, 256 bytes, each run in the session of the workspace
# shown.  R is a refusal (a RST), T<code> anything else.  Each probe's
# first answer is its positive: nat, a connect to the host past the
# uplink, a RST through the net VM's NAT; a dead path would read T there,
# so a T after it means the firewall, not the wire.  The probe
# (MOD+Shift+p, the first client): nat; its gateway, the second client's
# address, the second client's gateway, the LAN's server -- each T124.  Its mirror (MOD+Shift+q, the second client): nat;
# its gateway and the first client's address.  The timing (MOD+Shift+r,
# the first client): 1000 connects to the host past the uplink, each
# timed -- a SYN and its RST, the round trip over the trunk, the switch,
# the net VM's NAT and the uplink -- as min, avg, p99 and max,
# microseconds, for the record.  The bulk (MOD+Shift+u, the first
# client): the bytes bulk_serve sends it, counted.
R_FN='r(){ m=$(timeout $2 bash -c "exec 3<>/dev/tcp/$1/9" 2>&1);c=$?;[[ $m == *refused ]]&&echo R||echo T$c;}'
PROBE_BODY="$R_FN;"'echo swmprobe nat=$(r @NET@ 9) gw=$(r @GW1@ 3) x=$(r @ADDR2@ 3) wh=$(r @GW2@ 3) lan=$(r 10.9.0.1 3)'
PROBE2_BODY="$R_FN;"'echo swmprob2 nat=$(r @NET@ 9) gw=$(r @GW2@ 3) x=$(r @ADDR1@ 3)'
BULK_BODY='exec 3<>/dev/tcp/@NET@/7000;echo swmbulk $(wc -c <&3)'
DNS_BODY='getent ahostsv4 x.test|{ read a b;echo swmdns $a $(head -1 /etc/resolv.conf);}'
PROBE0_BODY="$R_FN;"'for i in 1 2 3;do g=$(r @GW0@ 5);[ $g = R ]&&break;done;echo swmprob0 gw=$g nat=$(r @NET@ 5)'
RTT_BODY='for i in {1..1000};do t=$EPOCHREALTIME;{ : 3<>/dev/tcp/@NET@/9;} 2>/dev/null;echo $((${EPOCHREALTIME/./}-${t/./}));done|sort -n|awk "{a[NR]=\$1;s+=\$1}END{print \"swmrtt\",a[1],int(s/NR),a[990],a[NR]}"'
subst() {
	echo "$1" | sed -e "s/@GW1@/$GW1/g" -e "s/@GW2@/$GW2/g" \
	    -e "s/@NET@/$NET/g" -e "s/@GW0@/$GW0/g" \
	    -e "s/@ADDR1@/$ADDR1/g" -e "s/@ADDR2@/$ADDR2/g"
}
PROBE_BODY=$(subst "$PROBE_BODY")
PROBE2_BODY=$(subst "$PROBE2_BODY")
RTT_BODY=$(subst "$RTT_BODY")
BULK_BODY=$(subst "$BULK_BODY")
PROBE0_BODY=$(subst "$PROBE0_BODY")

{
	printf 'bar_enabled\t\t= 0\n'
	printf 'modkey\t\t\t= Mod4\n'
	printf 'wayland_output_width\t= 1024\n'
	printf 'wayland_output_height\t= 768\n'
	# SW2 is nat: with a net VM and an uplink it takes the switch.
	for _v in "$NO:none:$NO_UID" "$SW:switch:$SW_UID" \
	    "$SW2:nat:$SW2_UID"; do
		_n=${_v%%:*}
		_r=${_v#*:}
		printf 'session_isolation[%s]\t= vm\n' "$_n"
		printf 'session_daemon[%s]\t= %s\n' "$_n" "$VMM"
		printf 'session_kernel[%s]\t= %s\n' "$_n" "$BLOBFILE"
		printf 'session_disk[%s]\t= %s\n' "$_n" "$VOLDIR/$_n.img"
		printf 'session_net[%s]\t= %s\n' "$_n" "${_r%%:*}"
		printf 'session_uid[%s]\t= %s\n' "$_n" "${_r#*:}"
	done
	printf 'workspace_session[1]\t= %s\n' "$SW"
	printf 'workspace_session[2]\t= %s\n' "$NO"
	printf 'workspace_session[3]\t= %s\n' "$SW2"
	printf 'session_default\t\t= %s\n' "$SW"
	printf "program[probe]\t\t= bash -c '%s'\n" "$PROBE_BODY"
	printf 'bind[probe]\t\t= MOD+Shift+p\n'
	printf "program[probe2]\t\t= bash -c '%s'\n" "$PROBE2_BODY"
	printf 'bind[probe2]\t\t= MOD+Shift+q\n'
	printf "program[rtt]\t\t= bash -c '%s'\n" "$RTT_BODY"
	printf 'bind[rtt]\t\t= MOD+Shift+r\n'
	printf "program[bulk]\t\t= bash -c '%s'\n" "$BULK_BODY"
	printf 'bind[bulk]\t\t= MOD+Shift+u\n'
	printf "program[dnsprobe]\t= bash -c '%s'\n" "$DNS_BODY"
	printf 'bind[dnsprobe]\t\t= MOD+Shift+d\n'
	printf 'net_uplink\t\t= %s\n' "$UPL"
	printf 'net_dns\t\t\t= %s\n' "$RESOLVER"
	printf 'net_ntp\t\t\t= %s\n' "$NTPC"
} > "$CONF"
# The monitor takes net_uplink only from a file no group or other can
# write (net_uplink_allowed); under umask 002 this one would be.
chmod go-w "$CONF"

unset LD_PRELOAD

sudo -n env WLR_BACKENDS=headless WLR_RENDERER=pixman \
    XDG_RUNTIME_DIR="$WORK" "$SWM_WL" -f "$CONF" > "$LOG" 2>&1 &
WM_PID=$!
_i=0
while [ $_i -lt 600 ]; do
	grep -q 'Running on Wayland display' "$LOG" 2>/dev/null && break
	exited "$WM_PID" && break
	sleep 0.1
	_i=$((_i + 1))
done
if ! grep -q 'Running on Wayland display' "$LOG" 2>/dev/null; then
	tail -5 "$LOG" | sed 's/^/    /'
	fail "the compositor did not start on the switch config"
	skip_note "no compositor to read" $((PLAN - 1))
	tally_done
fi
SOCK=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)

# A dev run's monitor -- sudo's child -- is not the box's clock: it
# says so once, and holds CAP_SYS_TIME (bit 25) in none of its sets.
_i=0
while [ $_i -lt 50 ] && ! grep -q 'time: a dev run' "$LOG"; do
	sleep 0.1
	_i=$((_i + 1))
done
_mon=$(ps -o pid= --ppid "$WM_PID" 2>/dev/null | head -1 | tr -d ' ')
_caps=$(sudo -n grep -E '^Cap(Inh|Prm|Eff|Bnd):' "/proc/$_mon/status" \
    2>/dev/null)
_held=0
for _c in $(printf '%s\n' "$_caps" | awk '{ print $2 }'); do
	[ $((0x$_c & 0x2000000)) -eq 0 ] || _held=1
done
if [ "$(grep -c 'time: a dev run: records judged and logged, none applied' \
    "$LOG")" = 1 ] && [ "$(printf '%s\n' "$_caps" | grep -c .)" = 4 ] &&
    [ $_held = 0 ]; then
	pass "a dev run's monitor applies no time, and holds no CAP_SYS_TIME"
else
	printf '%s\n' "$_caps" | sed 's/^/    /'
	grep "time: " "$LOG" | head -3 | sed 's/^/    /'
	fail "a dev run's monitor: no 'a dev run' line, or CAP_SYS_TIME held"
fi

# The pid a session launched as, from the compositor's log; '' if none.
launched() {
	sed -n "s/^.*session $1: launched (pid \([0-9]*\), bus fd.*$/\1/p" \
	    "$LOG" | head -1
}
# Wait for a session to launch or fail, two minutes; 0 launched.
wait_launch() {
	_i=0
	while [ $_i -lt 600 ]; do
		[ -n "$(launched "$1")" ] && return 0
		grep -q "session $1: launch failed" "$LOG" 2>/dev/null &&
		    return 1
		sleep 0.2
		_i=$((_i + 1))
	done
	return 1
}
# Wait $2 tenths of a second for the log's count of $1 to pass $3.
wait_count() {
	_i=0
	while [ $_i -lt "$2" ]; do
		[ "$(grep -ac "$1" "$LOG")" -gt "$3" ] && return 0
		sleep 0.1
		_i=$((_i + 1))
	done
	return 1
}
# Wait, ten seconds, for a session's cgroup to go.
wait_released() {
	_i=0
	while [ $_i -lt 100 ]; do
		sudo -n test -d "/sys/fs/cgroup/scrotwm/$1" || return 0
		sleep 0.1
		_i=$((_i + 1))
	done
	return 1
}
ppid() {
	sudo -n awk '/^PPid:/ { print $2 }' "/proc/$1/status" 2>/dev/null
}
# socket inodes a process holds, one a line.
sockets() {
	sudo -n ls -l "/proc/$1/fd" 2>/dev/null |
	    sed -n 's/.*socket:\[\([0-9]*\)\].*/\1/p'
}
# The processes that hold socket inode $1, space-separated, sorted, once.
holders() {
	sudo -n find /proc/[0-9]*/fd -lname "socket:\[$1\]" 2>/dev/null |
	    cut -d/ -f3 | sort -u | tr '\n' ' '
}
# Two pids as holders() prints them.
pair() {
	printf '%s\n%s\n' "$1" "$2" | sort -u | tr '\n' ' '
}
# A process's argument after $2 in its argv.
argafter() {
	sudo -n cat "/proc/$1/cmdline" 2>/dev/null | tr '\0' '\n' |
	    awk -v o="$2" 'p { print; exit } $0 == o { p = 1 }'
}
# The inode of fd $2 of pid $1; a unix socket's peer's inode.
fdino() {
	sudo -n readlink "/proc/$1/fd/$2" 2>/dev/null |
	    sed -n 's/^socket:\[\([0-9]*\)\]$/\1/p'
}
peerof() {
	sudo -n ss -xan | awk -v ino="$1" '$6 == ino { print $8 }'
}
# The trunk's pid, the last "trunk: started" line's.
trunk_pid() {
	sed -n 's/^.*trunk: started (pid \([0-9]*\)).*$/\1/p' "$LOG" | tail -1
}
# Show workspace $1, run key $2's program there, and wait a minute for a
# new line $3 from that workspace's session $4: a program run anywhere
# else is not counted, so a switch the compositor had not taken yet is a
# failure with its evidence, not a pass.
run_in_client() {
	_pat="\[compositor $4\] .*$3"
	_c=$(grep -ac "$_pat" "$LOG")
	env XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
	    "$WTYPE" -M logo -k "$1" -m logo 2>>"$LOG" || true
	sleep 0.5
	env XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
	    "$WTYPE" -M logo -M shift -k "$2" -m shift -m logo 2>>"$LOG" || true
	wait_count "$_pat" 600 "$_c"
}
# The last line of pattern $1 from session $2.
last_line() {
	grep -a "\[compositor $2\] .*$1" "$LOG" | tail -1
}
# Whether pid $1 runs as uid and gid $2, all of real, effective, saved
# and fs: then a process of that uid and gid passes ptrace's id check,
# and only "not dumpable" can refuse it.
ids_are() {
	[ "$(sudo -n awk '/^(Uid|Gid):/ { print $2, $3, $4, $5 }' \
	    "/proc/$1/status" 2>/dev/null | tr '\n' ' ')" = \
	    "$2 $2 $2 $2 $2 $2 $2 $2 " ]
}
# Whether uid and gid $2 can read pid $1's environ.
uid_reads() {
	sudo -n setpriv --reuid "$2" --regid "$2" --clear-groups \
	    cat "/proc/$1/environ" > /dev/null 2>&1
}
# The control: uid and gid $1 can read a dumpable process of its own, a
# sleep it starts and then kills by its pid.
peer_reads() {
	sudo -n setpriv --reuid "$1" --regid "$1" --clear-groups sh -c \
	    'sleep 30 & p=$!; cat /proc/$p/environ > /dev/null; r=$?;
	    kill $p; exit $r' 2>/dev/null
}
# The processes running as uid $1, space-separated.
uid_procs() {
	ps -e -o uid= -o pid= | awk -v u="$1" '$1 == u { print $2 }' |
	    tr '\n' ' '
}
# The compositor: the monitor's child that is swm-wl, not a VMM.
compositor() {
	ps -o pid=,comm= --ppid "$MON" | awk '$2 == "swm-wl" { print $1; exit }'
}
# Milliseconds since $1 (date +%s%N).
since_ms() {
	echo $(( ($(date +%s%N) - $1) / 1000000 ))
}

for _s in "$NO" "$SW" "$SW2"; do
	if ! wait_launch "$_s"; then
		grep "session $_s\|6.16" "$LOG" | tail -3 | sed 's/^/    /'
		fail "$_s did not launch"
		skip_note "no sessions to read" $((PLAN - 2))
		tally_done
	fi
done
VPID=$(launched "$SW")
V2PID=$(launched "$SW2")
MON=$(ppid "$VPID")
if [ -z "$MON" ] || [ "$(sudo -n cat "/proc/$MON/comm")" != swm-wl ] ||
    [ "$(ppid "$MON")" != "$WM_PID" ]; then
	fail "no monitor behind the switch VM"
	skip_note "no monitor" $((PLAN - 2))
	tally_done
fi

# The tags: the slot + 1, in the monitor's own words.
if grep -q "session $SW: net port tag 2, guest $ADDR1" "$LOG" &&
    grep -q "session $SW2: net port tag 3, guest $ADDR2" "$LOG" &&
    ! grep -q "session $NO: net port" "$LOG"; then
	pass "the switch clients take tags 2 and 3 and the tags' addresses"
else
	grep "net port" "$LOG" | sed 's/^/    /'
	fail "the tags or their addresses are not the slots'"
fi

# The trunk starts once, and only after a switch port is live.
_i=0
while [ $_i -lt 300 ] && [ -z "$(trunk_pid)" ]; do
	sleep 0.1
	_i=$((_i + 1))
done
TSTART=$(date +%s%N)
TPID=$(trunk_pid)
# The monitor's own lines, one process's order: the port, then the trunk.
_ln_sw=$(grep -n "session $SW: net port tag" "$LOG" | head -1 | cut -d: -f1)
_ln_tr=$(grep -n "trunk: started" "$LOG" | head -1 | cut -d: -f1)
if [ -n "$TPID" ] && [ -n "$_ln_sw" ] && [ -n "$_ln_tr" ] &&
    [ "$_ln_tr" -gt "$_ln_sw" ] &&
    [ "$(grep -c 'trunk: started' "$LOG")" = 1 ]; then
	pass "the monitor starts one trunk, after the first switch port"
else
	grep "trunk:\|launched" "$LOG" | sed 's/^/    /'
	fail "no trunk, or it started before a switch port, or twice"
fi

# The trunk: the monitor's child, swm-vmm -T, its own uid, its bus,
# no NIC, no user.
_argv=" $(sudo -n cat "/proc/$TPID/cmdline" 2>/dev/null | tr '\0' ' ')"
_uid=$(sudo -n awk '/^Uid:/ { print $2, $3, $4, $5 }' "/proc/$TPID/status")
if [ "$(ppid "$TPID")" = "$MON" ] &&
    [ "$(sudo -n cat "/proc/$TPID/comm")" = swm-vmm ] &&
    [ "$_uid" = "$TRUNK_UID $TRUNK_UID $TRUNK_UID $TRUNK_UID" ] &&
    echo "$_argv" | grep -q -- ' -T ' && echo "$_argv" | grep -q -- ' -f ' &&
    ! echo "$_argv" | grep -q -- ' -n \| -N \| -u '; then
	pass "the trunk: the monitor's child, -T, -f, uid $TRUNK_UID"
else
	echo "    argv:$_argv"
	echo "    uid: $_uid ppid: $(ppid "$TPID")"
	fail "the trunk is not what the monitor should start"
fi

# The relay says the trunk is ready, and the agent brings up the live
# tags, 2 and 3, and no other: no port at boot.
ups() {
	sed -n 's/.*net: eth0\.\([0-9]*\) up.*/\1/p' | sort -nu | tr '\n' ' '
}
if wait_count 'trunk: ready, generation' 900 0 &&
    wait_count 'net: eth0.2 up' 300 0 && wait_count 'net: eth0.3 up' 300 0 &&
    [ "$(ups < "$LOG")" = "2 3 " ]; then
	pass "the trunk ready; the agent brings up tags 2 and 3 alone"
	echo "    measured: trunk start to both ports up" \
	    "$(since_ms "$TSTART") ms (polled every 100 ms)"
else
	grep -a "net:\|trunk" "$LOG" | tail -8 | sed 's/^/    /'
	fail "no READY, or the agent's ports are not the live ones"
fi

# Each client's ip= is its tag's plan, and its kernel took it.
_n=$(argafter "$VPID" -N)
if [ "$_n" = "$ADDR1::$GW1:255.255.255.252:::off:$GW1" ] &&
    grep -aq "ipaddr=$ADDR1," "$LOG"; then
	pass "the first client boots at its tag's address, gateway $GW1"
else
	echo "    -N $_n"
	fail "the first client's ip= is not its tag's"
fi
_n=$(argafter "$V2PID" -N)
if [ "$_n" = "$ADDR2::$GW2:255.255.255.252:::off:$GW2" ] &&
    grep -aq "ipaddr=$ADDR2," "$LOG"; then
	pass "the second client boots at its tag's address, gateway $GW2"
else
	echo "    -N $_n"
	fail "the second client's ip= is not its tag's"
fi

# Each port's switch end: the monitor and the trunk, no one else.
PEER1=$(peerof "$(fdino "$VPID" "$(argafter "$VPID" -n)")")
PEER2=$(peerof "$(fdino "$V2PID" "$(argafter "$V2PID" -n)")")
if [ -n "$PEER1" ] && [ -n "$PEER2" ] &&
    [ "$(holders "$PEER1")" = "$(pair "$MON" "$TPID")" ] &&
    [ "$(holders "$PEER2")" = "$(pair "$MON" "$TPID")" ]; then
	pass "each port's switch end: the monitor and the trunk, no other"
else
	echo "    $PEER1: $(holders "$PEER1") $PEER2: $(holders "$PEER2")"
	fail "a port's switch end is held by a process it should not be"
fi

# The control pair: the trunk's end the trunk's alone, the monitor's
# end the monitor's alone; and the trunk holds five sockets: its
# control end, its bus, the two ports and its uplink.
UINO=$(fdino "$TPID" "$(argafter "$TPID" -L)")
CTLV=$(fdino "$TPID" "$(argafter "$TPID" -T)")
CTLM=$(peerof "$CTLV")
BUSV=$(fdino "$TPID" "$(argafter "$TPID" -f)")
BUSC=$(peerof "$BUSV")
_ts=$(sockets "$TPID" | sort | tr '\n' ' ')
_want=$(printf '%s\n%s\n%s\n%s\n%s\n' "$CTLV" "$BUSV" "$PEER1" "$PEER2" \
    "$UINO" | sort | tr '\n' ' ')
if [ -n "$CTLV" ] && [ -n "$CTLM" ] &&
    [ "$(holders "$CTLV")" = "$TPID " ] &&
    [ "$(holders "$CTLM")" = "$MON " ] && [ "$_ts" = "$_want" ]; then
	pass "the control pair, one end a process; the trunk's sockets"
else
	echo "    trunk end $CTLV: $(holders "$CTLV")"
	echo "    monitor end $CTLM: $(holders "$CTLM")"
	echo "    trunk holds: $_ts want: $_want"
	fail "a control end is shared, or the trunk holds another socket"
fi

# The trunk's bus: its end the trunk's alone, the compositor's end the
# compositor's alone -- the monitor handed it over and kept no copy.
COMP_PID=$(compositor)
if [ -n "$BUSV" ] && [ -n "$BUSC" ] && [ -n "$COMP_PID" ] &&
    [ "$(holders "$BUSV")" = "$TPID " ] &&
    [ "$(holders "$BUSC")" = "$COMP_PID " ]; then
	pass "the trunk's bus: the compositor's end its alone, no copy"
else
	echo "    trunk end $BUSV: $(holders "$BUSV")" \
	    "compositor end $BUSC: $(holders "$BUSC") compositor $COMP_PID"
	fail "the trunk's bus is held by a process it should not be"
fi

# Not dumpable: a process of the trunk's ids, or of a client's, can
# neither ptrace nor read its VMM, though it can read a process of its
# own that is dumpable.
if [ -n "$TPID" ] && [ -n "$VPID" ] && ids_are "$TPID" "$TRUNK_UID" &&
    ids_are "$VPID" "$SW_UID" && peer_reads "$TRUNK_UID" &&
    peer_reads "$SW_UID" && ! uid_reads "$TPID" "$TRUNK_UID" &&
    ! uid_reads "$VPID" "$SW_UID"; then
	pass "the trunk and a client VMM are not dumpable"
else
	echo "    ids: trunk $(ids_are "$TPID" "$TRUNK_UID" && echo ok ||
	    echo other) client $(ids_are "$VPID" "$SW_UID" && echo ok ||
	    echo other); a peer of each read: $(peer_reads "$TRUNK_UID" &&
	    echo yes || echo no) $(peer_reads "$SW_UID" && echo yes ||
	    echo no); the VMM read: $(uid_reads "$TPID" "$TRUNK_UID" &&
	    echo yes || echo no) $(uid_reads "$VPID" "$SW_UID" && echo yes ||
	    echo no)"
	fail "a VMM is dumpable, or the proof has no footing"
fi

# The probe, in the first client, once the net VM holds its lease: the
# NAT is the path out, and the path the probe's T rows stand on.
wait_count "net: dhcp: .* $LEASE/24, router 10.9.0.1" 600 0 || true
if run_in_client 1 p 'swmprobe nat=[RT]' "$SW"; then
	_pl=$(last_line 'swmprobe nat=[RT]' "$SW")
	if echo "$_pl" | grep -q "nat=R "; then
		pass "the first client reaches the host past the uplink (NAT)"
	else
		echo "    $_pl"
		fail "the first client does not reach past the uplink"
	fi
	if echo "$_pl" | grep -q "gw=T124 .*wh=T124 "; then
		pass "the net VM answers a client at no gateway, its own or another's"
	else
		echo "    $_pl"
		fail "a gateway answered the first client, or failed otherwise"
	fi
	if echo "$_pl" | grep -q "x=T124 "; then
		pass "the first client does not reach the second"
	else
		echo "    $_pl"
		fail "the first client reached the second, or failed otherwise"
	fi
	if echo "$_pl" | grep -q "lan=T124$"; then
		pass "the first client does not reach the LAN's server (RFC 1918)"
	else
		echo "    $_pl"
		fail "the first client reached the LAN, or failed otherwise"
	fi
else
	grep -a "spawn\|swmprobe" "$LOG" | tail -3 | sed 's/^/    /'
	fail "the probe never ran in the first client"
	skip_note "no probe line" 3
fi

# A MAC a port: each client's is its planned address behind 02:00, the
# trunk's its own -- as each VMM says it gave its guest.
mac_of() {
	echo "$1" | awk -F. '{ printf "02:00:%02x:%02x:%02x:%02x", $1, $2, $3, $4 }'
}
if grep -aq "net: mac $(mac_of "$ADDR1")$" "$LOG" &&
    grep -aq "net: mac $(mac_of "$ADDR2")$" "$LOG" &&
    grep -aq "net: mac 02:00:00:00:00:01$" "$LOG"; then
	pass "each client's MAC is its plan's; the trunk's its own"
else
	grep -a "net: mac" "$LOG" | sed 's/^/    /'
	fail "a client's MAC is not its plan's"
fi

# Its mirror, in the second client: the positive control -- the
# second client is up and reaches past the uplink, so the first's
# x=T124 is the firewall's doing, not a dead peer -- and the second
# reaches neither its gateway nor the first.
if run_in_client 3 q 'swmprob2 nat=[RT]' "$SW2"; then
	_pl=$(last_line 'swmprob2 nat=[RT]' "$SW2")
	if echo "$_pl" | grep -q "nat=R "; then
		pass "the second client reaches the host past the uplink (NAT)"
	else
		echo "    $_pl"
		fail "the second client does not reach past the uplink"
	fi
	if echo "$_pl" | grep -q "gw=T124 x=T124$"; then
		pass "the second client reaches neither its gateway nor the first"
	else
		echo "    $_pl"
		fail "the second client reached its gateway or the first"
	fi
else
	grep -a "spawn\|swmprob2" "$LOG" | tail -3 | sed 's/^/    /'
	fail "the probe never ran in the second client"
	skip_note "no probe line" 1
fi

# For the record: the round trip, and what the trunk costs.
if run_in_client 1 r 'swmrtt [0-9]' "$SW"; then
	echo "    measured: 1000 connects past the uplink, us min avg p99 max:" \
	    "$(last_line 'swmrtt [0-9]' "$SW" | sed 's/.*swmrtt //')"
fi
echo "    measured: trunk memory.peak" \
    "$(sudo -n cat /sys/fs/cgroup/scrotwm/net.trunk/memory.peak 2>/dev/null)" \
    "bytes, $(sudo -n awk '/^VmRSS:/ { print $2, $3 }' "/proc/$TPID/status")" \
    "resident"

# The role word: the trunk's guest was told, a client's was not.
if grep -a "cmdline: " "$LOG" | grep -q "swm_net=trunk" &&
    [ "$(grep -a "cmdline: " "$LOG" | grep -c "swm_net=")" = 1 ]; then
	pass "only the trunk's command line carries swm_net=trunk"
else
	grep -a "cmdline: " "$LOG" | sed 's/^/    /'
	fail "the role word is missing, or on a client"
fi

# The uplink.  The monitor moved its link out of the host's netns
# and made its socket there; the net VM holds a lease on it; the lease is
# present on the LAN with the link's own MAC, and it is the net VM that
# answers ARP -- stopped, it is silent; a client counts 8 MiB from the
# host past the uplink, full-size frames through the NAT, which that host
# sees come from the lease; a LAN host that routes through the lease
# reaches no gateway and no client; the socket is the monitor's and the
# trunk's alone.
if grep -aq "monitor: uplink $UPL, in a netns of its own" "$LOG" &&
    ! ip link show "$UPL" > /dev/null 2>&1; then
	pass "the uplink's link left the host's netns for one of its own"
else
	grep -a "uplink" "$LOG" | sed 's/^/    /'
	fail "the uplink's link is still in the host's netns"
fi
if wait_count "net: dhcp: .* $LEASE/24, router 10.9.0.1" 600 0; then
	pass "the net VM holds a lease on its uplink from the LAN's server"
else
	grep -a "dhcp" "$LOG" | tail -5 | sed 's/^/    /'
	sed 's/^/    /' "$WORK/srv.log"
	fail "the net VM holds no lease on its uplink"
fi
if lease_present; then
	pass "the lease is present on the LAN with the link's own MAC"
else
	upns ip neigh show | sed 's/^/    /'
	fail "the lease is not present, or not with the link's MAC"
fi
sudo -n kill -STOP "$TPID" 2>/dev/null
lease_present && _up=yes || _up=no
sudo -n kill -CONT "$TPID" 2>/dev/null
if [ "$_up" = no ] && lease_present; then
	pass "the trunk stopped, the lease is silent: the net VM answers"
else
	echo "    stopped: answered $_up"
	fail "the lease answers without the net VM, or not after it"
fi
_sent=$(grep -c "^bulk_serve: $LEASE sent $BULK_BYTES$" "$WORK/bulk.log")
if run_in_client 1 u 'swmbulk [0-9]' "$SW" &&
    last_line 'swmbulk [0-9]' "$SW" | grep -q "swmbulk $BULK_BYTES$" &&
    [ "$(grep -c "^bulk_serve: $LEASE sent $BULK_BYTES$" \
    "$WORK/bulk.log")" -gt "$_sent" ]; then
	pass "8 MiB past the uplink counted exactly; its host saw the lease"
else
	last_line 'swmbulk' "$SW" | sed 's/^/    /'
	tail -2 "$WORK/bulk.log" | sed 's/^/    /'
	fail "the bulk fell short, or its host saw another source"
fi
# The clients' resolver: the config's net_dns, over the lease's --
# the monitor hands it to the trunk's VMM, which puts it on the net VM's
# command line -- and the client's resolv.conf is its gateway.
if wait_count "net: dns: clients to $RESOLVER (net_dns)" 100 0 &&
    grep -a "cmdline: " "$LOG" | grep "swm_net=trunk" |
    grep -q "swm_dns=$RESOLVER" &&
    grep -aqF "resolv: $GW1: bound" "$LOG"; then
	pass "net_dns reaches the net VM, over the lease's; a client's is its gateway"
else
	grep -a "net: dns\|resolv:\|swm_dns" "$LOG" | tail -4 | sed 's/^/    /'
	fail "net_dns did not reach the net VM, or the client's is not its gateway"
fi
if run_in_client 1 d 'swmdns [0-9]' "$SW" &&
    last_line 'swmdns [0-9]' "$SW" |
    grep -q "swmdns $NET nameserver $GW1\$" &&
    grep -q "^dns_serve: $LEASE type 1\$" "$WORK/dns.log"; then
	pass "a client resolves through its gateway; the LAN's resolver saw the lease"
else
	last_line 'swmdns' "$SW" | sed 's/^/    /'
	tail -3 "$WORK/dns.log" | sed 's/^/    /'
	fail "a client did not resolve through its gateway"
fi
# The second client's resolv.conf is that link: its PID 1 made the
# gateway's file where the link points, and the client resolves there.
if grep -aqF "resolv: $GW2: made" "$LOG" &&
    run_in_client 3 d 'swmdns [0-9]' "$SW2" &&
    last_line 'swmdns [0-9]' "$SW2" |
    grep -q "swmdns $NET nameserver $GW2\$"; then
	pass "a client's resolv.conf a link: its gateway's file made where it points"
else
	grep -a "resolv:" "$LOG" | tail -3 | sed 's/^/    /'
	last_line 'swmdns' "$SW2" | sed 's/^/    /'
	fail "a linked resolv.conf: no file made, or the client did not resolve"
fi
upns ip route add 100.64.0.0/10 via "$LEASE" > /dev/null 2>&1
_g=$(upns timeout 3 bash -c "exec 3<>/dev/tcp/$GW1/9" 2>&1; echo "rc=$?")
_c=$(upns timeout 3 bash -c "exec 3<>/dev/tcp/$ADDR1/9" 2>&1; echo "rc=$?")
upns ip route del 100.64.0.0/10 > /dev/null 2>&1
if echo "$_g" | grep -q "^rc=124$" && echo "$_c" | grep -q "^rc=124$" &&
    lease_present; then
	pass "a LAN host routing through the lease reaches no gateway, no client"
else
	echo "    gateway: $_g client: $_c"
	fail "a LAN host reached a gateway or a client through the lease"
fi
if [ -n "$UINO" ] && [ "$(holders "$UINO")" = "$(pair "$MON" "$TPID")" ]
then
	pass "the uplink's socket: the monitor's and the trunk's alone"
else
	echo "    -L inode $UINO: $(holders "$UINO")"
	fail "the uplink's socket is held by another, or the trunk has none"
fi

# The net VM's conntrack table at its full count: 57344
# entries (NET_NAT_CT_NEED) of some 384 bytes, NET_NAT_CAP tuples of 96
# in each of 32 clients' counts, 16384 buckets of 8 -- in half the
# memory its PID 1 says it has, or a full table starves the net VM
# itself; and the table PID 1 wrote is that size, TIME_WAIT at most 30 s
# (net_nat_ct_size).
_ml=$(grep -a "net: memory available [0-9]* kB" "$LOG" | head -1)
_kb=$(echo "$_ml" | sed -n 's/.*available \([0-9]*\) kB.*/\1/p')
_mx=$(echo "$_ml" | sed -n 's/.*conntrack max \([0-9]*\),.*/\1/p')
_bk=$(echo "$_ml" | sed -n 's/.*buckets \([0-9]*\),.*/\1/p')
_tw=$(echo "$_ml" | sed -n 's/.*time_wait \([0-9]*\).*/\1/p')
_need=$(( (57344 * 384 + 32 * 1024 * 96 + 16384 * 8) / 1024 ))
if [ -n "$_kb" ] && [ $((_kb / 2)) -ge "$_need" ] &&
    [ "${_mx:-0}" -ge 57344 ] && [ "$_bk" = 16384 ] &&
    [ "${_tw:-999}" -le 30 ]; then
	pass "the net VM's full conntrack table fits in half its free memory"
	echo "    measured: $_need kB of $_kb kB available"
else
	grep -a "net: memory" "$LOG" | head -2 | sed 's/^/    /'
	fail "the net VM's conntrack table: $_need kB of ${_kb:-no} kB," \
	    "max ${_mx:-none}, buckets ${_bk:-none}, time_wait ${_tw:-none}"
fi

# The net VM's time: PID 1 runs swm-ntp on net_ntp's server, the
# monitor having put it on the net VM's command line, never the
# lease's; its ntpd steps the net VM 181 s at its first answer, and the STEP it sends
# -- the net VM's clock minus dom0's, on /dev/ptp0 -- crosses to the
# monitor, which, a dev run, takes it and applies none.  dom0 never
# moves, so each OFFSET after is 181 s: past its budget, taken clamped
# to it.  The first comes when ntpd says synced: its second adjustment,
# each made of eight replies -- six 5 s apart, then 30 s (upstream's
# intervals) -- so some five minutes after the step; the row waits
# eight.
if wait_count "net: ntp: swm-ntp on $NTPC (net_ntp)" 300 0 &&
    grep -a "cmdline: " "$LOG" | grep "swm_net=trunk" |
    grep -q "swm_ntp=$NTPC\( \|\$\)" &&
    grep -q "^ntp_serve: .* answered\$" "$WORK/ntpc.log"; then
	pass "net_ntp reaches the net VM, over the lease's; its ntpd asks it"
else
	grep -a "net: ntp\|swm-ntp\|swm_ntp" "$LOG" | tail -4 |
	    sed 's/^/    /'
	tail -2 "$WORK/ntpc.log" | sed 's/^/    /'
	fail "no swm-ntp on net_ntp's server alone, or it was not asked"
fi
if wait_count "time: step of [0-9]* ns taken; a dev run applies none" 900 0 &&
    _st=$(sed -n 's/.*time: step of \([0-9]*\) ns taken.*/\1/p' "$LOG" |
    head -1) && [ "$_st" -gt 180500000000 ] &&
    [ "$_st" -lt 181500000000 ] &&
    [ "$(grep -ac 'time: step of .* taken' "$LOG")" = 1 ] &&
    [ "$(grep -ac 'time: step of .* refused' "$LOG")" = 0 ]; then
	pass "the net VM's 181 s step reaches dom0 as one STEP, taken, not applied"
else
	grep -a "time: \|ntp\|clock\|peer \|NET_TIME\|pledge" "$LOG" |
	    tail -20 | sed 's/^/    /'
	fail "no STEP of 181 s reached the dev monitor"
fi
if wait_count "time: offset of 18[0-9]\{10\} ns taken as [0-9]*, its budget" \
    4800 0 &&
    [ "$(grep -ac 'time: offset of .* ns taken; a dev run' "$LOG")" = 0 ]
then
	pass "each OFFSET after, 181 s off a dom0 that never moved, is taken "\
	    "clamped to its budget"
else
	grep -a "time: \|ntp\|clock\|peer \|NET_TIME\|signal" "$LOG" |
	    tail -20 | sed 's/^/    /'
	fail "no OFFSET came, or one 181 s off was taken whole"
fi

# A bad lease, then none, on a trunk started anew for them -- the ports
# replayed, its engine's first: the server hands out a router off its
# subnet, and PID 1 refuses each record (net_dhcp_dispatch) and applies
# nothing, and the trunk lives.  Then no server at all: the engine gives
# up after a minute, PID 1 starts another, and the lease comes once a
# server answers, the trunk the same.
srv_start badrouter
_ref=$(grep -ac "net: dhcp: .*refused a lease from the engine" "$LOG")
_nos=$(grep -ac "net: ntp: no servers" "$LOG")
_ntpc=$(grep -ac "net: ntp: swm-ntp on $NTPC (net_ntp)" "$LOG")
_st=$(grep -ac 'trunk: started' "$LOG")
_up3=$(grep -ac 'net: eth0.3 up' "$LOG")
sudo -n kill -9 "$TPID" 2>/dev/null
wait_count 'trunk: started' 300 "$_st" || true
TPID=$(trunk_pid)
CTLM=$(peerof "$(fdino "$TPID" "$(argafter "$TPID" -T)")")
if wait_count "net: dhcp: .*refused a lease from the engine" 900 "$_ref" &&
    ! lease_present && [ "$(trunk_pid)" = "$TPID" ] && ! exited "$TPID" &&
    wait_count "net: ntp: no servers" 100 "$_nos"
then
	pass "a lease whose router is off its subnet: refused, none applied; "\
	    "no lease, no time servers"
else
	grep -a "dhcp" "$LOG" | tail -4 | sed 's/^/    /'
	fail "a bad lease was not refused, or was applied, or the trunk ended"
fi
srv_stop
_ex=$(grep -ac "net: dhcp: .*engine exited" "$LOG")
_leases=$(grep -ac "net: dhcp: .* $LEASE/24" "$LOG")
if wait_count "net: dhcp: .*engine exited" 900 "$_ex" && srv_start ok &&
    wait_count "net: dhcp: .* $LEASE/24" 600 "$_leases" && lease_present &&
    [ "$(trunk_pid)" = "$TPID" ] && ! exited "$TPID"; then
	pass "no server: the engine ends, PID 1 starts another; then a lease"
else
	grep -a "dhcp" "$LOG" | tail -6 | sed 's/^/    /'
	fail "no lease after a minute with no server, or the trunk ended"
fi
wait_count 'net: eth0.3 up' 300 "$_up3" || true
# The trunk started anew and leased again: net_ntp's server again, the
# monitor having carried it to the new net VM, the new lease not in its
# place.
if wait_count "net: ntp: swm-ntp on $NTPC (net_ntp)" 600 "$_ntpc"; then
	pass "a trunk started anew runs swm-ntp on net_ntp's server again"
else
	grep -a "net: ntp" "$LOG" | tail -4 | sed 's/^/    /'
	fail "a trunk started anew did not run swm-ntp on net_ntp's server"
fi

# The second client dies: its port's DEL goes to the agent, whose DROPPED
# frees the slot -- then the control DEL, and no process holds its switch
# end, within ten seconds -- in that order in the monitor's own log.
TREL=$(date +%s%N)
sudo -n kill -9 "$V2PID" 2>/dev/null
_i=0
while [ $_i -lt 100 ] && [ -n "$(holders "$PEER2")" ]; do
	sleep 0.1
	_i=$((_i + 1))
done
if [ -n "$PEER2" ] && [ -z "$(holders "$PEER2")" ]; then
	pass "a released port: no process holds its switch end"
	echo "    measured: a release to its slot free $(since_ms "$TREL") ms" \
	    "(polled every 100 ms)"
else
	echo "    $PEER2: $(holders "$PEER2")"
	fail "a released port's switch end is still held"
fi
_ln_h=$(grep -an "trunk: tag 3 held until" "$LOG" | head -1 | cut -d: -f1)
_ln_d=$(grep -an "trunk: tag 3 dropped by the net VM" "$LOG" | head -1 |
    cut -d: -f1)
if [ -n "$_ln_h" ] && [ -n "$_ln_d" ] && [ "$_ln_d" -gt "$_ln_h" ] &&
    grep -aq "net: eth0.3 down" "$LOG"; then
	pass "the release: held, the agent's DROPPED, then the control DEL"
else
	grep -a "trunk: tag\|eth0.3" "$LOG" | sed 's/^/    /'
	fail "the release is not held until the agent drops the tag"
fi
# The tag's conntrack is flushed after its device is gone: both are
# the net VM's console lines, one wire, in order.  That the flush comes
# before the DROPPED is the agent's to keep (it waits on PID 1's byte,
# test_net_tap.c); the monitor's line comes by another path, so its place
# in this log says nothing of that order.
_ln_f=$(grep -an "net: tag 3: its conntrack flushed" "$LOG" | head -1 |
    cut -d: -f1)
_ln_n=$(grep -an "net: eth0.3 down" "$LOG" | head -1 | cut -d: -f1)
if [ -n "$_ln_f" ] && [ -n "$_ln_n" ] &&
    [ "$_ln_f" -gt "$_ln_n" ]; then
	pass "the release: the port down, then its conntrack flushed"
else
	grep -a "trunk: tag 3\|eth0.3\|tag 3: its" "$LOG" | sed 's/^/    /'
	fail "the tag's conntrack was not flushed after its port went down"
fi
# The first client, untouched by the release, still reaches past the uplink.
if run_in_client 1 p 'swmprobe nat=[RT]' "$SW" &&
    last_line 'swmprobe nat=[RT]' "$SW" | grep -q "nat=R "; then
	pass "after the release the first client still reaches past the uplink"
else
	last_line 'swmprobe nat=[RT]' "$SW" | sed 's/^/    /'
	fail "after the release the first client no longer reaches out"
fi

# The trunk killed: the monitor starts another, which takes the live
# port -- the same switch end -- again; the old control end is gone.
_ups=$(grep -ac 'net: eth0.2 up' "$LOG")
_leases=$(grep -ac "net: dhcp: .* $LEASE/24" "$LOG")
_st=$(grep -ac 'trunk: started' "$LOG")
TKILL=$(date +%s%N)
sudo -n kill -9 "$TPID" 2>/dev/null
wait_count 'trunk: started' 300 "$_st" || true
TPID2=$(trunk_pid)
if wait_count 'net: eth0.2 up' 900 "$_ups"; then
	echo "    measured: trunk killed to its port up again" \
	    "$(since_ms "$TKILL") ms"
fi
if [ -n "$TPID2" ] && [ "$TPID2" != "$TPID" ] &&
    grep -q "trunk: killed by signal 9" "$LOG" &&
    [ "$(holders "$PEER1")" = "$(pair "$MON" "$TPID2")" ] &&
    [ -z "$(holders "$CTLM")" ]; then
	pass "a new trunk takes the live port again; the old end is closed"
else
	grep "trunk:" "$LOG" | sed 's/^/    /'
	echo "    $PEER1: $(holders "$PEER1") old ctl: $(holders "$CTLM")"
	fail "the trunk was not restarted with the live port"
fi
# The monitor's copy of the uplink went to the new trunk: the same socket,
# and a lease again.
if [ -n "$UINO" ] && [ "$(fdino "$TPID2" "$(argafter "$TPID2" -L)")" = \
    "$UINO" ] && wait_count "net: dhcp: .* $LEASE/24" 600 "$_leases" &&
    lease_present; then
	pass "the new trunk: the same uplink socket, and a lease again"
else
	grep -a "dhcp" "$LOG" | tail -4 | sed 's/^/    /'
	fail "the new trunk has another uplink, or no lease"
fi

# The plan replayed: after the restart the agent brings up the live tag,
# 2, and not the released one.
_ln_s=$(grep -an 'trunk: started' "$LOG" | tail -1 | cut -d: -f1)
if [ -n "$_ln_s" ] && tail -n "+$_ln_s" "$LOG" | grep -aq 'net: eth0.2 up' &&
    ! tail -n "+$_ln_s" "$LOG" | grep -aq 'net: eth0.3 up'; then
	pass "after the restart the agent brings up the live tag alone"
else
	tail -n "+${_ln_s:-1}" "$LOG" | grep -a "net:" | sed 's/^/    /'
	fail "after the restart the ports up are not the live set"
fi

# The new control pair, one end a process; the new trunk holds its
# control end, its bus, the live port and the uplink, and not the
# released port.
CTLV2=$(fdino "$TPID2" "$(argafter "$TPID2" -T)")
CTLM2=$(peerof "$CTLV2")
BUSV2=$(fdino "$TPID2" "$(argafter "$TPID2" -f)")
_ts=$(sockets "$TPID2" | sort | tr '\n' ' ')
_want=$(printf '%s\n%s\n%s\n%s\n' "$CTLV2" "$BUSV2" "$PEER1" "$UINO" |
    sort | tr '\n' ' ')
if [ -n "$CTLV2" ] && [ -n "$CTLM2" ] &&
    [ "$(holders "$CTLV2")" = "$TPID2 " ] &&
    [ "$(holders "$CTLM2")" = "$MON " ] && [ "$_ts" = "$_want" ]; then
	pass "the new trunk: its own control pair and the live port only"
else
	echo "    trunk end $CTLV2: $(holders "$CTLV2")"
	echo "    monitor end $CTLM2: $(holders "$CTLM2")"
	echo "    trunk holds: $_ts want: $_want"
	fail "the new trunk's sockets are not the live ones"
fi

# And the first client reaches past the uplink through it: the new net
# VM committed its rules again.
if run_in_client 1 p 'swmprobe nat=[RT]' "$SW" &&
    last_line 'swmprobe nat=[RT]' "$SW" | grep -q "nat=R "; then
	pass "the client reaches past the uplink through the new trunk"
else
	last_line 'swmprobe nat=[RT]' "$SW" | sed 's/^/    /'
	fail "the client does not reach past the uplink after the restart"
fi

# The agent took nothing but the plan: keys went to the clients, never to
# it, and it logged no other type -- beside its own port lines.
if grep -aq 'net: eth0.2 up' "$LOG" &&
    ! grep -aq 'net: a .* from the compositor dropped' "$LOG"; then
	pass "the agent was sent the port plan and nothing else"
else
	grep -a 'from the compositor dropped' "$LOG" | sed 's/^/    /'
	fail "the agent was sent something beside the port plan"
fi

# The drain before the judge: a DROPPED that waits in the channel while
# the monitor cannot read it counts once it can, however late.  The trunk
# stopped, the first client released: its DEL goes; the monitor stopped,
# the trunk let go: the agent's DROPPED queues; past NET_TRUNK_RELAY_MS
# the monitor let go reads it before it judges, frees the slot, and the
# trunk lives.  The agent's "down" line, seen while the monitor is
# stopped, says the DEL reached it in time.  This leg sleeps past the
# deadline: about two minutes.
_downs=$(grep -ac 'net: eth0.2 down' "$LOG")
sudo -n kill -STOP "$TPID2" 2>/dev/null
sudo -n kill -9 "$VPID" 2>/dev/null
if wait_count 'trunk: tag 2 held until' 100 0 && sleep 1 &&
    [ "$(holders "$PEER1")" = "$(pair "$MON" "$TPID2")" ]; then
	pass "the trunk stopped: the released slot is held, its end kept"
else
	echo "    $PEER1: $(holders "$PEER1")"
	fail "the released slot was not held for the agent's DROPPED"
fi
sudo -n kill -STOP "$MON" 2>/dev/null
sudo -n kill -CONT "$TPID2" 2>/dev/null
_down=no
wait_count 'net: eth0.2 down' 100 "$_downs" && _down=yes
sleep 125			# NET_TRUNK_RELAY_MS and a margin
# sudo, the monitor's parent, stopped itself when the monitor stopped,
# and stays stopped when only the monitor goes on: it would take no TERM
# to relay at the end.  Both go on.
sudo -n kill -CONT "$MON" 2>/dev/null
kill -CONT "$WM_PID" 2>/dev/null
_i=0
while [ $_i -lt 100 ] && [ -n "$(holders "$PEER1")" ]; do
	sleep 0.1
	_i=$((_i + 1))
done
if [ "$_down" = yes ] &&
    grep -aq "trunk: tag 2 dropped by the net VM" "$LOG" &&
    [ -z "$(holders "$PEER1")" ] && ! exited "$TPID2" &&
    ! grep -aq "trunk: pid $TPID2 had no reply" "$LOG"; then
	pass "a DROPPED read late is read before the deadline is judged"
else
	echo "    the agent's DEL seen with the monitor stopped: $_down"
	grep -a "trunk:" "$LOG" | tail -4 | sed 's/^/    /'
	fail "a DROPPED that waited was judged late: the trunk killed"
fi

# The monitor ends, and the trunk with it: no process of its uid, no
# cgroup left.
kill_bounded "$WM_PID" 120
WM_PID=""
# The monitor stops each session in turn, up to 5 s each.
_i=0
while [ $_i -lt 200 ] && ! exited "$MON"; do
	sleep 0.1
	_i=$((_i + 1))
done
if exited "$MON" && exited "$TPID2" && [ -z "$(uid_procs "$TRUNK_UID")" ] &&
    wait_released net.trunk; then
	pass "the monitor gone, the trunk is gone: no uid $TRUNK_UID, no cgroup"
else
	echo "    monitor exited: $(exited "$MON" && echo yes || echo no)" \
	    "uid $TRUNK_UID: $(uid_procs "$TRUNK_UID")"
	sudo -n ls -d /sys/fs/cgroup/scrotwm/net.trunk 2>&1 | sed 's/^/    /'
	fail "the trunk outlived its monitor"
fi
ours "$MON" && sudo -n kill -9 "$MON" 2>/dev/null
MON=""

# A monitor with a socket for its stdio, as under a journal: the
# trunk it starts has /dev/null there, as its VMM refuses a socket;
# a client VM is lent the socket.  One switch client, under
# vm_wire_test -0, which relays the socket to this log.
if [ ! -x "$WIRETEST" ]; then
	skip_note "vm_wire_test not built (make check-kernel builds it)" 5
	tally_done
fi
LOG="$WORK/wm-sock.log"
_conf="$WORK/swm-sock.conf"
{
	printf 'bar_enabled\t\t= 0\n'
	printf 'modkey\t\t\t= Mod4\n'
	printf 'wayland_output_width\t= 1024\n'
	printf 'wayland_output_height\t= 768\n'
	grep "\[$SW\]" "$CONF"
	printf 'workspace_session[1]\t= %s\n' "$SW"
	printf 'session_default\t\t= %s\n' "$SW"
	printf "program[probe0]\t\t= bash -c '%s'\n" "$PROBE0_BODY"
	printf 'bind[probe0]\t\t= MOD+Shift+p\n'
} > "$_conf"
CONF="$_conf"
wait_released "$SW" || true
sudo -n env WLR_BACKENDS=headless WLR_RENDERER=pixman \
    XDG_RUNTIME_DIR="$WORK" "$WIRETEST" -0 012 "$SWM_WL" -f "$CONF" \
    > "$LOG" 2>&1 &
WM_PID=$!
# The compositor, known before anything can fail, so cleanup can stop it
# (TERM to what we started stops the relay alone): down from the pid we
# started -- sudo, if it forks, then the relay -- to the first swm-wl.
_i=0
while [ $_i -lt 50 ] && [ -z "$COMP" ]; do
	_p=$WM_PID
	for _n in 1 2 3; do
		if [ "$(sudo -n cat "/proc/$_p/comm" 2>/dev/null)" = swm-wl ]; then
			COMP=$_p
			break
		fi
		_p=$(sudo -n cat "/proc/$_p/task/$_p/children" 2>/dev/null |
		    awk '{ print $1 }')
		[ -n "$_p" ] || break
	done
	[ -n "$COMP" ] || sleep 0.1
	_i=$((_i + 1))
done
VPID=""
MON=""
if wait_launch "$SW"; then
	VPID=$(launched "$SW")
	MON=$(ppid "$VPID")
fi
_i=0
while [ $_i -lt 300 ] && [ -z "$(trunk_pid)" ]; do
	sleep 0.1
	_i=$((_i + 1))
done
TPID3=$(trunk_pid)
# Running means it took its port: the VMM takes an ADD only past its
# stdio check.  Thirty seconds for the port's end to be the monitor's
# and the trunk's.
PEER3=""
[ -n "$VPID" ] && PEER3=$(peerof "$(fdino "$VPID" "$(argafter "$VPID" -n)")")
_i=0
while [ $_i -lt 300 ] && [ -n "$PEER3" ] && [ -n "$TPID3" ] &&
    [ "$(holders "$PEER3")" != "$(pair "$MON" "$TPID3")" ]; do
	sleep 0.1
	_i=$((_i + 1))
done
if [ -n "$TPID3" ] && [ -n "$PEER3" ] &&
    [ "$(holders "$PEER3")" = "$(pair "$MON" "$TPID3")" ] &&
    ! grep -q "trunk: exited\|trunk: killed" "$LOG"; then
	pass "under a socket stdio the monitor starts a trunk; it takes its port"
else
	grep -a "trunk\|is a socket\|launch" "$LOG" | tail -5 | sed 's/^/    /'
	fail "the trunk did not run under a socket stdio"
fi
_fds=""
for _f in 0 1 2; do
	_fds="$_fds $(sudo -n readlink "/proc/$TPID3/fd/$_f" 2>/dev/null)"
done
_vfd=$(sudo -n readlink "/proc/$VPID/fd/1" 2>/dev/null)
if [ "$_fds" = " /dev/null /dev/null /dev/null" ] &&
    echo "$_vfd" | grep -q '^socket:'; then
	pass "the trunk's stdio is /dev/null; a client VM is lent the socket"
else
	echo "    trunk fds 0-2:$_fds client fd 1: $_vfd"
	fail "the trunk's stdio is not /dev/null, or a client's is not the log"
fi
# The relay's deadline, in this run: the trunk stopped, the client
# released.  Its slot is held, its switch end still the monitor's and the
# trunk's, with no DROPPED to free it; after NET_TRUNK_RELAY_MS the monitor
# kills the trunk and says why, and the reap frees the slot.
wait_count 'trunk: ready, generation' 900 0 ||
    echo "    no trunk said ready: the legs below may fail for it"
# No uplink in this run: PID 1 commits no rules and leaves forwarding off
# -- the client's gateway answers it (a RST; the port may take a
# moment to come up), and nothing goes past the net VM: forwarding off
# drops a packet with no ICMP, so its connect times out (T124).
if run_in_client 1 p 'swmprob0 gw=[RT]' "$SW" &&
    last_line 'swmprob0 gw=[RT]' "$SW" | grep -q "gw=R nat=T124$"; then
	pass "no uplink: no rules, no forwarding -- the gateway, nothing past"
else
	last_line 'swmprob0' "$SW" | sed 's/^/    /'
	fail "no uplink: the gateway did not answer, or a packet went past"
fi
sudo -n kill -STOP "$TPID3" 2>/dev/null
sudo -n kill -9 "$VPID" 2>/dev/null
if wait_count 'trunk: tag 1 held until' 100 0 && sleep 1 &&
    [ "$(holders "$PEER3")" = "$(pair "$MON" "$TPID3")" ]; then
	pass "the trunk stopped: the released slot is held, its end kept"
else
	echo "    $PEER3: $(holders "$PEER3")"
	fail "the released slot was not held for the agent's DROPPED"
fi
_i=0
while [ $_i -lt 1500 ] && [ -n "$(holders "$PEER3")" ]; do
	sleep 0.1
	_i=$((_i + 1))
done
if grep -aq "trunk: pid $TPID3 had no reply through the compositor" \
    "$LOG" && [ -z "$(holders "$PEER3")" ] && exited "$TPID3"; then
	pass "no DROPPED by the relay's deadline: killed, said, slot freed"
else
	grep -a "trunk:" "$LOG" | tail -4 | sed 's/^/    /'
	echo "    $PEER3: $(holders "$PEER3")"
	fail "the relay's deadline did not free the slot"
fi

# The lease's time server, up the whole run, asked by no one: net_ntp's
# alone was, through every trunk.
if grep -q "^ntp_serve: on $NTPS:123" "$WORK/ntp.log" &&
    sudo -n kill -0 "$NTPP" 2> /dev/null &&
    ! grep -q "answered" "$WORK/ntp.log"; then
	pass "the lease's time server, up all run, was asked by no one"
else
	tail -3 "$WORK/ntp.log" | sed 's/^/    /'
	fail "the lease's time server was down, or asked"
fi

# The relay ends once the compositor and all it lent the socket to have.
ours "$COMP" && sudo -n kill "$COMP" 2>/dev/null
_i=0
while [ $_i -lt 120 ] && ! exited "$WM_PID"; do
	sleep 0.1
	_i=$((_i + 1))
done
kill_bounded "$WM_PID" 10
WM_PID=""

tally_done
