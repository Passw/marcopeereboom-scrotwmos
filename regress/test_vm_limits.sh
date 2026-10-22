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
# A guest program inherits an init's file-descriptor headroom, not PID
# 1's floor.
#
# In a VM the compositor is PID 1: no systemd, no PAM, nothing that on a
# normal Linux raises RLIMIT_NOFILE off the kernel's 1024 soft / 4096
# hard default.  Left unraised, every guest program -- a browser and its
# one-process-per-tab renderers most of all -- inherits 4096 open files
# and dies with EMFILE under many tabs.  guest_raise_limits() lifts it
# before the compositor and its children are forked; this asserts a
# program the guest spawns actually sees the headroom.
#
# It reads the spawned program's own /proc/self/limits off the guest
# console (the program is a child of the guest daemon, so its stdout
# rides console=ttyS0 into the captured log).  The hard limit must be
# far above the 4096 floor.  A short spawn command, well under
# BUS_SPAWN_CMD_MAX.
#
# Guarded by cgroup_guard and scoped to its own session cgroup.
#
# usage: sh test_vm_limits.sh <swm-wl>

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"
VMM="$ROOT/build/vmm/swm-vmm"
VM_UID=500001
SESSION=vmlimits
WANT_MIN=65536

. "$ROOT/regress/tally.sh"
PLAN=1

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -d "$ROOTFS" ] || skip "no rootfs at $ROOTFS"
[ -e /dev/kvm ] || skip "no /dev/kvm"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
cgroup_guard
command -v mkfs.xfs > /dev/null 2>&1 || skip "no mkfs.xfs"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] || skip "no guest-std blob (make kernel)"
WTYPE="$(command -v wtype 2> /dev/null || true)"
[ -n "$WTYPE" ] || skip "wtype not installed"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmlim.XXXXXX")
mkdir -p "$ROOT/build/regress"
rm -rf "$ROOT"/build/regress/vmlim.*
VOLDIR=$(mktemp -d "$ROOT/build/regress/vmlim.XXXXXX")
DISK="$VOLDIR/disk.img"
LOG="$WORK/wm.log"
WM_PID=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	if [ -n "$WM_PID" ]; then
		sudo -n kill "$WM_PID" 2>/dev/null || true
		_i=0
		while [ $_i -lt 40 ]; do
			sudo -n kill -0 "$WM_PID" 2>/dev/null || break
			sleep 0.1
			_i=$((_i + 1))
		done
		sudo -n kill -9 "$WM_PID" 2>/dev/null || true
	fi
	sudo -n rmdir "/sys/fs/cgroup/scrotwm/$SESSION" 2>/dev/null || true
	# And the root the compositor made, when it is empty: rmdir of a
	# cgroup that still has one does nothing.
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
	rm -rf "$VOLDIR"
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

if ! sudo -n sh "$ROOT/scripts/mkvolume.sh" "$ROOTFS" "$DISK" 2G \
    > "$WORK/vol.log" 2>&1; then
	sed 's/^/    /' "$WORK/vol.log"
	skip_note "the volume tool failed" 1
	tally_done
fi
chmod 0755 "$VOLDIR"
sudo -n chown "$VM_UID:$VM_UID" "$DISK"
sudo -n chmod 600 "$DISK"

# A program the guest spawns, printing its own limits to the console.
# Tagged so the reader finds it amid the boot chatter.  Short: well under
# BUS_SPAWN_CMD_MAX (256).
cat > "$WORK/swm.conf" <<EOF
bar_enabled		= 0
modkey			= Mod4
wayland_output_width	= 1024
wayland_output_height	= 768
session_isolation[$SESSION]	= vm
session_daemon[$SESSION]	= $VMM
session_kernel[$SESSION]	= $BLOBFILE
session_disk[$SESSION]		= $DISK
session_net[$SESSION]		= guest
session_uid[$SESSION]		= $VM_UID
workspace_session[1]	= $SESSION
session_default		= $SESSION
program[lim]		= sh -c 'echo VMLIM; grep "Max open files" /proc/self/limits; grep "Max processes" /proc/self/limits; sleep 3'
bind[lim]		= MOD+p
EOF

unset LD_PRELOAD

sudo env WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$WORK" \
    "$SWM_WL" -f "$WORK/swm.conf" > "$LOG" 2>&1 &
_i=0
while [ $_i -lt 300 ]; do
	WM_PID=$(pgrep -f "swm-wl -f $WORK/swm.conf" | head -1)
	[ -n "$WM_PID" ] &&
	    grep -q 'Running on Wayland display' "$LOG" 2>/dev/null && break
	sleep 0.1
	_i=$((_i + 1))
done
SOCK=$(sed -n 's/.*Running on Wayland display //p' "$LOG" | head -1 | tr -d '\n')
if [ -z "$SOCK" ]; then
	tail -5 "$LOG" | sed 's/^/    /'
	skip_note "the compositor did not start" 1
	tally_done
fi
_i=0
while [ $_i -lt 200 ]; do
	grep -qE "session $SESSION: (handshake ok|first frame)" "$LOG" 2>/dev/null && break
	grep -q "session $SESSION: launch failed" "$LOG" 2>/dev/null && break
	sleep 0.2
	_i=$((_i + 1))
done
if grep -q "session $SESSION: launch failed" "$LOG" 2>/dev/null; then
	grep "session $SESSION" "$LOG" | tail -3 | sed 's/^/    /'
	skip_note "the VM did not launch" 1
	tally_done
fi
sleep 5
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
    "$WTYPE" -M logo -k p -m logo 2>>"$LOG" || true
# Wait for the program's own marker, not the string "Max open files"
# alone -- the compositor echoes the whole spawn command, which contains
# that string, long before the program runs.
_i=0
while [ $_i -lt 40 ]; do
	grep -q "VMLIM" "$LOG" 2>/dev/null && break
	sleep 0.5
	_i=$((_i + 1))
done
sleep 2
cp "$LOG" "$ROOT/build/regress/vm_limits_last.log" 2>/dev/null || true

# Pull the limits line the PROGRAM printed: "Max open files" followed by
# two integers (soft, hard).  The command echo has "Max open files"
# followed by a quote and a path, no digits, so it cannot match; the hard
# limit is the second integer.  Must be far above the 4096 kernel floor
# an unraised PID 1 leaves.
_hard=$(grep -aoE "Max open files[[:space:]]+[0-9]+[[:space:]]+[0-9]+" "$LOG" 2>/dev/null | tail -1 | awk '{print $NF}')
if [ -n "$_hard" ] && [ "$_hard" -ge "$WANT_MIN" ] 2>/dev/null; then
	pass "guest program sees RLIMIT_NOFILE hard=$_hard (>= $WANT_MIN, not the 4096 floor)"
else
	grep -aoE "Max open files[[:space:]]+[0-9]+[[:space:]]+[0-9]+|Max processes[[:space:]]+[0-9]+[[:space:]]+[0-9]+" "$LOG" 2>/dev/null | tail -4 | sed 's/^/    /'
	fail "guest RLIMIT_NOFILE hard='$_hard' -- PID 1 did not raise it off the 4096 floor"
fi

tally_done
