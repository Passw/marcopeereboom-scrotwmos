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
# test_vm_share.sh -- the VM's virtio-fs share, end to end, in a booted
# guest.  What the unit suite (test_vfs_fuse) proves against the parser,
# this proves against a real kernel over the wire:
#
#   F1  a guest in share_gid writes through to the host as its own uid
#       and the share group; a host-seeded file reads back.
#   F2  a denial the guest cannot foresee -- the share's store is full --
#       reaches the host server, which fails the write and logs one line
#       for the operator.  (A denial the guest CAN foresee, a write into a
#       directory it may not write, is refused by the guest's own kernel
#       and never reaches the host; that too is asserted.  The server's
#       own EACCES on such a path is exercised by the unit suite, since a
#       cooperative guest never sends that request.)
#   F3  a chgrp to a group the session does not hold (0) and a symlink
#       into the share are refused (its own group and the share's it
#       may take, as a container's owner may: 6204716),
#       and "/share/.." never names the host's share (the server's own
#       ".." refusal is a unit-suite concern; a cooperative guest cannot
#       forge that lookup).
#   F4  the guest lists the share: ls sends OPENDIR and READDIR, which the
#       server answers with fdopendir, and the VMM lives on to answer the
#       next probe.  fdopendir fstats the directory; a filter that lacks a
#       call the host's libc makes there kills the VMM mid-listing.
#
# Privsep only -- the share is bound by the monitor and served by the
# confined FUSE server in the VMM, neither of which the unprivileged
# driver stands up.
#
# usage: test_vm_share.sh <swm-wl>

SWM_WL="${1:?usage: $0 <swm-wl>}"

# A1 launched, A2 no botched-drop SIGKILL, then thirteen probe asserts:
# A3 the mount is virtio-fs, A4 a host-seeded file reads back, A5 a file
# and A6 a directory write through as session_uid:share_gid, A7 a write
# the guest itself forbids is denied with nothing reaching the host, A8 a
# write the guest cannot foresee (store full) fails and A9 is logged for
# the operator, A10 a chgrp to group 0 is refused and A11 the group
# holds, A12 a symlink into the share is refused, A13 a "/share/.." write
# never lands on the host, A14 a listing of the share names what is in it,
# A15 the clipboard: the guest's compositor is told the two selections
# are one (CLIP_SYNC), A16 a copy in the guest pastes in its next window,
# A17 a primary copy there pastes as the clipboard, A18 the session still
# answers after the listing and the clipboard.
PLAN=18
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

wait_log() {
	_n=0
	while [ "$_n" -lt "$3" ]; do
		grep -qa "$1" "$2" 2>/dev/null && return 0
		sleep 0.1
		_n=$((_n + 1))
	done
	return 1
}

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
VMM="$ROOT/build/vmm/swm-vmm"
WTYPE="$(command -v wtype 2>/dev/null || true)"
ROOTFS="${ROOTFS:-$HOME/scrotwmos-root}"
SHGID=500500		# the share group: above the floor, no real host group
VMUID=500002		# the VM's session_uid
SEED=swm-seed-$$

echo "=== VM share tests ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$SWM_WL" ] || skip "no swm-wl"
sudo -n true 2>/dev/null || skip "no passwordless sudo (privsep + share setup)"
cgroup_guard
[ -d "$ROOTFS/usr/share/X11/xkb" ] || skip "no xkb data in $ROOTFS"
getent group "$SHGID" >/dev/null 2>&1 && skip "gid $SHGID is a real host group"

BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index" \
    2>/dev/null)
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] || skip "no guest-std blob (make kernel)"

# Sweep what a SIGKILL'd prior run (the trap cannot fire on -9) may have
# stranded: a mounted root tmpfs and its dir, and old volume dirs.  Do it
# before making new ones so a leak cannot accumulate across crashes.
for _d in /tmp/swm-srv-share.*; do
	[ -d "$_d" ] || continue
	sudo -n umount "$_d" 2>/dev/null || sudo -n umount -l "$_d" 2>/dev/null
	sudo -n rm -rf "$_d" 2>/dev/null
done
rm -rf /tmp/swm-vmshare.* 2>/dev/null || true
rm -rf "$ROOT"/build/regress/swm-vmshare.* 2>/dev/null || true

# Short runtime dir (AF_UNIX sun_path is 108 bytes); the disk on a real
# fs under build/, the share on a small tmpfs so a guest write can
# overflow it and earn a host-side ENOSPC the guest could not foresee.
WORKDIR=$(mktemp -d /tmp/swm-vmshare.XXXXXX)
[ -n "$WORKDIR" ] && [ -d "$WORKDIR" ] || exit 1
LOG="$WORKDIR/wm.log"
SERIAL="$WORKDIR/serial.log"
WM_ROOT=""
VOLDIR=""
SHARE=""
MOUNTED=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	trap - EXIT
	kill_bounded "$WM_ROOT" 50
	if [ -n "$MOUNTED" ]; then
		_i=0
		while [ "$_i" -lt 20 ] && ! sudo -n umount "$SHARE" 2>/dev/null; do
			sleep 0.1
			_i=$((_i + 1))
		done
		sudo -n umount -l "$SHARE" 2>/dev/null || true
	fi
	[ -n "$SHARE" ] && sudo -n rm -rf "$SHARE" 2>/dev/null
	[ -n "$VOLDIR" ] && rm -rf "$VOLDIR"
	sudo -n rm -rf "$WORKDIR" 2>/dev/null || rm -rf "$WORKDIR"
	for _cg in /sys/fs/cgroup/scrotwm/*; do
		[ -d "$_cg" ] && sudo -n rmdir "$_cg" 2>/dev/null || true
	done
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The share: a fresh directory on a 1 MiB tmpfs, made root-owned, setgid,
# group-writable (the mode set AT MOUNT so no permissive window opens
# before the chmod), group == share_gid -- what the monitor demands.  A
# host-seeded file the guest must read; a directory the guest cannot
# write into (root-owned, not group-writable) for the guest-side denial.
SHARE=$(sudo -n mktemp -d /tmp/swm-srv-share.XXXXXX) || skip "cannot make share dir"
sudo -n mount -t tmpfs -o size=1M,mode=2775,gid="$SHGID" tmpfs "$SHARE" ||
    skip "cannot mount tmpfs share"
MOUNTED=1
sudo -n chown 0:"$SHGID" "$SHARE" || skip "cannot own the share"
sudo -n chmod 2775 "$SHARE" || skip "cannot mode the share"
printf '%s\n' "$SEED" | sudo -n tee "$SHARE/seed" >/dev/null || skip "cannot seed"
sudo -n chown 0:"$SHGID" "$SHARE/seed" || skip "cannot own the seed"
sudo -n chmod 0664 "$SHARE/seed" || skip "cannot mode the seed"
sudo -n mkdir "$SHARE/ro" || skip "cannot make the ro dir"
sudo -n chown 0:0 "$SHARE/ro" || skip "cannot own the ro dir"
sudo -n chmod 0755 "$SHARE/ro" || skip "cannot mode the ro dir"
# The clipboard's instrument, run from the share: the guest has no copy.
[ -x "$ROOT/build/regress/wl_testapp" ] || skip "wl_testapp not built"
sudo -n install -m 0755 -o 0 -g "$SHGID" "$ROOT/build/regress/wl_testapp" \
    "$SHARE/wl_testapp" || skip "cannot stage wl_testapp in the share"

# The guest's disk, made once from the rootfs by the volume tool.  A
# flipped VM runs as its session_uid and the monitor opens the disk as
# that uid, so give the disk to the session and make the enclosing dir
# (mktemp makes it 0700) traversable by it.
mkdir -p "$ROOT/build/regress"
VOLDIR=$(mktemp -d "$ROOT/build/regress/swm-vmshare.XXXXXX")
DISK="$VOLDIR/disk.img"
sudo -n sh "$ROOT/scripts/mkvolume.sh" "$ROOTFS" "$DISK" 4G \
    > "$WORKDIR/mkvolume.log" 2>&1 || {
	sed 's/^/    /' "$WORKDIR/mkvolume.log"
	skip "the volume tool failed"
}
sudo -n chown "$VMUID:$VMUID" "$DISK" || skip "cannot own the disk"
chmod 0755 "$VOLDIR"
# The monitor opens the disk as the session_uid, which owns the disk but
# is neither owner nor group of any ancestor, so it needs o+x on every
# directory from the disk up to / -- not just VOLDIR but $HOME and above.
# Check the other-execute bit (the low bit of the last octal digit) on
# each ancestor so a 0700 home is a clean skip, not a confusing boot
# failure.  (Not sudo -u: this box's sudoers may forbid an arbitrary uid.)
_p="$DISK"
while :; do
	_p=$(dirname "$_p")
	_mode=$(stat -c %a "$_p" 2>/dev/null) || break
	case "$_mode" in
	*[1357])	;;			# o+x set
	*)		skip "an ancestor of the disk ($_p, mode $_mode) lacks o+x for the session uid" ;;
	esac
	[ "$_p" = / ] && break
done

# One VM session on workspace 2 with the share bound, and six probes on
# six keys: mnt (m) drives the mount-readiness poll; the other five drive
# the asserts.  Each probe is one short sh -c (the spawn command slot is
# 256 bytes) that prints Z-tagged markers to the guest serial.  A denial
# probe gates on the target being reachable and emits nodir/nofile/nomount
# for absence, so "deny" means the server (or the guest kernel) refused,
# never that the path was missing or the mount was down.  The guest tools
# (coreutils) are taken as present in the rootfs.
cat > "$WORKDIR/swm.conf" <<EOF
bar_enabled		= 0
modkey			= Mod4
wayland_output_width	= 1280
wayland_output_height	= 720
share_dir		= $SHARE
share_gid		= $SHGID
session_isolation[vm]	= vm
session_daemon[vm]	= $VMM
session_kernel[vm]	= $BLOBFILE
session_disk[vm]	= $DISK
session_cpu_max[vm]	= 150
session_uid[vm]		= $VMUID
session_share[vm]	= 1
workspace_session[2]	= vm
session_default		= host
program[mnt]	= sh -c 'echo ZM=\$(stat -f -c %T /share); echo ZMEND'
bind[mnt]	= MOD+Shift+m
program[pos]	= sh -c 'echo ZP=\$(stat -f -c %T /share); cat /share/seed; touch /share/wf && echo ZPW=ok || echo ZPW=no; mkdir /share/wd && echo ZPD=ok || echo ZPD=no; echo ZPEND'
bind[pos]	= MOD+Shift+f
program[neg]	= sh -c 'if [ -d /share/ro ]; then touch /share/ro/x 2>/dev/null && echo ZN=ok || echo ZN=deny; else echo ZN=nodir; fi; echo ZNEND'
bind[neg]	= MOD+Shift+n
program[big]	= sh -c 'dd if=/dev/zero of=/share/big bs=64k count=64 conv=fsync 2>/dev/null; echo ZB=\$?; echo ZBEND'
bind[big]	= MOD+Shift+b
program[grp]	= sh -c 'if [ -f /share/wf ]; then chgrp 0 /share/wf 2>/dev/null && echo ZC=ok || echo ZC=deny; else echo ZC=nofile; fi; echo ZCEND'
bind[grp]	= MOD+Shift+g
program[esc]	= sh -c 'if stat -f -c %T /share | grep -q fuseblk; then ln -s /etc/passwd /share/evil 2>/dev/null && echo ZL=ok || echo ZL=deny; else echo ZL=nomount; fi; touch /share/../esc 2>/dev/null; echo ZEEND'
bind[esc]	= MOD+Shift+e
program[lsd]	= sh -c 'ls -a /share > /tmp/zl 2>&1; echo ZD=\$?; grep -qx seed /tmp/zl && grep -qx wd /tmp/zl && echo ZDS=ok; echo ZDEND'
bind[lsd]	= MOD+Shift+l
program[vca]	= /share/wl_testapp -t vca -e 'focus;copy vm-clip'
bind[vca]	= MOD+Shift+c
program[vcb]	= /share/wl_testapp -t vcb -e 'focus;sync;paste;ppaste'
bind[vcb]	= MOD+Shift+v
program[vcp]	= /share/wl_testapp -t vcp -e 'focus;pcopy vm-prim'
bind[vcp]	= MOD+Shift+p
program[vcd]	= /share/wl_testapp -t vcd -e 'focus;sync;paste;ppaste'
bind[vcd]	= MOD+Shift+o
program[alive]	= sh -c 'echo ZAL=up; echo ZALEND'
bind[alive]	= MOD+Shift+a
EOF

sudo -n env WLR_BACKENDS=headless WLR_RENDERER=pixman \
    XDG_RUNTIME_DIR="$WORKDIR" HOME="$HOME" \
    "$SWM_WL" -f "$WORKDIR/swm.conf" > "$SERIAL" 2> "$LOG" &
WM_ROOT=$!

# A1: the session launches (the share bound, the guest booting).
if wait_log 'session vm: launched (pid' "$LOG" 1200; then
	pass "the vm session with a share launches"
else
	tail -6 "$LOG" | sed 's/^/    /'
	fail "the vm session did not launch"
	skip_note "no session, the share is not exercised" 17
	tally_done
fi

# A2: the guest's drop-verifier did not SIGKILL the compositor for a
# botched credential drop -- the share group is kept, exactly.
if wait_log 'entering event loop' "$SERIAL" 600 &&
    ! grep -qa 'compositor keeps groups' "$SERIAL"; then
	pass "the guest compositor keeps exactly share_gid, no SIGKILL"
else
	grep -a 'compositor keeps groups' "$SERIAL" | sed 's/^/    /'
	fail "the guest compositor drop was botched or never came up"
fi

if [ -z "$WTYPE" ]; then
	skip_note "wtype missing; the share probes not driven" 16
	tally_done
fi

_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
if [ -z "$_sock" ]; then
	skip_note "no wayland socket parsed; the share probes not driven" 16
	tally_done
fi

# The guest compositor logs each spawned child's output PREFIXED with the
# whole command string, so the markers ("ZN=deny", "ZPEND", ...) appear
# literally in every prefix.  A child's actual output is the text after
# the "...]" that closes that prefix, so match "] <marker>", never the
# bare marker, or an assert would pass on the command echo alone.
key() {	# spawn a probe: switch to ws2, send MOD+Shift+<key>, await its END
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>>"$LOG" || true
	sleep 1
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k "$1" -m shift -m logo 2>>"$LOG" || true
	wait_log "] $2" "$SERIAL" 200
}
# Did the guest print this line (as real output, not command echo)?
said() { grep -qa "] $1" "$SERIAL"; }

# The virtio-fs mount comes up around boot but is not guaranteed usable
# the instant the compositor's event loop starts; poll it from the guest
# so the write-through probe cannot race an unmounted /share.  (Its own
# counter, _m: wait_log inside key() drives the global _n.)
_m=0
while [ "$_m" -lt 20 ]; do
	key m ZMEND || true
	said 'ZM=fuseblk' && break
	sleep 1
	_m=$((_m + 1))
done

# --- F1 positive: mount type, seeded read, write-through ---
key f ZPEND || true
if said 'ZP=fuseblk'; then
	pass "/share in the guest is the virtio-fs mount"
else
	grep -a '] ZP=' "$SERIAL" | sed 's/^/    /'
	fail "/share is not the virtio-fs mount"
fi
if said "$SEED"; then
	pass "a host-seeded share file reads back in the guest"
else
	fail "the guest could not read the host-seeded file"
fi
if sudo -n test -f "$SHARE/wf" &&
    [ "$(sudo -n stat -c '%u:%g' "$SHARE/wf")" = "$VMUID:$SHGID" ]; then
	pass "a guest write lands on the host as session_uid:share_gid"
else
	sudo -n ls -lan "$SHARE" | sed 's/^/    /'
	fail "the guest write did not reach the host as the right owner"
fi
if sudo -n test -d "$SHARE/wd" &&
    [ "$(sudo -n stat -c '%u:%g' "$SHARE/wd")" = "$VMUID:$SHGID" ]; then
	pass "a guest mkdir lands on the host as session_uid:share_gid"
else
	fail "the guest mkdir did not reach the host as the right owner"
fi

# --- F2 negative, guest-side: a directory the guest may not write into
# is refused, and nothing reaches the host.  The probe gates on the dir
# existing (else "nodir"), so "deny" is a refusal, not an absent path. ---
key n ZNEND || true
if said 'ZN=deny' && ! sudo -n test -e "$SHARE/ro/x"; then
	pass "a write the guest may not make is denied, nothing on the host"
else
	fail "a forbidden write was not denied, or created a file"
fi

# --- F2 host-side: a write the guest cannot foresee (the store is full)
# fails at the host server, which logs it for the operator ---
key b ZBEND || true
if said 'ZB=' && ! said 'ZB=0$'; then
	pass "a guest write past the share's capacity fails"
else
	grep -a '] ZB=' "$SERIAL" | sed 's/^/    /'
	fail "a write that should have run the share out of space did not fail"
fi
# The operator line rides the VMM's stderr, a different pipe from the
# guest serial the ZBEND above came off, so wait for it rather than race.
if wait_log 'share:.*denied.*full' "$LOG" 200; then
	pass "the host-side denial is in the operator log with a legible cause"
else
	grep -a 'share:' "$LOG" | sed 's/^/    /'
	fail "the host-side denial did not reach the operator log"
fi

# --- F3: chgrp to a group the session does not hold (0) is refused, the
# group unchanged; its own group it may take (6204716), so that is not
# what is tried.  The probe
# gates on wf existing (else "nofile"), so "deny" is the server's refusal,
# not a missing file. ---
key g ZCEND || true
if said 'ZC=deny'; then
	pass "a guest chgrp to group 0 is refused"
else
	fail "a guest chgrp to group 0 was not refused"
fi
if [ "$(sudo -n stat -c '%g' "$SHARE/wf")" = "$SHGID" ]; then
	pass "the share file's group is unchanged after the refused chgrp"
else
	fail "the refused chgrp changed the group anyway"
fi

# --- F3 escape: a symlink into the share, and /share/.. ---
# The probe gates on the mount (else "nomount"), so "deny" means the
# server refused SYMLINK, not that /share was down.
key e ZEEND || true
if said 'ZL=deny' && ! sudo -n test -e "$SHARE/evil"; then
	pass "a guest cannot plant a symlink in the share"
else
	fail "a guest planted a symlink in the share"
fi
# "/share/.." resolves in the guest's own kernel, above the mount, so it
# can never name the host's share parent; the host sees no escapee.  (The
# server's own ".." refusal is covered by the unit suite; a cooperative
# guest cannot forge that lookup.)
if ! sudo -n test -e "$SHARE/../esc" && ! sudo -n test -e "/esc"; then
	pass "a /share/.. write in the guest never reaches the host"
else
	fail "a /share/.. write reached the host"
fi

# --- F4: the guest lists the share.  OPENDIR is fdopendir in the server;
# a VMM killed there leaves the listing unanswered and every probe after
# it dead, so the session is asked once more after the listing. ---
key l ZDEND || true
if said 'ZD=0' && said 'ZDS=ok'; then
	pass "a guest ls of the share names its seed file and its directory"
else
	grep -a '] ZD' "$SERIAL" | sed 's/^/    /'
	grep -a 'session vm:' "$LOG" | tail -3 | sed 's/^/    /'
	fail "a guest ls of the share did not list it"
fi
# A15-A17: the clipboard in a VM session.  The guest's own compositor
# holds it (scrotwmd, the agent, the same wl_clip.c as everywhere):
# told by CLIP_SYNC that the two selections are one, a copy pastes in the
# next window, and a primary copy pastes as the clipboard.  The apps are
# wl_testapp from the share; their lines are matched after the prefix's
# own '-t' 'title' and the "]" that closes it.
# vsaid <title> <text>: that app printed text as its own output.
vsaid() { grep -qa "'-t' '$1' .*\] $2" "$SERIAL"; }
vwait() {
	_v=0
	while [ "$_v" -lt 200 ]; do
		vsaid "$1" "$2" && return 0
		sleep 0.1
		_v=$((_v + 1))
	done
	return 1
}
if grep -qa 'clipboard: primary and clipboard one' "$SERIAL" "$LOG"; then
	pass "the guest compositor is told: one (CLIP_SYNC)"
else
	grep -a 'clipboard:' "$SERIAL" "$LOG" | sed 's/^/    /'
	fail "the guest compositor is told: one (CLIP_SYNC)"
fi
key c 'OK copy' || true
key v 'PPASTE ' || true
vwait vcb 'PPASTE ' || true
if vsaid vcb 'PASTE vm-clip$' && vsaid vcb 'PPASTE vm-clip$'; then
	pass "in a VM session, a copy pastes in its next window"
else
	grep -a "'-t' 'vc[ab]'" "$SERIAL" | sed 's/^/    /'
	fail "in a VM session, a copy pastes in its next window"
fi
key p 'OK pcopy' || true
key o 'PPASTE ' || true
vwait vcd 'PPASTE ' || true
if vsaid vcd 'PASTE vm-prim$'; then
	pass "in a VM session, a primary copy pastes as the clipboard"
else
	grep -a "'-t' 'vc[pd]'" "$SERIAL" | sed 's/^/    /'
	fail "in a VM session, a primary copy pastes as the clipboard"
fi
key a ZALEND || true
if said 'ZAL=up'; then
	pass "the session still answers after the listing and the clipboard"
else
	grep -a 'session vm:' "$LOG" | tail -3 | sed 's/^/    /'
	fail "the session is gone after the listing"
fi

tally_done
