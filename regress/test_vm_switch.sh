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
# The switch, live, end to end (the trunk's ports
# and 5c): real sessions in a real config under the root monitor.  A VM
# with no NIC first, then two switch VMs; the monitor starts the net
# VM's trunk -- swm-vmm -T on the netvm kernel -- once a switch port is
# live, sends it each port, and the trunk's guest holds each port's
# gateway on its VLAN.  Each client reaches its gateway over its tag and
# not the other client (the net VM forwards nothing); the net VM is weak-host,
# so another port's gateway answers too, pinned here.  A released port
# leaves no holder; the trunk killed, the monitor starts another and
# sends it the live ports again; the monitor gone, so is the trunk.  Last,
# a monitor whose stdio is a socket starts its trunk with /dev/null there,
# which the trunk's VMM demands.
#
# Read from the processes and the log, never from counts.  A switch
# client's address is its tag's (the slot + 1): the none VM takes slot 0,
# the two switch VMs slots 1 and 2 (config order), so tags 2 and 3, which
# the monitor's log must say before anything relies on them.  The probe is
# bash's /dev/tcp from the guest, no other tool: a connect refused is a RST
# from the net VM, a round trip over the tag; a connect that times out went
# nowhere (with forwarding off the net VM sends no ICMP).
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
PLAN=22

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

# One volume a VM, owned by its session uid.
for _v in "$NO:$NO_UID" "$SW:$SW_UID" "$SW2:$SW2_UID"; do
	_d="$VOLDIR/${_v%%:*}.img"
	if ! sudo -n sh "$ROOT/scripts/mkvolume.sh" "$ROOTFS" "$_d" 2G \
	    > "$WORK/vol.log" 2>&1; then
		sed 's/^/    /' "$WORK/vol.log"
		skip_note "the volume tool failed" "$PLAN"
		tally_done
	fi
	sudo -n chown "${_v#*:}:${_v#*:}" "$_d"
	sudo -n chmod 600 "$_d"
done
chmod 0755 "$VOLDIR"

# Three programs, each bash -c '<body>' with no single quote in the body
# (the config's argsep takes a single-quoted span whole), each under
# BUS_SPAWN_CMD_MAX, 256 bytes, each run in the session of the workspace
# shown.  The probe (MOD+Shift+p, the first client): its gateway, the
# second client's address, the second client's gateway -- R a refusal,
# T<code> anything else.  Its mirror (MOD+Shift+q, the second client): its
# gateway and the first client's address, the positive control of the
# first's x.  The timing (MOD+Shift+r, the first client): 1000 connects to
# its gateway, each timed -- a SYN and its RST, the round trip over the
# trunk, the switch and the net VM's kernel -- as min, avg, p99 and max,
# microseconds, for the record.
R_FN='r(){ m=$(timeout $2 bash -c "exec 3<>/dev/tcp/$1/9" 2>&1);c=$?;[[ $m == *refused ]]&&echo R||echo T$c;}'
PROBE_BODY="$R_FN;"'echo swmprobe gw=$(r @GW1@ 9) x=$(r @ADDR2@ 5) wh=$(r @GW2@ 9)'
PROBE2_BODY="$R_FN;"'echo swmprob2 gw=$(r @GW2@ 9) x=$(r @ADDR1@ 5)'
RTT_BODY='for i in {1..1000};do t=$EPOCHREALTIME;{ : 3<>/dev/tcp/@GW1@/9;} 2>/dev/null;echo $((${EPOCHREALTIME/./}-${t/./}));done|sort -n|awk "{a[NR]=\$1;s+=\$1}END{print \"swmrtt\",a[1],int(s/NR),a[990],a[NR]}"'
subst() {
	echo "$1" | sed -e "s/@GW1@/$GW1/g" -e "s/@GW2@/$GW2/g" \
	    -e "s/@ADDR1@/$ADDR1/g" -e "s/@ADDR2@/$ADDR2/g"
}
PROBE_BODY=$(subst "$PROBE_BODY")
PROBE2_BODY=$(subst "$PROBE2_BODY")
RTT_BODY=$(subst "$RTT_BODY")

{
	printf 'bar_enabled\t\t= 0\n'
	printf 'modkey\t\t\t= Mod4\n'
	printf 'wayland_output_width\t= 1024\n'
	printf 'wayland_output_height\t= 768\n'
	for _v in "$NO:none:$NO_UID" "$SW:switch:$SW_UID" \
	    "$SW2:switch:$SW2_UID"; do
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
} > "$CONF"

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
# Milliseconds since $1 (date +%s%N).
since_ms() {
	echo $(( ($(date +%s%N) - $1) / 1000000 ))
}

for _s in "$NO" "$SW" "$SW2"; do
	if ! wait_launch "$_s"; then
		grep "session $_s\|6.16" "$LOG" | tail -3 | sed 's/^/    /'
		fail "$_s did not launch"
		skip_note "no sessions to read" $((PLAN - 1))
		tally_done
	fi
done
VPID=$(launched "$SW")
V2PID=$(launched "$SW2")
MON=$(ppid "$VPID")
if [ -z "$MON" ] || [ "$(sudo -n cat "/proc/$MON/comm")" != swm-wl ] ||
    [ "$(ppid "$MON")" != "$WM_PID" ]; then
	fail "no monitor behind the switch VM"
	skip_note "no monitor" $((PLAN - 1))
	tally_done
fi

# 1. The tags: the slot + 1, in the monitor's own words.
if grep -q "session $SW: net port tag 2, guest $ADDR1" "$LOG" &&
    grep -q "session $SW2: net port tag 3, guest $ADDR2" "$LOG" &&
    ! grep -q "session $NO: net port" "$LOG"; then
	pass "the switch clients take tags 2 and 3 and the tags' addresses"
else
	grep "net port" "$LOG" | sed 's/^/    /'
	fail "the tags or their addresses are not the slots'"
fi

# 2. The trunk starts once, and only after a switch port is live.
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

# 3. The trunk: the monitor's child, swm-vmm -T, its own uid, no bus, no
#    NIC, no user.
_argv=" $(sudo -n cat "/proc/$TPID/cmdline" 2>/dev/null | tr '\0' ' ')"
_uid=$(sudo -n awk '/^Uid:/ { print $2, $3, $4, $5 }' "/proc/$TPID/status")
if [ "$(ppid "$TPID")" = "$MON" ] &&
    [ "$(sudo -n cat "/proc/$TPID/comm")" = swm-vmm ] &&
    [ "$_uid" = "$TRUNK_UID $TRUNK_UID $TRUNK_UID $TRUNK_UID" ] &&
    echo "$_argv" | grep -q -- ' -T ' &&
    ! echo "$_argv" | grep -q -- ' -f \| -n \| -N \| -u '; then
	pass "the trunk: the monitor's child, -T, uid $TRUNK_UID, no bus"
else
	echo "    argv:$_argv"
	echo "    uid: $_uid ppid: $(ppid "$TPID")"
	fail "the trunk is not what the monitor should start"
fi

# 4. The trunk's guest sets up its ports.
if wait_count 'net: eth0.1-32 up' 900 0; then
	pass "the net VM sets up eth0.1-32, each its tag's gateway"
	echo "    measured: trunk start to net up $(since_ms "$TSTART") ms" \
	    "(polled every 100 ms)"
else
	grep -a "net:\|trunk" "$LOG" | tail -5 | sed 's/^/    /'
	fail "the net VM never said its ports are up"
fi

# 5-6. Each client's ip= is its tag's plan, and its kernel took it.
_n=$(argafter "$VPID" -N)
if [ "$_n" = "$ADDR1::$GW1:255.255.255.252:::off" ] &&
    grep -aq "ipaddr=$ADDR1," "$LOG"; then
	pass "the first client boots at its tag's address, gateway $GW1"
else
	echo "    -N $_n"
	fail "the first client's ip= is not its tag's"
fi
_n=$(argafter "$V2PID" -N)
if [ "$_n" = "$ADDR2::$GW2:255.255.255.252:::off" ] &&
    grep -aq "ipaddr=$ADDR2," "$LOG"; then
	pass "the second client boots at its tag's address, gateway $GW2"
else
	echo "    -N $_n"
	fail "the second client's ip= is not its tag's"
fi

# 7. Each port's switch end: the monitor and the trunk, no one else.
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

# 8. The control pair: the trunk's end the trunk's alone, the monitor's
#    end the monitor's alone; and the trunk holds three sockets: its
#    control end and the two ports.
CTLV=$(fdino "$TPID" "$(argafter "$TPID" -T)")
CTLM=$(peerof "$CTLV")
_ts=$(sockets "$TPID" | sort | tr '\n' ' ')
_want=$(printf '%s\n%s\n%s\n' "$CTLV" "$PEER1" "$PEER2" | sort |
    tr '\n' ' ')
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

# 9. Not dumpable: a process of the trunk's ids, or of a client's, can
#    neither ptrace nor read its VMM, though it can read a process of its
#    own that is dumpable.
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

# 10-12. The probe, in the first client.
if run_in_client 1 p 'swmprobe gw=[RT]' "$SW"; then
	_pl=$(last_line 'swmprobe gw=[RT]' "$SW")
	if echo "$_pl" | grep -q "gw=R "; then
		pass "the first client reaches its gateway over its tag"
	else
		echo "    $_pl"
		fail "the first client does not reach its gateway"
	fi
	if echo "$_pl" | grep -q "x=T124 "; then
		pass "the first client does not reach the second (no forwarding)"
	else
		echo "    $_pl"
		fail "the first client reached the second, or failed otherwise"
	fi
	if echo "$_pl" | grep -q "wh=R$"; then
		pass "weak host: another port's gateway answers (pinned)"
	else
		echo "    $_pl"
		fail "another port's gateway did not answer"
	fi
else
	grep -a "spawn\|swmprobe" "$LOG" | tail -3 | sed 's/^/    /'
	fail "the probe never ran in the first client"
	skip_note "no probe line" 2
fi

# 13-14. Its mirror, in the second client: the positive control -- the
#        second client is up and reaches its own gateway, so the first's
#        x=T124 is the switch's doing, not a dead peer -- and the second
#        does not reach the first either.
if run_in_client 3 q 'swmprob2 gw=[RT]' "$SW2"; then
	_pl=$(last_line 'swmprob2 gw=[RT]' "$SW2")
	if echo "$_pl" | grep -q "gw=R "; then
		pass "the second client reaches its gateway over its tag"
	else
		echo "    $_pl"
		fail "the second client does not reach its gateway"
	fi
	if echo "$_pl" | grep -q "x=T124$"; then
		pass "the second client does not reach the first (no forwarding)"
	else
		echo "    $_pl"
		fail "the second client reached the first, or failed otherwise"
	fi
else
	grep -a "spawn\|swmprob2" "$LOG" | tail -3 | sed 's/^/    /'
	fail "the probe never ran in the second client"
	skip_note "no probe line" 1
fi

# For the record: the round trip, and what the trunk costs.
if run_in_client 1 r 'swmrtt [0-9]' "$SW"; then
	echo "    measured: 1000 connects to the gateway, us min avg p99 max:" \
	    "$(last_line 'swmrtt [0-9]' "$SW" | sed 's/.*swmrtt //')"
fi
echo "    measured: trunk memory.peak" \
    "$(sudo -n cat /sys/fs/cgroup/scrotwm/net.trunk/memory.peak 2>/dev/null)" \
    "bytes, $(sudo -n awk '/^VmRSS:/ { print $2, $3 }' "/proc/$TPID/status")" \
    "resident"

# 15. The role word: the trunk's guest was told, a client's was not.
if grep -a "cmdline: " "$LOG" | grep -q "swm_net=trunk" &&
    [ "$(grep -a "cmdline: " "$LOG" | grep -c "swm_net=")" = 1 ]; then
	pass "only the trunk's command line carries swm_net=trunk"
else
	grep -a "cmdline: " "$LOG" | sed 's/^/    /'
	fail "the role word is missing, or on a client"
fi

# 16. The second client dies: its port's DEL, the monitor's close; no
#     process holds its switch end, within ten seconds.
sudo -n kill -9 "$V2PID" 2>/dev/null
_i=0
while [ $_i -lt 100 ] && [ -n "$(holders "$PEER2")" ]; do
	sleep 0.1
	_i=$((_i + 1))
done
if [ -n "$PEER2" ] && [ -z "$(holders "$PEER2")" ]; then
	pass "a released port: no process holds its switch end"
else
	echo "    $PEER2: $(holders "$PEER2")"
	fail "a released port's switch end is still held"
fi

# 17. The trunk killed: the monitor starts another, which takes the live
#     port -- the same switch end -- again; the old control end is gone.
_ups=$(grep -ac 'net: eth0.1-32 up' "$LOG")
TKILL=$(date +%s%N)
sudo -n kill -9 "$TPID" 2>/dev/null
wait_count 'trunk: started' 300 1 || true
TPID2=$(trunk_pid)
if wait_count 'net: eth0.1-32 up' 900 "$_ups"; then
	echo "    measured: trunk killed to net up again $(since_ms "$TKILL") ms"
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

# 18. The new control pair, one end a process; the new trunk holds its
#     control end and the live port, and not the released one.
CTLV2=$(fdino "$TPID2" "$(argafter "$TPID2" -T)")
CTLM2=$(peerof "$CTLV2")
_ts=$(sockets "$TPID2" | sort | tr '\n' ' ')
_want=$(printf '%s\n%s\n' "$CTLV2" "$PEER1" | sort | tr '\n' ' ')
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

# 19. And the first client reaches its gateway through it.
if run_in_client 1 p 'swmprobe gw=[RT]' "$SW" &&
    last_line 'swmprobe gw=[RT]' "$SW" | grep -q "gw=R "; then
	pass "the client reaches its gateway through the new trunk"
else
	last_line 'swmprobe gw=[RT]' "$SW" | sed 's/^/    /'
	fail "the client does not reach its gateway after the restart"
fi

# 20. The monitor ends, and the trunk with it: no process of its uid, no
#     cgroup left.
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

# 21-22. A monitor with a socket for its stdio, as under a journal: the
#        trunk it starts has /dev/null there, as its VMM refuses a socket;
#        a client VM is lent the socket.  One switch client, under
#        vm_wire_test -0, which relays the socket to this log.
if [ ! -x "$WIRETEST" ]; then
	skip_note "vm_wire_test not built (make check-kernel builds it)" 2
	tally_done
fi
LOG="$WORK/wm-sock.log"
_conf="$WORK/swm-sock.conf"
{
	printf 'bar_enabled\t\t= 0\n'
	printf 'wayland_output_width\t= 1024\n'
	printf 'wayland_output_height\t= 768\n'
	grep "\[$SW\]" "$CONF"
	printf 'workspace_session[1]\t= %s\n' "$SW"
	printf 'session_default\t\t= %s\n' "$SW"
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
