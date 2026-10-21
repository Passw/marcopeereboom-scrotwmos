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
# test_mon_flood.sh -- a container that floods its standard error, for
# 60 s, against the monitor that reads it (doc/design-gpu-blame.md,
# the flood leg).  swm-wl headless as root (sudo -n), one container
# session; a program spawned in it writes lines as fast as it can, which
# the session's scrotwmd logs on its standard error, the launch's pipe
# to the monitor (lib/libsession/mon_log.c).
#
#   1. The container's session launched.
#   2. The flood reached the monitor: its budget line for the session,
#      "output past its budget", once in the 60 s at least.
#   3. No trip: no "shared path off until reboot" line.
#   4. The monitor's CPU over the 60 s at most 5% of one CPU, from its
#      /proc stat (utime and stime).
#   5. The monitor and the compositor alive at the end.
#
# Two of the design's bars stand skipped, each said in the tally:
#   - "no kernel record lost": records are lost only when the kernel's
#     log overruns its reader.  The appliance's PID 1 points every
#     stderr at /dev/kmsg, so there the flood fills the kernel's log;
#     here swm-wl's stderr is a file, the flood never reaches it, and no
#     record can be lost: a check here could not fail.
#   - "a kernel record to its line, p99 at most 50 ms": it needs kernel
#     records of the display GPU's i915 in the forms the monitor reads;
#     a host's own kernel makes none on demand.
# With FAIL_ON_SKIP=1 they fail the suite.
#
# The monitor is the swm-wl this script starts: the shell that execs it
# writes its own pid first, and that pid is the one signaled and read.
#
# usage: test_mon_flood.sh <swm-wl> <scrotwmd>

set -u

U="usage: $0 <swm-wl> <scrotwmd>"
SWM_WL="${1:?$U}"
SCROTWMD="${2:?$U}"
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"

PLAN=7
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

echo "=== The monitor under a container's flood ==="

[ -x "$SWM_WL" ] || skip "no $SWM_WL (make)"
[ -x "$SCROTWMD" ] || skip "no $SCROTWMD (make)"
command -v wtype > /dev/null 2>&1 || skip "no wtype"
command -v unshare > /dev/null 2>&1 || skip "no unshare"
sudo -n true 2> /dev/null || skip "no passwordless sudo (the monitor)"
[ -x "$ROOTFS/usr/bin/yes" ] || skip "no rootfs with yes at $ROOTFS"
[ -d /srv ] || skip "no /srv on the host (a tmpfs is mounted over it)"
# The tree's mount points, made here once, root's, and said: the
# launcher makes nothing in a root (test_container_e2e.sh does the same).
for _d in .old_root opt/scrotwmd home/flood; do
	[ -d "$ROOTFS/$_d" ] && continue
	echo "setup: making $ROOTFS/$_d (a mount point)"
	sudo -n sh -c 'umask 022 && mkdir -p -m 0755 "$1"' _ "$ROOTFS/$_d"
done

WORKDIR=$(mktemp -d /tmp/swm-flood.XXXXXX)
[ -n "$WORKDIR" ] && [ -d "$WORKDIR" ] || exit 1
LOG="$WORKDIR/wm.log"
WM_PID=""
SUDO_PID=""

# alive <pid>: pid runs, read as root (the monitor is root's).
alive() {
	[ -n "$1" ] && sudo -n kill -0 "$1" 2> /dev/null
}

cleanup() {
	trap : INT TERM HUP
	if [ -n "$WM_PID" ]; then
		sudo -n kill "$WM_PID" 2> /dev/null
		_i=0
		while alive "$WM_PID" && [ $_i -lt 50 ]; do
			sleep 0.1
			_i=$((_i + 1))
		done
		alive "$WM_PID" && sudo -n kill -9 "$WM_PID" 2> /dev/null
	fi
	[ -n "$SUDO_PID" ] && wait "$SUDO_PID" 2> /dev/null
	sudo -n rm -rf "$WORKDIR" 2> /dev/null || rm -rf "$WORKDIR"
	sudo -n rmdir /sys/fs/cgroup/scrotwm/flood 2> /dev/null || true
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

mkdir -p "$WORKDIR/home"
chmod 0755 "$WORKDIR"
sudo -n chown 500001:500001 "$WORKDIR/home"
SCROTWMD_DIR=$(cd "$(dirname "$SCROTWMD")" && pwd)

cat > "$WORKDIR/swm.conf" <<EOC
bar_enabled		= 0
guru_grab		= 0
modkey			= Mod4
wayland_output_width	= 1280
wayland_output_height	= 720
session_isolation[flood] = container
session_uid[flood]	= 500001
session_rootfs[flood]	= /srv/flood
session_daemon[flood]	= /opt/scrotwmd/$(basename "$SCROTWMD")
session_net[flood]	= none
session_mount[flood]	= $SCROTWMD_DIR /opt/scrotwmd ro
session_mount[flood]	= $WORKDIR/home /home/flood rw
session_env[flood]	= HOME=/home/flood
session_default		= flood
program[flood]		= yes xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
bind[flood]		= MOD+Shift+f
EOC

# The store in swm-wl's own mount namespace: a tmpfs at /srv, ROOTFS
# bound at /srv/flood; the host's /srv is not touched.  The shell writes
# its pid, then execs env, which execs swm-wl: that pid is the monitor
# (privsep forks the compositor from it).
sudo -n unshare -m --propagation private sh -c '
    mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs /srv &&
    mkdir /srv/flood && mount --rbind "$1" /srv/flood || exit 2
    echo $$ > "$2/monitor.pid" || exit 2
    exec env WLR_BACKENDS=headless WLR_RENDERER=pixman \
	XDG_RUNTIME_DIR="$2" "$3" -f "$4"' _ "$ROOTFS" "$WORKDIR" \
    "$SWM_WL" "$WORKDIR/swm.conf" > "$LOG" 2>&1 &
SUDO_PID=$!

# utime + stime of pid $1, in clock ticks.
ticks() {
	awk '{ print $14 + $15 }' "/proc/$1/stat" 2> /dev/null
}

# The compositor: the monitor's child that runs swm-wl.
compositor_alive() {
	ps -o comm= --ppid "$WM_PID" 2> /dev/null | grep -qx swm-wl
}

_i=0
while [ $_i -lt 200 ]; do
	[ -z "$WM_PID" ] && [ -s "$WORKDIR/monitor.pid" ] &&
	    WM_PID=$(cat "$WORKDIR/monitor.pid")
	[ -n "$WM_PID" ] && grep -q 'flood.*: launched' "$LOG" 2> /dev/null &&
	    break
	kill -0 "$SUDO_PID" 2> /dev/null || break
	sleep 0.1
	_i=$((_i + 1))
done
if [ -n "$WM_PID" ] && grep -q 'flood.*: launched' "$LOG"; then
	pass "the container's session launched"
else
	fail "the container's session launched" "$(tail -5 "$LOG")"
	skip_note "no session to flood" $((PLAN - 1))
	tally_done
fi

# The session ready for the spawn: its handshake, and the socket wtype
# speaks to; at most 10 s.
SOCK=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" |
    head -1)
wait_lines_above "$LOG" 'session flood: handshake ok' 0 100 ||
    echo "    no handshake from the session in 10 s" >&2
_i=0
while [ ! -S "$WORKDIR/$SOCK" ] && [ $_i -lt 100 ]; do
	sleep 0.1
	_i=$((_i + 1))
done
sudo -n env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$SOCK" \
    wtype -M logo -M shift -P f -p f -m shift -m logo ||
    echo "    wtype dropped the key" >&2

# The measure's window: 60 s of the flood, the monitor's CPU over it.
T0=$(ticks "$WM_PID")
sleep 60
T1=$(ticks "$WM_PID")
HZ=$(getconf CLK_TCK)

if grep -q 'log: .*output past its budget' "$LOG"; then
	pass "the flood reached the monitor: its budget line"
else
	fail "the flood reached the monitor: its budget line" \
	    "$(grep -c '' "$LOG") log lines, none a budget line"
fi
if grep -q 'shared path off until reboot' "$LOG"; then
	fail "no trip" "$(grep 'off until reboot' "$LOG" | head -1)"
else
	pass "no trip"
fi
if [ -n "$T0" ] && [ -n "$T1" ]; then
	PCT=$(awk -v a="$T0" -v b="$T1" -v hz="$HZ" \
	    'BEGIN { printf "%.2f", (b - a) * 100 / hz / 60 }')
	echo "    the monitor's CPU over 60 s: $PCT% of one CPU"
	if awk -v p="$PCT" 'BEGIN { exit !(p <= 5) }'; then
		pass "the monitor's CPU at most 5% of one CPU"
	else
		fail "the monitor's CPU at most 5% of one CPU" "$PCT%"
	fi
else
	fail "the monitor's CPU at most 5% of one CPU" "its stat not read"
fi
if alive "$WM_PID" && compositor_alive; then
	pass "the monitor and the compositor alive at the end"
else
	fail "the monitor and the compositor alive at the end"
fi
echo "    budget lines: $(grep -c 'output past its budget' "$LOG")"
_w="no kernel record lost: here the flood never reaches the kernel's log"
skip_note "$_w (the appliance's PID 1 alone points stderr at it)" 1
_w="a kernel record to its line, p99 at most 50 ms"
skip_note "$_w: needs the display GPU's i915 records" 1
tally_done
