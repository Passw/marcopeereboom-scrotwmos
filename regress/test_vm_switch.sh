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
# A switch VM's port, end to end: session_net = switch in a real config
# (the parse, the mapping, the wire, validate, session_net_open, the
# argv) boots a guest whose NIC is the client end of a port pair, and the
# root monitor holds the other end in the session's slot until the
# session ends.  No net VM exists yet, so nothing reads the switch end.
#
# Read from the processes, never from counts (a DHCP engine restart moves
# the monitor's count): the guest's kernel takes the planned address; the
# VMM's -n is a connected SEQPACKET socket; the monitor holds its peer
# once and no copy of the client end; the guest's frames reach the peer;
# with a second VM up, launched while the monitor held the port, no
# process on the box but the monitor holds the peer (the pair is
# close-on-exec; the order of the sweep and the setuid in child_exec is
# to keep); the release of that second VM, whose slot has no
# port, leaves the monitor's fd 0 on /dev/null (the slot's -1, never the
# cfg's 0); and the release after the switch VM dies closes the peer.
# Whether the reap or the compositor's DESTROY gets there first, it is
# the one release; kill-all and a failed launch are not run.
#
# Both VMs launch at startup, the switch VM first (config order).  A
# switch lost on the way (the parse, the mapping) is a failure here, not
# a skip.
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

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"
VMM="$ROOT/build/vmm/swm-vmm"
SW=vmswitch
SW_UID=500001
NO=vmnone
NO_UID=500002

. "$ROOT/regress/tally.sh"
PLAN=7

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -d "$ROOTFS" ] || skip "no rootfs at $ROOTFS"
[ -e /dev/kvm ] || skip "no /dev/kvm"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
command -v ss > /dev/null 2>&1 || skip "no ss (iproute2)"
cgroup_guard
command -v mkfs.xfs > /dev/null 2>&1 || skip "no mkfs.xfs"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] || skip "no guest-std blob"

# The plan's guest address: 100.64.0.0/10, the uid's /30, host .1, guest
# .2 (net_tap_plan).
_g=$((0x64400000 + SW_UID * 4 + 2))
GUEST="$((_g >> 24 & 255)).$((_g >> 16 & 255)).$((_g >> 8 & 255))"
GUEST="$GUEST.$((_g & 255))"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmsw.XXXXXX")
mkdir -p "$ROOT/build/regress"
VOLDIR=$(mktemp -d "$ROOT/build/regress/vmsw.XXXXXX")
CONF="$WORK/swm.conf"
LOG="$WORK/wm.log"
WM_PID=""
MON=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.  sudo relays TERM to the
	# monitor; the monitor itself only while it is still this run's.
	trap : INT TERM HUP
	kill_bounded "$WM_PID" 120
	if [ -n "$MON" ] && sudo -n cat "/proc/$MON/cmdline" 2>/dev/null |
	    tr '\0' ' ' | grep -q -- "-f $CONF"; then
		sudo -n kill -9 "$MON" 2>/dev/null || true
	fi
	sudo -n rmdir "/sys/fs/cgroup/scrotwm/$SW" \
	    "/sys/fs/cgroup/scrotwm/$NO" 2>/dev/null || true
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
	rm -rf "$VOLDIR"
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# One volume a VM, owned by its session uid.
for _v in "$SW:$SW_UID" "$NO:$NO_UID"; do
	_d="$VOLDIR/${_v%%:*}.img"
	if ! sudo -n sh "$ROOT/scripts/mkvolume.sh" "$ROOTFS" "$_d" 2G \
	    > "$WORK/vol.log" 2>&1; then
		sed 's/^/    /' "$WORK/vol.log"
		skip_note "the volume tool failed" 7
		tally_done
	fi
	sudo -n chown "${_v#*:}:${_v#*:}" "$_d"
	sudo -n chmod 600 "$_d"
done
chmod 0755 "$VOLDIR"

cat > "$CONF" <<EOF
bar_enabled		= 0
modkey			= Mod4
wayland_output_width	= 1024
wayland_output_height	= 768
session_isolation[$SW]	= vm
session_daemon[$SW]	= $VMM
session_kernel[$SW]	= $BLOBFILE
session_disk[$SW]	= $VOLDIR/$SW.img
session_net[$SW]	= switch
session_uid[$SW]	= $SW_UID
session_isolation[$NO]	= vm
session_daemon[$NO]	= $VMM
session_kernel[$NO]	= $BLOBFILE
session_disk[$NO]	= $VOLDIR/$NO.img
session_net[$NO]	= none
session_uid[$NO]	= $NO_UID
workspace_session[1]	= $SW
workspace_session[2]	= $NO
session_default		= $SW
EOF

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
# Every precondition held: a compositor that does not start on this
# config is a failure -- a config that does not parse (a lost switch)
# ends it before the display line.
if ! grep -q 'Running on Wayland display' "$LOG" 2>/dev/null; then
	tail -5 "$LOG" | sed 's/^/    /'
	fail "the compositor did not start on the switch config"
	skip_note "no compositor to read" 6
	tally_done
fi

# The pid a session launched as, from the compositor's log; '' if none.
launched() {
	sed -n "s/^.*session $1: launched (pid \([0-9]*\), bus fd.*$/\1/p" \
	    "$LOG" | head -1
}
# Wait for a session to launch or fail, two minutes (a cold box takes
# over one); 0 launched, 1 not.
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
# Wait, ten seconds, for a session's cgroup to go: session_cleanup
# removes it after the release, on the reap and the DESTROY path alike.
wait_released() {
	_i=0
	while [ $_i -lt 100 ]; do
		sudo -n test -d "/sys/fs/cgroup/scrotwm/$1" || return 0
		sleep 0.1
		_i=$((_i + 1))
	done
	return 1
}
# socket inodes a process holds, one a line.
sockets() {
	sudo -n ls -l "/proc/$1/fd" 2>/dev/null |
	    sed -n 's/.*socket:\[\([0-9]*\)\].*/\1/p'
}
# The Recv-Q of a unix socket, by inode (ss -x: Netid State Recv-Q
# Send-Q * <local inode> * <peer inode>).
recvq() {
	sudo -n ss -xan | awk -v ino="$1" '$6 == ino { print $3 }'
}

# The switch VM.  A launch that fails is a failure: the switch path is
# what this run tests.  A kernel before 6.16 is the one skip.
if ! wait_launch "$SW"; then
	grep "session $SW\|6.16" "$LOG" | tail -3 | sed 's/^/    /'
	if grep -q "SO_PASSRIGHTS needs Linux 6.16" "$LOG" 2>/dev/null; then
		skip_note "a port needs SO_PASSRIGHTS, Linux 6.16" 7
	else
		fail "the switch VM did not launch"
		skip_note "no switch VM to read" 6
	fi
	tally_done
fi
VPID=$(launched "$SW")
# The monitor: the VMM's parent (a VM is the monitor's own child, one
# fork), an swm-wl that is sudo's own child.  Not its euid: the monitor
# opens a VM's files with a moment's seteuid to that session's uid.
ppid() {
	sudo -n awk '/^PPid:/ { print $2 }' "/proc/$1/status" 2>/dev/null
}
MON=$(ppid "$VPID")
if [ -z "$MON" ] || [ "$(sudo -n cat "/proc/$MON/comm")" != swm-wl ] ||
    [ "$(ppid "$MON")" != "$WM_PID" ]; then
	MON=""
fi
NFD=$(sudo -n cat "/proc/$VPID/cmdline" 2>/dev/null | tr '\0' '\n' |
    awk 'p { print; exit } $0 == "-n" { p = 1 }')
if [ -z "$MON" ] ||
    [ "$(sudo -n cat "/proc/$VPID/comm" 2>/dev/null)" != swm-vmm ] ||
    [ -z "$NFD" ]; then
	echo "    monitor '$MON' vmm '$VPID' -n '$NFD'"
	fail "no monitor, no VMM, or a VMM with no -n: switch was lost"
	skip_note "no port to read" 6
	tally_done
fi
CLIENT=$(sudo -n readlink "/proc/$VPID/fd/$NFD" |
    sed -n 's/^socket:\[\([0-9]*\)\]$/\1/p')
SSLINE=$(sudo -n ss -xan | awk -v ino="$CLIENT" '$6 == ino')
PEER=$(echo "$SSLINE" | awk '{ print $8 }')

# The guest's boot and first frames: waited for, not slept on.
_i=0
while [ $_i -lt 600 ]; do
	grep -aq "ipaddr=$GUEST," "$LOG" 2>/dev/null &&
	    [ "$(recvq "$PEER")" -gt 0 ] 2>/dev/null && break
	sleep 0.2
	_i=$((_i + 1))
done

# 1. The guest's kernel took the plan's address on the port.
if grep -aq "ipaddr=$GUEST," "$LOG" 2>/dev/null; then
	pass "the guest's kernel brings eth0 up at the plan's $GUEST"
else
	grep -a "IP-Config\|ipaddr=" "$LOG" | tail -3 | sed 's/^/    /'
	fail "the guest did not take $GUEST"
fi

# 2. The VMM's -n is a SEQPACKET socket with a peer.
if [ -n "$CLIENT" ] && echo "$SSLINE" | grep -q '^u_seq' &&
    [ -n "$PEER" ] && [ "$PEER" != 0 ]; then
	pass "the VMM's -n is a connected SEQPACKET socket"
else
	echo "    -n $NFD: inode '$CLIENT', ss: '$SSLINE'"
	fail "the VMM's -n is not a connected SEQPACKET socket"
fi

# 3. The monitor holds the peer once and no copy of the client end; the
#    VMM holds only the client end.
_mp=$(sockets "$MON" | grep -cx "$PEER")
_mc=$(sockets "$MON" | grep -cx "$CLIENT")
_vp=$(sockets "$VPID" | grep -cx "$PEER")
if [ -n "$PEER" ] && [ "$_mp" = 1 ] && [ "$_mc" = 0 ] &&
    [ "$_vp" = 0 ]; then
	pass "the monitor holds the switch end once and no client end"
else
	fail "monitor: switch end $_mp, client end $_mc; VMM: switch end $_vp"
fi

# 4. The guest's frames reach the switch end: nothing reads it, so they
#    queue there (ARP for .1, IPv6 router solicitations).
_q=$(recvq "$PEER")
if [ -n "$_q" ] && [ "$_q" -gt 0 ] 2>/dev/null; then
	pass "the guest's frames queue on the switch end ($_q waiting)"
else
	fail "no guest frame reached the switch end (Recv-Q '$_q')"
fi

# The second VM, with no NIC and so no port, launched at startup after
# the switch VM: its child was forked while the monitor held the port.
BPID=""
if wait_launch "$NO"; then
	BPID=$(launched "$NO")
else
	grep "session $NO" "$LOG" | tail -3 | sed 's/^/    /'
	fail "the second VM did not launch"
	skip_note "no second VM to read" 1
fi

if [ -n "$BPID" ]; then
	# 5. No process on the box but the monitor holds the switch end:
	#    not the second VMM, not the compositor, no session uid.
	_h=$(sudo -n find /proc/[0-9]*/fd -lname "socket:\[$PEER\]" \
	    2>/dev/null)
	if [ -n "$PEER" ] && [ "$(echo "$_h" | grep -c .)" = 1 ] &&
	    echo "$_h" | grep -q "^/proc/$MON/fd/"; then
		pass "with two VMs up, only the monitor holds the switch end"
	else
		echo "$_h" | sed 's/^/    holder: /'
		fail "a process other than the monitor holds the switch end"
	fi

	# 6. The second VM ends; its slot had no port.  Once it is released
	#    the monitor's fd 0 must still be /dev/null.
	sudo -n kill -9 "$BPID" 2>/dev/null
	if wait_released "$NO"; then
		_fd0=$(sudo -n readlink "/proc/$MON/fd/0")
	else
		_fd0="(not released)"
	fi
	if [ "$_fd0" = /dev/null ]; then
		pass "a portless release leaves the monitor's fd 0 alone"
	else
		fail "after the portless release, the monitor's fd 0 is '$_fd0'"
	fi
fi

# 7. The switch VM dies: the monitor, alive, releases it and closes the
#    peer.
sudo -n kill -9 "$VPID" 2>/dev/null
wait_released "$SW" || true
if [ -n "$PEER" ] && ! exited "$MON" && [ -n "$(sockets "$MON")" ] &&
    ! sockets "$MON" | grep -qx "$PEER"; then
	pass "the release after the VMM dies closes the switch end"
else
	fail "the monitor still holds the switch end, or died"
fi

# The guest's own view of its stall, for the record: no assert, a tx
# timeout is expected until a switch reads.
grep -a "transmit queue .* timed out\|NETDEV WATCHDOG" "$LOG" | head -1 |
    sed 's/^/    (guest) /'
cp "$LOG" "$ROOT/build/regress/vm_switch_last.log" 2>/dev/null || true

tally_done
