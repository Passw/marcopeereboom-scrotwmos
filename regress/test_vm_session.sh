#!/bin/sh
# test_vm_session.sh — a VM is a session the compositor manages.
#
# session_isolation vm.  The compositor launches swm-vmm the
# way it launches every session daemon; the guest agent answers the
# handshake; kill -9 on the VMM is one dead session, never a dead
# desktop.  Two legs:
#
#   unprivileged  driver none through the real compositor: launch,
#                 handshake, the agent's wire-ok on the serial log,
#                 kill -9, hangup funnel, compositor survives.
#   privsep       root only (sudo -n): the monitor CREATEs kind=vm,
#                 the session cgroup exists and drains after the kill.
#
# Needs /dev/kvm, build/vmm/swm-vmm, and signed kernel blobs; skips
# honestly where the hardware or privileges are missing.
#
# usage: test_vm_session.sh <swm-wl>

SWM_WL="${1:?usage: $0 <swm-wl>}"

# 5 before either leg — the session_uid collision, the missing
# session_uid, the below-floor session_uid, session_env, and the
# control that says the uid check does not refuse distinct uids
# — then leg 1 (driver none) 56 and leg 2 (privsep) 61, its VMM's
# jail three of them (vmm_jail).  Each leg is
# its own body plus the five per-leg cases: vm_pixels 15, vm_app 9
# (three applications, three asserts each), vm_menu 6, vm_two 8,
# vm_tiles 5.
PLAN=124
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

wait_log() {
	_n=0
	while [ "$_n" -lt "$3" ]; do
		grep -q "$1" "$2" 2>/dev/null && return 0
		sleep 0.1
		_n=$((_n + 1))
	done
	return 1
}

# Wait for a line that was not there before.  wait_log asks whether a
# thing has ever been said, and the log is cumulative: the second case
# to wait for "workspace 2 shown" is answered by the first case's line,
# minutes earlier, and waits for nothing.  An assert that cannot fail
# is not an assert.  So take the count first and wait for it to grow.
# $1 pattern, $2 file, $3 the count before, $4 tenths of a second.
wait_more() {
	_n=0
	while [ "$_n" -lt "$4" ]; do
		[ "$(nlog "$1" "$2")" -gt "$3" ] && return 0
		sleep 0.1
		_n=$((_n + 1))
	done
	return 1
}

# Has this pid exited?  A child that has exited and has not been
# reaped is a zombie, and "kill -0" succeeds on a zombie under ksh and
# loksh; dash reaps it first and answers no.  A poll built on kill -0
# therefore cannot tell "it went on TERM" from "it will never go",
# which is the only thing the poll is for.  The kernel's own state
# field is the same answer in every shell.  comm can hold spaces and
# parentheses, so the state is read after the last ')'.
exited() {
	_s=$(sed 's/.*) //' "/proc/$1/stat" 2> /dev/null | cut -d' ' -f1)
	case "$_s" in
	"" | Z)	return 0 ;;
	esac
	return 1
}

# TERM, a bounded wait for it to go, then KILL, then reap.  $2 is the
# deadline in tenths of a second.  One copy: cleanup ends two pids and
# each leg ends more, and a loop this delicate written out four times
# is four chances to write it differently.
kill_bounded() {
	[ -n "$1" ] || return 0
	kill "$1" 2> /dev/null || true
	_i=0
	while [ "$_i" -lt "$2" ]; do
		exited "$1" && break
		sleep 0.1
		_i=$((_i + 1))
	done
	kill -9 "$1" 2> /dev/null || true
	wait "$1" 2> /dev/null || true
}

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VMM="$ROOT/build/vmm/swm-vmm"
PPM_REGION="$ROOT/build/regress/ppm_region"
GRIM="$(command -v grim 2>/dev/null || true)"
SHOTS="$ROOT/regress/screenshots"

# foot's background inside the guest, a color the e2e can look for:
# a window that drew nothing and one that drew the wrong thing must
# not look alike from here.
VM_FOOT_COLOR=001122
# A real toolkit application from the volume, on a workspace of its
# own: a terminal proves the wire and the tile, but not that a guest
# can run a program with a menu bar, a toolbar and widgets drawn by a
# toolkit that speaks Wayland itself.  gvim is the light one the
# rootfs carries; the case skips rather than fails without it.
# name:workspace, one per application; the command and the key live in
# the config below.  Each gets a workspace of its own so its tile is
# the whole of one, and each is captured for review.
VM_APPS="gvim:3 galculator:4 mousepad:5"
# The locale the volumes are told to carry.  Not the host's: the test
# would then compare the host to itself, and on a box where LANG is
# unset it could not tell the guest reading its volume from a default
# compiled into the agent.
VM_LANG=xx_YY.UTF-8
# A second VM session given vm1's session_uid on purpose: one uid for
# two sessions is one session reading the other's files.  The
# compositor must refuse it by name before it is launched, and say so.
VM_TWIN=vmdup
VM_OUT_W=1280
VM_OUT_H=720
# The tile one window gets: the output inside the focus border.
VM_BORDER=4
VM_TILE_W=$((VM_OUT_W - 2 * VM_BORDER))
VM_TILE_H=$((VM_OUT_H - 2 * VM_BORDER))
WTYPE="$(command -v wtype 2>/dev/null || true)"

echo "=== VM session tests ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
# The blob, by the file name the signed index gives it: the config
# names it as the VM's kernel, so the launcher opens and hashes it
# and the VMM holds the bytes it maps to that digest.
BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] || skip "no guest-std blob in the index (make kernel)"
BLOB_SUM=$(sha256sum "$BLOBFILE" | cut -d' ' -f1)
BLOB_LEN=$(wc -c < "$BLOBFILE" | tr -d ' ')
command -v mkfs.xfs > /dev/null 2>&1 || skip "no mkfs.xfs (the guest's root needs a filesystem)"
command -v fallocate > /dev/null 2>&1 || skip "no fallocate (the volume tool allocates)"
# The volume is made from a real rootfs — the one check-container
# already asks for — with the terminal the guest runs and the xkb data
# its compositor compiles a keymap from; the tool that fills it needs
# root, so the whole suite does now.
sudo -n true 2> /dev/null || skip "no passwordless sudo (the volume tool mounts)"
cgroup_guard
ROOTFS="${ROOTFS:-$HOME/scrotwmos-root}"
[ -x "$ROOTFS/usr/bin/foot" ] || skip "no rootfs with foot at $ROOTFS (scripts/mkrootfs.sh)"
[ -d "$ROOTFS/usr/share/X11/xkb" ] || skip "no xkb data in $ROOTFS (xkeyboard-config)"
# Stale blobs boot a different-era agent and fail misleadingly; skip
# honestly instead (same guard as test_kernel.sh).
AGENT_SRCS="$ROOT/mk/agent.mk $ROOT/bin/scrotwmd/*.[ch] $ROOT/bin/scrotwmd/Makefile \
    $ROOT/bin/swm-wl/wlr-layer-shell-unstable-v1.xml \
    $ROOT/lib/libbus/* $ROOT/lib/libcompat/* \
    $ROOT/lib/libsession/session_uid.c $ROOT/lib/libsession/session_uid.h \
    $ROOT/kernel/fb_cmdline.c $ROOT/kernel/fb_cmdline.h \
    $ROOT/kernel/count.c $ROOT/kernel/count.h \
    $ROOT/kernel/modules.c $ROOT/kernel/modules.h \
    $ROOT/kernel/osrelease.c $ROOT/kernel/osrelease.h"
for _src in $AGENT_SRCS; do
	[ -f "$_src" ] || continue
	if [ "$_src" -nt "$ROOT/build/agent/scrotwmd" ]; then
		skip "the agent is older than $_src (make agent)"
	fi
done
for _src in "$ROOT/kernel"/* "$ROOT/kernel/keys"/* \
    "$ROOT/scripts/kconfig-check.sh" $AGENT_SRCS; do
	[ -f "$_src" ] || continue
	if [ "$_src" -nt "$ROOT/build/kernel/.indexed-guest-std" ]; then
		skip "kernel artifacts older than $_src (make kernel)"
	fi
done
# And the blob must carry the agent that is on disk: a rebuilt agent
# that never reached the blob boots a previous-era guest, and every
# assert about the guest then fails for the wrong reason.  By bytes:
# the agent rule touches an agent it found unchanged, and the blob's
# /init is copied only when its bytes change, mtime kept (Makefile).
cmp -s "$ROOT/build/agent/scrotwmd" "$ROOT/build/kernel/init" ||
    skip "the blob's /init is not the agent (make kernel)"
if [ "$ROOT/build/kernel/init" -nt "$ROOT/build/kernel/.indexed-guest-std" ]; then
	skip "the blob is older than its /init (make kernel)"
fi
[ -x "$SWM_WL" ] || skip "no swm-wl"

# AF_UNIX sun_path is 108 bytes; keep runtime dirs short.
WORKDIR=$(mktemp -d /tmp/swm-vm.XXXXXX)
[ -n "$WORKDIR" ] && [ -d "$WORKDIR" ] || exit 1
LOG="$WORKDIR/wm.log"
SERIAL="$WORKDIR/serial.log"
# Nothing started yet, but the trap goes on before anything is made:
# a volume step that fails or is interrupted must not leave WORKDIR.
WM_PID=""
WM_ROOT=""
SUDO_RAN=""
VOLDIR=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	kill_bounded "$WM_PID" 50
	# Interrupt during leg 2: the sudo job pid is recorded in
	# WM_ROOT; sudo forwards TERM to the root compositor.  Never
	# leave a root wlroots behind.
	kill_bounded "$WM_ROOT" 50
	if [ -n "$VOLDIR" ]; then
		rm -rf "$VOLDIR"	# ours: the dir and the volume
	fi
	if [ -n "$SUDO_RAN" ]; then
		sudo -n rm -rf "$WORKDIR" 2>/dev/null || rm -rf "$WORKDIR"
		# The children first: rmdir is not recursive, and with
		# two VMs there are two of them.  A leftover child left
		# the parent behind for the next run to trip over.
		for _cg in /sys/fs/cgroup/scrotwm/*; do
			[ -d "$_cg" ] || continue
			sudo -n rmdir "$_cg" 2> /dev/null || true
		done
		sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
	else
		rm -rf "$WORKDIR"
	fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The VM's disk: a file the launcher opens read-write and names in
# its record, an XFS the guest makes its root.  Made by the volume
# tool from the real rootfs, whose os-release the guest names and
# whose foot it runs.  The tool allocates its volume in full, as the
# design has it, and a rootfs of a couple of gigabytes wants four;
# that lives on a real disk under build/, not on the tmpfs WORKDIR is
# on (the sockets stay there: sun_path is short).  Both legs boot it,
# so the count leg 2 reads is the one leg 1 wrote.
mkdir -p "$ROOT/build/regress"
# A run killed outright leaves its four gigabytes behind; sweep them.
rm -rf "$ROOT"/build/regress/swm-vm.*
VOLDIR=$(mktemp -d "$ROOT/build/regress/swm-vm.XXXXXX")
DISK="$VOLDIR/disk.img"
DISK2="$VOLDIR/disk2.img"
SUDO_RAN=1
sudo -n env VOLUME_LANG="$VM_LANG" sh "$ROOT/scripts/mkvolume.sh" \
    "$ROOTFS" "$DISK2" 4G \
    > "$WORKDIR/mkvolume2.log" 2>&1 || {
	sed 's/^/    /' "$WORKDIR/mkvolume2.log"
	exit 1
}
sudo -n env VOLUME_LANG="$VM_LANG" sh "$ROOT/scripts/mkvolume.sh" \
    "$ROOTFS" "$DISK" 4G \
    > "$WORKDIR/mkvolume.log" 2>&1 || {
	sed 's/^/    /' "$WORKDIR/mkvolume.log"
	exit 1
}


# The VM owns workspace 2, not the one focused at startup: its window
# must land there, unhinted.  A fat focus border in a color the guest
# never paints, so the capture can tell the border from the window on
# every side.  No real seat headless: a band that grabbed the keyboard
# would eat every wtype key after the first refused spawn raises one,
# so no binding would fire; guru_grab off, as test_vm_switch has it.
cat > "$WORKDIR/swm.conf" <<EOF
bar_enabled		= 0
guru_grab		= 0
modkey			= Mod4
border_width		= $VM_BORDER
color_focus		= rgb:ff/00/00
wayland_output_width	= $VM_OUT_W
wayland_output_height	= $VM_OUT_H
session_isolation[vm1]	= vm
session_daemon[vm1]	= $VMM
session_kernel[vm1]	= $BLOBFILE
session_disk[vm1]	= $DISK
session_cpu_max[vm1]	= 150
session_uid[vm1]	= 500001
session_isolation[vm2]	= vm
session_daemon[vm2]	= $VMM
session_kernel[vm2]	= $BLOBFILE
session_disk[vm2]	= $DISK2
session_cpu_max[vm2]	= 150
session_uid[vm2]	= 500002
workspace_session[6]	= vm2
workspace_session[2]	= vm1
workspace_session[3]	= vm1
workspace_session[4]	= vm1
workspace_session[5]	= vm1
# ws 1 names nobody and is where the host-side term spawns; the
# default says so.  Unnamed with none set spawns nothing.
session_default		= host
program[term]		= touch $WORKDIR/spawned
bind[term]		= MOD+Shift+Return
program[gterm]		= sh -c 'echo swmid=\$(id -u):\$(id -g); exec foot -o colors-dark.background=$VM_FOOT_COLOR'
bind[gterm]		= MOD+Shift+f
program[genv]		= sh -c 'echo swmlang=\$LANG'
bind[genv]		= MOD+Shift+l
program[menu]		= sh -c 'touch $WORKDIR/menuspawn; exec wmenu-run'
program[latemenu]	= sh -c 'sleep 8; exec wmenu-run'
bind[latemenu]		= MOD+Shift+o
program[nomenu]		= swm-no-such-launcher
bind[nomenu]		= MOD+Shift+p
program[gvim]		= gvim -f --clean
bind[gvim]		= MOD+Shift+g
program[galculator]	= galculator
bind[galculator]	= MOD+Shift+c
program[mousepad]	= mousepad
bind[mousepad]		= MOD+Shift+m
bind[swap_main]		= MOD+Return
bind[mvws_1]		= MOD+Shift+1
bind[mvws_3]		= MOD+Shift+3
bind[ws_6]		= MOD+6
EOF

# The VMM's jail, from outside, as root:
# a mount, IPC, UTS and cgroup namespace of its own; a root of two mounts,
# a read-only tmpfs and a subset=pid proc, hidepid=invisible; no kvm group
# (/dev/kvm is a descriptor it holds), and not its own binary's descriptor
# (that was the exec's alone).  $1 the VMM's pid, $2 the session.
vmm_jail() {
	_p=$1
	_ok=1
	for _ns in mnt ipc uts cgroup; do
		[ "$(sudo -n readlink /proc/$_p/ns/$_ns)" != \
		    "$(sudo -n readlink /proc/1/ns/$_ns)" ] || {
			echo "    $2: $_ns namespace is the host's"; _ok=0; }
	done
	[ $_ok = 1 ] && pass "$2: the VMM has its own mnt, ipc, uts, cgroup namespaces" ||
	    fail "$2: the VMM shares a namespace with the host"
	_mi=$(sudo -n cat /proc/$_p/mountinfo 2>/dev/null)
	if [ "$(printf '%s\n' "$_mi" | wc -l)" = 2 ] &&
	    printf '%s\n' "$_mi" | grep -q ' / / ro,[^ ]* .*- tmpfs ' &&
	    printf '%s\n' "$_mi" | grep -q ' / /proc [^ ]*nosuid,nodev,noexec[^ ]* .*- proc proc .*hidepid=invisible.*subset=pid'; then
		pass "$2: the VMM's mounts are a read-only tmpfs and its own proc"
	else
		printf '%s\n' "$_mi" | sed 's/^/    /'
		fail "$2: the VMM's mounts are not its jail's"
	fi
	_kvm=$(getent group kvm | cut -d: -f3)
	_g=$(sudo -n sed -n 's/^Groups:[[:space:]]*//p' /proc/$_p/status)
	_fds=$(sudo -n ls -l /proc/$_p/fd 2>/dev/null)
	if ! printf ' %s ' "$_g" | grep -q " ${_kvm:-none} " &&
	    printf '%s\n' "$_fds" | grep -q ' -> /dev/kvm$' &&
	    ! printf '%s\n' "$_fds" | grep -q 'swm-vmm$'; then
		pass "$2: /dev/kvm a descriptor, no kvm group, no binary's fd"
	else
		echo "    groups: $_g"; printf '%s\n' "$_fds" | sed 's/^/    /'
		fail "$2: the VMM's groups or descriptors are wrong"
	fi
}

# The guest's compositor answers the bus, and what it puts on screen
# is its clients'.  The spawn key on the host's workspace runs on the
# host and nothing reaches the guest; on the VM's workspace it runs
# foot inside the guest — as the session's user, by the kernel's own
# account of the program; a client of the guest's own compositor,
# whose tile the host lays out, whose pixels the host composites,
# whose keys cross the wire without a keymap and reach the shell,
# whose window hides with its workspace — and a spawn there touches
# nothing on the host.  Separate asserts because each fails in a
# different place.  $1 names the leg.

vm_pixels() {
	if [ -z "$GRIM" ] || [ -z "$WTYPE" ] || [ ! -x "$PPM_REGION" ]; then
		skip_note "grim/wtype/ppm_region missing; the spawns, identity, tile, pixels, device, border, keys and hiding not asserted ($1)" 15
		return
	fi
	_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
	# Nothing mapped, nothing shipped: the guest has had OUTPUT_SIZE
	# for seconds and its compositor has sent no frame, because it has
	# no client to draw.  Host-side, so no serial line can fake it.
	if ! grep -q 'session vm1: first frame' "$LOG"; then
		pass "the guest's compositor ships no frame before a client maps ($1)"
	else
		grep 'first frame' "$LOG" | sed 's/^/    /'
		fail "the guest's compositor shipped a frame with no client ($1)"
	fi
	# Workspace 1, the host's, has no session: the spawn key runs its
	# program on the host, and does not go to the VM just because the
	# VM is the only session configured.  The program touches a file;
	# a new mtime is the proof, and the guest's serial, where its
	# compositor logs every spawn it is handed, must show none.
	_m0=$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k Return -m shift -m logo 2>>"$LOG" || true
	_i=0
	while [ $_i -lt 50 ]; do
		[ "$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)" != "$_m0" ] && break
		sleep 0.1
		_i=$((_i + 1))
	done
	if [ -e "$WORKDIR/spawned" ] && \
	    [ "$(stat -c %y "$WORKDIR/spawned")" != "$_m0" ] && \
	    ! grep -q 'spawn: ' "$SERIAL"; then
		pass "the spawn key on the host's workspace runs on the host ($1)"
	else
		grep -i 'spawn' "$LOG" "$SERIAL" | tail -3 | sed 's/^/    /'
		fail "the spawn key on the host's workspace went to the VM, or nowhere ($1)"
	fi
	_m1=$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)
	# The VM's workspace: the spawn key goes to the VM's session, and
	# the guest's compositor logs the command it was handed and runs
	# it from the volume.
	_wsn=$(nlog 'workspace 2 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>>"$LOG" || true
	# Wait for the switch, never sleep through it: the spawn below
	# goes wherever the focused workspace is, and losing this race
	# runs the guest's program on the host.  For a line that was not
	# already there — this workspace has been shown before.
	wait_more 'workspace 2 shown' "$LOG" "$_wsn" 100 || true
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k f -m shift -m logo 2>>"$LOG" || true
	if wait_log "spawn: .*foot" "$SERIAL" 300; then
		pass "the spawn key on the VM's workspace reaches the guest, which runs foot ($1)"
	else
		grep -i 'spawn' "$LOG" "$SERIAL" | tail -4 | sed 's/^/    /'
		fail "the spawn never reached the guest ($1)"
	fi
	# The outer sh says its own uid and gid — both the session's —
	# before it becomes foot: a program that is not the compositor,
	# reporting the kernel's answer, relayed through the compositor's
	# log under PID 1's prefix.  No-new-privileges is the compositor's,
	# asserted at boot and inherited across the fork and exec.
	if wait_log "swmid=$_uid:$_uid" "$SERIAL" 300; then
		pass "the guest's programs run as the session's user ($1)"
	else
		grep -E "swmid=|\] $_uid" "$SERIAL" | tail -4 | sed 's/^/    /'
		fail "the guest's programs do not run as the session's user ($1)"
	fi
	# foot's window, created inside the guest, reaches the host as a
	# surface of the VM's session, on the VM's workspace.
	if wait_log 'session vm1: surface 1 created' "$LOG" 300 && \
	    grep -q 'session vm1: surface 1 created .* on ws 2$' "$LOG"; then
		pass "foot's window reached the host, on the VM's workspace ($1)"
	else
		grep -E 'session vm1: surface|\[ERROR\]' "$LOG" "$SERIAL" | tail -6 | sed 's/^/    /'
		fail "foot's window never reached the host, or landed elsewhere ($1)"
	fi
	# The guest's compositor ships one frame the size of the output,
	# which the host slices per tile; and foot committed a buffer of
	# the tile's size, which is the guest's compositor having laid it
	# out where the host said.
	if wait_log "session vm1: first frame ${VM_OUT_W}x${VM_OUT_H} stride=$((VM_OUT_W * 4))" "$LOG" 100; then
		pass "the guest's compositor ships its frame at the output's size ($1)"
	else
		grep 'first frame' "$LOG" | sed 's/^/    /'
		fail "no frame of the output's size from the guest ($1)"
	fi
	# foot's frames after the first land where the first did: the host
	# sets the window's buffer again, not a new one a frame.
	if wait_log "session vm1: a window's buffer reused" "$LOG" 100; then
		pass "the host keeps one buffer for the window, frame to frame ($1)"
	else
		grep 'session vm1:' "$LOG" | tail -3 | sed 's/^/    /'
		fail "the host made a new buffer each frame ($1)"
	fi
	# foot rounds its window down to whole character cells, so its
	# committed size is a little under the tile; what proves the host's
	# tile reached the guest's compositor is the configured size on the
	# commit, and the pixel fill above proves foot took it.
	if wait_log "surface 1 committed [0-9]*x[0-9]* (configured ${VM_TILE_W}x${VM_TILE_H})" "$SERIAL" 100; then
		pass "the guest laid foot out in the tile the host gave it ($1)"
	else
		grep 'committed\|configure' "$SERIAL" | tail -3 | sed 's/^/    /'
		fail "the guest did not lay foot out in its tile ($1)"
	fi
	# Inside the border, foot's background nearly everywhere (its
	# prompt is the rest); on all four edges, the focus border's
	# color.  Retried: foot draws once its font is found, and a
	# capture can arrive a frame early.
	_ok=0
	_border=0
	_i=0
	while [ $_i -lt 30 ]; do
		env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
		    "$GRIM" -t ppm "$WORKDIR/shot.ppm" 2>>"$LOG" || true
		if "$PPM_REGION" -c "$VM_FOOT_COLOR" "$WORKDIR/shot.ppm" \
		    $((VM_BORDER + 2)) $((VM_BORDER + 2)) \
		    $((VM_OUT_W - VM_BORDER - 2)) $((VM_OUT_H - VM_BORDER - 2)) \
		    90 > "$WORKDIR/shot.txt" 2>&1; then
			_ok=1
			if "$PPM_REGION" -c ff0000 "$WORKDIR/shot.ppm" \
			    0 0 $VM_OUT_W $VM_BORDER 95 >> "$WORKDIR/shot.txt" 2>&1 && \
			    "$PPM_REGION" -c ff0000 "$WORKDIR/shot.ppm" \
			    0 $((VM_OUT_H - VM_BORDER)) $VM_OUT_W $VM_OUT_H 95 \
			    >> "$WORKDIR/shot.txt" 2>&1 && \
			    "$PPM_REGION" -c ff0000 "$WORKDIR/shot.ppm" \
			    0 0 $VM_BORDER $VM_OUT_H 95 >> "$WORKDIR/shot.txt" 2>&1 && \
			    "$PPM_REGION" -c ff0000 "$WORKDIR/shot.ppm" \
			    $((VM_OUT_W - VM_BORDER)) 0 $VM_OUT_W $VM_OUT_H 95 \
			    >> "$WORKDIR/shot.txt" 2>&1; then
				_border=1
				break
			fi
		fi
		_i=$((_i + 1))
		sleep 1
	done
	mkdir -p "$SHOTS"
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$GRIM" -t png "$SHOTS/vm_foot_$1.png" 2>>"$LOG" || true
	if [ "$_ok" -eq 1 ]; then
		pass "foot's pixels, drawn in the guest, are on the host's screen ($1)"
	else
		sed 's/^/    /' "$WORKDIR/shot.txt" 2>/dev/null
		fail "foot's pixels did not reach the screen ($1)"
	fi
	# Those pixels came through the guest's GPU device: its compositor
	# opened the device, and sent a frame, which it does only after the
	# device flushed it into the window.
	if grep -q '\[compositor vm1\] pixel window: on the GPU device' \
	    "$SERIAL" &&
	    grep -q '\[compositor vm1\].*first frame sent' "$SERIAL"; then
		pass "foot's frame went through the guest's GPU device ($1)"
	else
		grep 'pixel window\|first frame' "$SERIAL" | sed 's/^/    /'
		fail "foot's frame did not go through the guest's GPU device ($1)"
	fi
	if [ "$_border" -eq 1 ]; then
		pass "the focus border shows on all four sides ($1)"
	else
		sed 's/^/    /' "$WORKDIR/shot.txt" 2>/dev/null
		fail "the focus border is missing on a side ($1)"
	fi
	# A key typed into foot crosses the bus as a key alone: the
	# host's keymap rides as a descriptor, which the VM's wire cannot
	# carry, so the host does not send it there, and the guest never
	# has to refuse a map that arrived with nothing attached.  The
	# refusal, were it to come, is the compositor's ERROR line.
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" x 2>>"$LOG" || true
	sleep 1
	# Two halves of one fact: the keycode crosses, and no keymap does.
	# What the guest's client makes of the keycode is the guest's own
	# — its layout, not the host's — so that is not asserted here.
	if wait_log 'first key from the host: keycode' "$SERIAL" 100; then
		pass "a keycode typed on the host reaches the guest's compositor ($1)"
	else
		grep -i 'key' "$SERIAL" | tail -3 | sed 's/^/    /'
		fail "no keycode reached the guest ($1)"
	fi
	if ! grep -q '^vmm [0-9][0-9]*| \[compositor [a-z0-9_.-]*\] scrotwmd: \[ERROR\] \[[^]]*\] KEYMAP' "$SERIAL"; then
		pass "no keymap is sent down a wire that cannot carry it ($1)"
	else
		grep 'KEYMAP' "$SERIAL" | tail -2 | sed 's/^/    /'
		fail "a keymap was sent to the VM, or the guest refused one ($1)"
	fi
	# Back on the host's workspace, foot's window is hidden with the
	# VM's: none of its color anywhere in a capture, within a few
	# frames.  ppm_region answers 1 when the color's share is outside
	# the band, below one percent here; 0 is foot still on screen.
	_wsn=$(nlog 'workspace 1 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 1 -m logo 2>>"$LOG" || true
	wait_more 'workspace 1 shown' "$LOG" "$_wsn" 100 || true
	_hidden=0
	_i=0
	while [ $_i -lt 10 ]; do
		sleep 0.5
		env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
		    "$GRIM" -t ppm "$WORKDIR/shot1.ppm" 2>>"$LOG" || true
		"$PPM_REGION" -c "$VM_FOOT_COLOR" "$WORKDIR/shot1.ppm" \
		    0 0 $VM_OUT_W $VM_OUT_H 1 100 > "$WORKDIR/shot1.txt" 2>&1
		[ $? -eq 1 ] && _hidden=1 && break
		_i=$((_i + 1))
	done
	if [ "$_hidden" -eq 1 ]; then
		pass "foot's window hides with the VM's workspace ($1)"
	else
		sed 's/^/    /' "$WORKDIR/shot1.txt" 2>/dev/null
		fail "foot's window stayed on screen over the host's workspace ($1)"
	fi
	# The host's spawn key, on the VM's workspace, runs its touch in
	# the guest — the guest has no $WORKDIR, so the host's own file
	# keeps the mtime the host's spawn left it.  Back to ws 2 first:
	# the hide test above left the focus on ws 1.
	_wsn=$(nlog 'workspace 2 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>>"$LOG" || true
	wait_more 'workspace 2 shown' "$LOG" "$_wsn" 100 || true
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k Return -m shift -m logo 2>>"$LOG" || true
	if wait_log "spawn: .*touch" "$SERIAL" 100 && sleep 1 && \
	    [ "$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)" = "$_m1" ]; then
		pass "a spawn into the VM runs there and touches nothing on the host ($1)"
	else
		grep -i 'spawn' "$SERIAL" | tail -3 | sed 's/^/    /'
		fail "the spawn into the VM never ran there, or ran on the host ($1)"
	fi
}

unset LD_PRELOAD

# A real application from the volume, on a workspace of its own:
# spawned by the host's key, drawn by the guest's compositor, tiled
# and composited by the host.  A terminal is one surface of flat
# color; this is a toolkit drawing its own chrome, and the check is
# that the tile is not blank — a guest that maps a window and paints
# nothing passes every assert above and fails here.  $1 names the leg.
#
# Whether the toolkit applications can be driven at all.  vm_tiles
# moves the window vm_app spawns, so the two must answer the same
# question: guarding one on all three applications and the other on
# gvim alone let vm_tiles run with only foot on the workspace, where
# one window fills the output and "arrived tiled beside the one
# already there" and "the master swapped" are both true of the same
# unchanged pixels.
#
vm_menu_missing=0
[ -x "$ROOTFS/usr/bin/wmenu-run" ] || vm_menu_missing=1
vm_apps_missing=0
for _spec in $VM_APPS; do
	[ -x "$ROOTFS/usr/bin/$(echo "$_spec" | cut -d: -f1)" ] ||
	    vm_apps_missing=1
done

vm_app() {
	_leg="$1"
	if [ -z "$GRIM" ] || [ -z "$WTYPE" ] || [ ! -x "$PPM_REGION" ] ||
	    [ "$vm_apps_missing" -eq 1 ]; then
		skip_note "grim/wtype/ppm_region or an application missing; the toolkit applications not asserted ($_leg)" 9
		return
	fi
	_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
	for _spec in $VM_APPS; do
		_bin=$(echo "$_spec" | cut -d: -f1)
		_ws=$(echo "$_spec" | cut -d: -f2)
		case "$_bin" in
		gvim)		_key=g ;;
		galculator)	_key=c ;;
		mousepad)	_key=m ;;
		*)		_key=g ;;
		esac
		_wsn=$(nlog "workspace $_ws shown" "$LOG")
		env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
		    "$WTYPE" -M logo -k "$_ws" -m logo 2>>"$LOG" || true
		if ! wait_more "workspace $_ws shown" "$LOG" "$_wsn" 100; then
			fail "the compositor never showed ws $_ws for $_bin ($_leg)"
			fail "$_bin never reached the host ($_leg)"
			fail "$_bin painted nothing ($_leg)"
			continue
		fi
		pass "the compositor shows ws $_ws for $_bin ($_leg)"
		# What the tile looked like before the spawn.  The band
		# below has no color in it, so "not black" is a
		# statement about this application only if nothing was
		# there to begin with.
		env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
		    "$GRIM" -t ppm "$WORKDIR/app.ppm" 2>> "$LOG" || true
		# Blank is ppm_region answering "outside the band", which
		# is exit 1: a minimum of zero is not a band it accepts,
		# and exit 2 is an error, which must not read as blank.
		"$PPM_REGION" "$WORKDIR/app.ppm" \
		    $((VM_BORDER + 8)) $((VM_BORDER + 8)) \
		    $((VM_OUT_W - VM_BORDER - 8)) \
		    $((VM_OUT_H - VM_BORDER - 8)) \
		    5 100 > /dev/null 2>&1
		[ $? -eq 1 ] && _blank=0 || _blank=1
		env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
		    "$WTYPE" -M logo -M shift -k "$_key" -m shift -m logo \
		    2>>"$LOG" || true
		if wait_log "spawn: .*$_bin" "$SERIAL" 300 &&
		    wait_log "session vm1: surface .* on ws $_ws\$" "$LOG" 600; then
			pass "$_bin runs from the volume and reaches the host on ws $_ws ($_leg)"
		else
			grep -iE "spawn|surface" "$SERIAL" "$LOG" | tail -4 |
			    sed 's/^/    /'
			fail "$_bin never reached the host ($_leg)"
			fail "$_bin painted nothing ($_leg)"
			continue
		fi
		# Drawn, not merely mapped: a guest that maps a window and
		# paints nothing passes every assert above and fails here.
		_drawn=0
		_i=0
		while [ $_i -lt 30 ]; do
			env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
			    "$GRIM" -t ppm "$WORKDIR/app.ppm" 2>>"$LOG" || true
			if "$PPM_REGION" "$WORKDIR/app.ppm" \
			    $((VM_BORDER + 8)) $((VM_BORDER + 8)) \
			    $((VM_OUT_W - VM_BORDER - 8)) \
			    $((VM_OUT_H - VM_BORDER - 8)) \
			    40 100 > "$WORKDIR/app.txt" 2>&1; then
				_drawn=1
				break
			fi
			_i=$((_i + 1))
			sleep 1
		done
		mkdir -p "$SHOTS"
		env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
		    "$GRIM" -t png "$SHOTS/vm_${_bin}_$_leg.png" 2>>"$LOG" || true
		if [ "$_drawn" -eq 1 ] && [ "$_blank" -eq 0 ]; then
			pass "$_bin drew its window in the guest, on the host's screen ($_leg)"
		else
			echo "    ws was blank before the spawn: $_blank (0 = yes)"
			sed 's/^/    /' "$WORKDIR/app.txt" 2>/dev/null
			fail "$_bin painted nothing, or its workspace was not empty first ($_leg)"
		fi
	done
}

# Tiles the host moves: a guest's window is the host's to lay out, and
# the host's rules about where it may go are the host's alone — the
# guest is never asked.  foot joins gvim on one workspace so there are
# two tiles to reorder, the master swaps, and then the window is sent
# where it may go and refused where it may not.  $1 names the leg.
# How many times a pattern has appeared in a file so far.  grep -c
# prints 0 and exits 1 when it matches nothing, so the status is
# swallowed on its own line: "|| echo 0" after it appends a second
# line and the count stops being a number a test can compare.
nlog() {
	_c=$(grep -c "$1" "$2" 2> /dev/null || true)
	[ -n "$_c" ] || _c=0
	echo "$_c"
}

#
# The id of the newest layer surface a session created.  Counting
# lines answers "did something happen"; the seat questions below need
# "did it happen to this surface", and the id is how the compositor
# names one.  Empty when the session has made none.
#
last_layer_id() {
	sed -n "s/.*session $1: surface \([0-9][0-9]*\) created (layer .*/\1/p" \
	    "$2" | tail -1
}

#
# Wait until session $1 has created more layer surfaces than $3, then
# echo the newest one's id.  Empty, and nonzero, if none arrived
# within $4 tenths of a second.
#
wait_layer_id() {
	_wi=0
	while [ "$_wi" -lt "$4" ]; do
		if [ "$(nlog "session $1: surface .* created (layer" "$2")" \
		    -gt "$3" ]; then
			last_layer_id "$1" "$2"
			return 0
		fi
		sleep 0.1
		_wi=$((_wi + 1))
	done
	echo ""
	return 1
}

#
# The launcher is the guest's.
#
# MOD+p is a spawn binding like every other one — BINDKEYSPAWN in
# keybind.c, FN_SPAWN_CUSTOM, action_spawn_custom — so on a VM's
# workspace it takes the session route and the guest's compositor
# execs it.  What runs there reads the guest's PATH in its own
# process, which is the list; nothing about the host's installed
# software can reach it and nothing has to cross the wire to say so.
# That is the whole of the decision, and it is what these asserts
# hold: where the launcher runs, not what a launcher lists, which is
# wmenu's business and PATH's.
#
# The list itself is not read here.  Selecting an entry means typing
# one, and what the guest makes of a keycode is the guest's own until
# the keymap goes in band.
#
vm_menu() {
	if [ -z "$WTYPE" ]; then
		skip_note "wtype missing; the guest's launcher not asserted ($1)" 6
		return
	fi
	if [ "$vm_menu_missing" -eq 1 ]; then
		skip_note "no wmenu-run in the rootfs; the guest's launcher not asserted ($1)" 6
		return
	fi
	_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)

	# The VM's workspace, and a sentinel for the host: the program
	# bound on workspace 1 touches a file, so an unchanged mtime is
	# the proof that nothing ran here instead.  From workspace 1
	# first: which one the case before left showing is that case's
	# business (vm_pixels leaves 2, vm_tiles 3, and either may skip),
	# and a switch to the workspace already shown says nothing.
	_wsn=$(nlog 'workspace 1 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 1 -m logo 2>> "$LOG" || true
	wait_more 'workspace 1 shown' "$LOG" "$_wsn" 100 || true
	_wsn=$(nlog 'workspace 2 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>> "$LOG" || true
	if ! wait_more 'workspace 2 shown' "$LOG" "$_wsn" 100; then
		fail "the compositor never showed the VM's workspace ($1)"
		fail "the guest execs the launcher ($1)"
		fail "the launcher's window reaches the host ($1)"
		fail "a guest's program runs with the volume's locale ($1)"
		fail "a launcher that is not installed says so ($1)"
		return
	fi
	pass "the compositor shows the VM's workspace for the launcher ($1)"

	rm -f "$WORKDIR/menuspawn"
	_surf=$(nlog "session vm1: surface .* created (layer" "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k p -m logo 2>> "$LOG" || true

	# The guest's own compositor says what it was handed and what it
	# ran, on the serial, under PID 1's prefix.
	#
	# And the host ran nothing: the sentinel is in the command this
	# key is bound to, not in another key's.  $WORKDIR exists only
	# on the host, so the touch is a no-op in the guest and the
	# file's absence is the proof.  Checked against the file the
	# key under test would create, because a sentinel some other
	# binding writes is not evidence about this one.
	if wait_log "spawn: .*wmenu-run" "$SERIAL" 300 &&
	    [ ! -e "$WORKDIR/menuspawn" ]; then
		pass "the guest execs the launcher, and the host runs nothing ($1)"
	else
		grep -iE "spawn" "$SERIAL" | tail -4 | sed 's/^/    /'
		[ -e "$WORKDIR/menuspawn" ] &&
		    echo "    the host ran the launcher: $WORKDIR/menuspawn exists"
		fail "the launcher did not run in the guest, or the host ran it ($1)"
	fi

	# A launcher is a layer-shell client, so what arrives is an
	# overlay: focused, so the keys reach it, and on the session's
	# own workspace, because a dock is a window.  That is the surface kind a session
	# can hand the compositor to read a workspace that is not there,
	# and the guest's own menu is what produces one.
	_i=0
	_got=0
	while [ $_i -lt 300 ]; do
		[ "$(nlog "session vm1: surface .* created (layer" \
		    "$LOG")" -gt "$_surf" ] && _got=1 && break
		sleep 0.1
		_i=$((_i + 1))
	done
	if [ "$_got" -eq 1 ]; then
		pass "the launcher's overlay reaches the host from the guest ($1)"
	else
		grep -E "session vm1: surface|exited with status" "$LOG" |
		    tail -4 | sed 's/^/    /'
		grep -iE "wmenu|spawn: child exec|exited with status" "$SERIAL" |
		    tail -4 | sed 's/^/    /'
		fail "the launcher drew nothing the host received ($1)"
	fi

	# The launcher is a window on the workspace it was opened on, so
	# it hides when that workspace leaves and comes back with it —
	# the same as the terminal beside it, because it is the same
	# code.  vm1 runs on four workspaces, and this is deliberately
	# the pair that tests it: 2 and 3 both name vm1, so the guest is
	# still running and still rendering either way, and the launcher
	# still goes with workspace 2, because it belongs to a workspace
	# and not to the guest.
	#
	# BUS_STATE_HIDDEN is 0x08 and the guest's own compositor logs
	# the configure it receives, so the serial says whether the host
	# hid it — the guest's word for what the host did to it.
	_hid=$(nlog "configure .* states=0x[0-9a-f]*[89a-f]$" "$SERIAL")
	_wsn=$(nlog 'workspace 3 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 3 -m logo 2>> "$LOG" || true
	if ! wait_more 'workspace 3 shown' "$LOG" "$_wsn" 100; then
		fail "the compositor never showed the VM's other workspace ($1)"
	elif wait_more "configure .* states=0x[0-9a-f]*[89a-f]$" "$SERIAL" \
	    "$_hid" 100; then
		pass "the launcher hides with the workspace it was opened on ($1)"
	else
		grep -E "configure .* states=" "$SERIAL" | tail -3 |
		    sed 's/^/    /'
		fail "the launcher stayed up after its workspace left ($1)"
	fi
	_wsn=$(nlog 'workspace 2 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>> "$LOG" || true
	wait_more 'workspace 2 shown' "$LOG" "$_wsn" 100 || true

	# The guest's programs run with the guest's environment.  A VM
	# takes no session_env — the key would reach the VMM on the
	# host's side and never the userland — so LANG comes from the
	# volume's own /etc/locale.conf, read in the guest.
	# What the volume tool was told to write, which nothing else on
	# the box produces.
	_lang="$VM_LANG"
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k l -m shift -m logo 2>> "$LOG" || true
	if wait_log "swmlang=$_lang" "$SERIAL" 300; then
		pass "a guest's program runs with the locale its volume names ($1)"
	else
		echo "    the volume was given LANG=$_lang"
		grep -i "swmlang" "$SERIAL" | tail -3 | sed 's/^/    /'
		fail "the guest did not give its programs the volume's locale ($1)"
	fi

	# A guest without a launcher is not silent.  sh says the command
	# was not found and the compositor's reaper says the status, both
	# relayed under the guest's prefix.
	_127=$(nlog "exited with status 127" "$SERIAL")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k p -m shift -m logo 2>> "$LOG" || true
	_i=0
	_gone=0
	while [ $_i -lt 300 ]; do
		[ "$(nlog "exited with status 127" "$SERIAL")" -gt "$_127" ] &&
		    _gone=1 && break
		sleep 0.1
		_i=$((_i + 1))
	done
	if [ "$_gone" -eq 1 ] &&
	    wait_log "swm-no-such-launcher" "$SERIAL" 100; then
		pass "a launcher that is not installed says so, and says 127 ($1)"
	else
		grep -iE "no-such-launcher|status 127" "$SERIAL" | tail -3 |
		    sed 's/^/    /'
		fail "a missing launcher failed silently ($1)"
	fi
}

#
# Two VMs, two workspaces.
#
# Nothing in the launch path is VM-specific — every session goes
# through session_bus_launch and the disk, the kernel and the uid are
# all per-session config — so this asks whether that is true rather
# than assuming it.  Two guests, each with its own volume, its own
# fold of its own name, and a workspace of its own: what the key
# reaches is decided by which workspace is showing, and one guest
# must not hear the other's.
#
vm_two() {
	# vm_two drives the launcher too, so it must answer the same
	# question vm_menu does: guarding one on the launcher and the
	# other on wtype alone made a missing package a hard failure
	# here and an honest skip there.
	if [ -z "$WTYPE" ] || [ "$vm_menu_missing" -eq 1 ]; then
		skip_note "wtype or wmenu-run missing; the second VM not asserted ($1)" 8
		return
	fi
	_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)

	# Wait for the second guest before reading a byte about it.  The
	# suite waits on vm1's launch and handshake and never on vm2's;
	# what stood in for it was the minutes the earlier cases spend,
	# which is not a wait, and the first case to run faster than a
	# boot would read an empty log and blame the compositor.
	if ! wait_log 'session vm2: launched (pid' "$LOG" 1200 ||
	    ! wait_log 'session vm2: handshake ok' "$LOG" 300; then
		grep 'session vm2' "$LOG" | tail -4 | sed 's/^/    /'
		fail "the second VM never launched or never handshook ($1)"
		fail "each guest is its own user ($1)"
		fail "the compositor shows the second VM's workspace ($1)"
		fail "a spawn reaches one guest and not the other ($1)"
		fail "an overlay from a guest not on screen is refused ($1)"
		return
	fi
	pass "the second VM launched and handshook ($1)"

	# Both booted, and each is its own user: the session_uid is said
	# in the config, so each guest is exactly the number it was given
	# (vm1=500001, vm2=500002) and neither guest is the other.
	_u1=$(sed -n 's/^swm-wl: session vm1: user vm1 uid \([0-9]*\)$/\1/p' \
	    "$LOG" | head -1)
	_u2=$(sed -n 's/^swm-wl: session vm2: user vm2 uid \([0-9]*\)$/\1/p' \
	    "$LOG" | head -1)
	if [ "$_u1" = 500001 ] && [ "$_u2" = 500002 ] &&
	    grep -q "^vmm [0-9][0-9]*| guest-std vm1 compositor uid $_u1 gid $_u1 nnp 1 bnd 0" \
	    "$SERIAL" &&
	    grep -q "^vmm [0-9][0-9]*| guest-std vm2 compositor uid $_u2 gid $_u2 nnp 1 bnd 0" \
	    "$SERIAL"; then
		pass "two guests boot, each as its own user ($1)"
	else
		echo "    vm1 uid=$_u1 vm2 uid=$_u2"
		grep "guest-std compositor" "$SERIAL" | tail -3 | sed 's/^/    /'
		fail "the two guests did not both boot as themselves ($1)"
	fi

	# A spawn goes to the guest whose workspace is showing, and to
	# that one only.  Each guest's compositor logs every spawn it is
	# handed, and both log to the same serial, so a spawn the other
	# guest heard would be in it.
	# One line per spawn, not three: the compositor says it was
	# handed the command, says the pid it forked, and the child's
	# own exec line comes back up the log pipe with the command in
	# its prefix.  Only the middle one is once per spawn.
	_n1=$(nlog "spawn: child pid [0-9]*: .*wmenu-run" "$SERIAL")
	_wsn=$(nlog 'workspace 6 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 6 -m logo 2>> "$LOG" || true
	if ! wait_more 'workspace 6 shown' "$LOG" "$_wsn" 100; then
		fail "the compositor never showed the second VM's workspace ($1)"
		fail "a spawn reaches one guest and not the other ($1)"
		fail "an overlay from a guest not on screen is refused ($1)"
		return
	fi
	pass "the compositor shows the second VM's workspace ($1)"

	_o2=$(nlog "session vm2: surface .* created (layer" "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k p -m logo 2>> "$LOG" || true
	_i=0
	_got=0
	while [ $_i -lt 300 ]; do
		[ "$(nlog "session vm2: surface .* created (layer" \
		    "$LOG")" -gt "$_o2" ] && _got=1 && break
		sleep 0.1
		_i=$((_i + 1))
	done
	# One more launcher on the serial, not two: the guest that was
	# not showing was not asked.
	_n2=$(nlog "spawn: child pid [0-9]*: .*wmenu-run" "$SERIAL")
	if [ "$_got" -eq 1 ] && [ "$_n2" -eq $((_n1 + 1)) ]; then
		pass "a spawn reaches the guest whose workspace is showing, and no other ($1)"
	else
		echo "    overlay from vm2: $_got; launchers on the serial: $_n1 -> $_n2"
		grep "session vm2: surface" "$LOG" | tail -3 | sed 's/^/    /'
		fail "the spawn missed the second guest, or both guests heard it ($1)"
	fi

	# An overlay from the guest the user is not looking at does not
	# reach the user.  A dock is a window and goes where the
	# session's windows go — its own workspace — so one raised while
	# that workspace is off screen is created there, hidden, and
	# takes no seat.  A guest need not be compromised to raise one:
	# any layer-shell client in its rootfs does it by starting, and a
	# launcher is one.
	#
	# Started on vm2's workspace with a delay, so the surface is
	# created after the user has looked away — which is the shape of
	# the thing, and the only way to ask a guest for a surface at a
	# moment its workspace is not showing.
	_ov=$(nlog "session vm2: surface .* created (layer" "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k o -m shift -m logo 2>> "$LOG" || true
	_wsn=$(nlog 'workspace 2 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>> "$LOG" || true
	if ! wait_more 'workspace 2 shown' "$LOG" "$_wsn" 100; then
		fail "the compositor never returned to the first VM's workspace ($1)"
		return
	fi
	# By id, not by count.  The question is what became of the
	# surface this raised; a count answers it only for as long as no
	# earlier case in the run leaves one of its own behind.
	_oid=$(wait_layer_id vm2 "$LOG" "$_ov" 250)
	sleep 1
	if [ -n "$_oid" ] &&
	    grep -q "session vm2: surface $_oid created (layer .*not on screen" \
	    "$LOG" &&
	    ! grep -q "session vm2: surface $_oid has the seat" "$LOG"; then
		pass "an overlay from the guest that is not on screen takes no seat ($1)"
	else
		echo "    the new vm2 layer surface: '${_oid:-none}'"
		grep -E "session vm2: surface .*(created \(layer|the seat)" \
		    "$LOG" | tail -4 | sed 's/^/    /'
		fail "a guest not on screen took the seat ($1)"
	fi

	# The same, with the user on a workspace no session owns.  This
	# is the case that matters most and the one the check above
	# cannot reach: the user's own windows live on unassigned
	# workspaces — workspace 1 is where a session starts — and a
	# rule that asked "does the workspace on screen accept this
	# session" answered yes for every one of them, an unassigned
	# workspace accepting everybody by construction.  A dock goes
	# where its session's windows go, so vm2's lands on vm2's
	# workspace whatever is on screen, and takes no seat while that
	# workspace is off it.
	_ov=$(nlog "session vm2: surface .* created (layer" "$LOG")
	_wsn=$(nlog 'workspace 6 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 6 -m logo 2>> "$LOG" || true
	wait_more 'workspace 6 shown' "$LOG" "$_wsn" 100 || true
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k o -m shift -m logo 2>> "$LOG" || true
	_wsn=$(nlog 'workspace 1 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 1 -m logo 2>> "$LOG" || true
	if ! wait_more 'workspace 1 shown' "$LOG" "$_wsn" 100; then
		fail "the compositor never showed the host's own workspace ($1)"
		fail "a guest takes no seat while the user is on a workspace no session owns ($1)"
		fail "an overlay on its own workspace leaves with it ($1)"
		return
	fi
	pass "the compositor shows a workspace no session owns ($1)"
	_oid=$(wait_layer_id vm2 "$LOG" "$_ov" 250)
	sleep 1
	if [ -n "$_oid" ] &&
	    grep -q "session vm2: surface $_oid created (layer .*on ws 6, not on screen" \
	    "$LOG" &&
	    ! grep -q "session vm2: surface $_oid has the seat" "$LOG"; then
		pass "a guest takes no seat while the user is on a workspace no session owns ($1)"
	else
		echo "    the new vm2 layer surface: '${_oid:-none}'"
		grep -E "session vm2: surface .*(created \(layer|the seat)" \
		    "$LOG" | tail -4 | sed 's/^/    /'
		fail "a guest put an overlay on the user's own workspace, or took the seat ($1)"
	fi

	# And an overlay does not outlive the workspace it is on.  It is
	# in the winlist, so the workspace switch hides it with
	# everything else on that workspace — no separate sweep, no
	# second rule that could disagree with the first.  Before it was
	# a window it was in no list, so nothing could take it down, and
	# it stayed topmost over every other workspace for the life of
	# the compositor, reading the pointer over whatever came next.
	_wsn=$(nlog 'workspace 6 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 6 -m logo 2>> "$LOG" || true
	if ! wait_more 'workspace 6 shown' "$LOG" "$_wsn" 100; then
		fail "an overlay on its own workspace leaves with it ($1)"
		return
	fi
	_ov=$(nlog "session vm2: surface .* created (layer" "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k p -m logo 2>> "$LOG" || true
	_oid=$(wait_layer_id vm2 "$LOG" "$_ov" 300)
	# Its workspace is the one on screen, so it holds the seat.
	# That is the state this case needs before it can ask what
	# happens when the workspace leaves.
	_i=0
	_had=0
	while [ $_i -lt 100 ]; do
		[ -n "$_oid" ] &&
		    grep -q "session vm2: surface $_oid has the seat" "$LOG" &&
		    _had=1 && break
		sleep 0.1
		_i=$((_i + 1))
	done
	_wsn=$(nlog 'workspace 1 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 1 -m logo 2>> "$LOG" || true
	wait_more 'workspace 1 shown' "$LOG" "$_wsn" 100 || true
	sleep 1
	# The overlay went with workspace 6, and was told so.  This
	# reads that surface losing the seat, not a count of somebody
	# else's staying still: a guest whose workspace left and was
	# never told keeps a focused caret blinking for keys that have
	# stopped coming.
	if [ "$_had" -eq 1 ] &&
	    grep -q "session vm2: surface $_oid gave up the seat" "$LOG"; then
		pass "an overlay on its own workspace leaves with it ($1)"
	else
		echo "    the vm2 layer surface: '${_oid:-none}'; took the seat=$_had"
		grep -E "session vm2: surface .*(created \(layer|the seat)" \
		    "$LOG" | tail -5 | sed 's/^/    /'
		fail "an overlay stayed up over another workspace ($1)"
	fi
}

vm_tiles() {
	if [ -z "$GRIM" ] || [ -z "$WTYPE" ] || [ ! -x "$PPM_REGION" ] ||
	    [ "$vm_apps_missing" -eq 1 ]; then
		skip_note "grim/wtype/ppm_region or an application missing; the tile moves not asserted ($1)" 5
		return
	fi
	_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
	_k() {
		env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
		    "$WTYPE" "$@" 2>>"$LOG" || true
	}
	_half() {
		env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
		    "$GRIM" -t ppm "$WORKDIR/tile.ppm" 2>> "$LOG" || return 2
		"$PPM_REGION" -c "$2" "$WORKDIR/tile.ppm" "$3" 40 "$4" \
		    $((VM_OUT_H - 40)) "$5" 100 > "$WORKDIR/tile.txt" 2>&1
	}

	# foot is on the VM's first workspace; send it to gvim's.  Both
	# belong to the same session, so this one is allowed.
	_wsn=$(nlog 'workspace 2 shown' "$LOG")
	_k -M logo -k 2 -m logo
	wait_more 'workspace 2 shown' "$LOG" "$_wsn" 100 || true
	_k -M logo -M shift -k 3 -m shift -m logo
	if wait_log 'window moved from workspace 2 to workspace 3' "$LOG" 100; then
		pass "a window moves between two workspaces of the same session ($1)"
	else
		grep -i 'mvws\|moved from' "$LOG" | tail -3 | sed 's/^/    /'
		fail "the window did not move between the session's workspaces ($1)"
		# Every assert this function still owes, so a real
		# failure is reported as itself and not as a plan that
		# did not add up.
		fail "the window left the workspace it was moved from ($1)"
		fail "the window arrived, tiled beside the one already there ($1)"
		fail "swapping the master moves the tile to the other half ($1)"
		fail "a guest's window may not be moved to the host's workspace ($1)"
		return
	fi

	# It left: the workspace it came from has none of its color.
	# ppm_region answers 0 when the share is inside the band and 1
	# when it is outside, so absence is the 1 — and 2, which is a
	# capture that failed, is neither and must not read as absence.
	_wsn=$(nlog 'workspace 2 shown' "$LOG")
	_k -M logo -k 2 -m logo
	wait_more 'workspace 2 shown' "$LOG" "$_wsn" 100 || true
	_left=0
	_i=0
	while [ $_i -lt 20 ]; do
		_half left "$VM_FOOT_COLOR" 0 "$VM_OUT_W" 1
		if [ $? -eq 1 ]; then
			_left=1
			break
		fi
		sleep 0.5
		_i=$((_i + 1))
	done
	if [ "$_left" -eq 1 ]; then
		pass "the window left the workspace it was moved from ($1)"
	else
		sed 's/^/    /' "$WORKDIR/tile.txt" 2>/dev/null
		fail "the window is still on the workspace it left ($1)"
	fi

	# It arrived, beside gvim, and the two are tiled side by side:
	# one half carries foot's color and the other does not.
	_wsn=$(nlog 'workspace 3 shown' "$LOG")
	_k -M logo -k 3 -m logo
	wait_more 'workspace 3 shown' "$LOG" "$_wsn" 100 || true
	_arrived=0
	_i=0
	while [ $_i -lt 20 ]; do
		if _half right "$VM_FOOT_COLOR" $((VM_OUT_W / 2)) \
		    "$VM_OUT_W" 60; then
			_arrived=1
			break
		fi
		sleep 0.5
		_i=$((_i + 1))
	done
	mkdir -p "$SHOTS"
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$GRIM" -t png "$SHOTS/vm_tiled_$1.png" 2>>"$LOG" || true
	if [ "$_arrived" -eq 1 ]; then
		pass "the window arrived, tiled beside the one already there ($1)"
	else
		sed 's/^/    /' "$WORKDIR/tile.txt" 2>/dev/null
		fail "the window did not arrive where it was sent ($1)"
	fi

	# Swap the master: the two tiles change places, so the half that
	# carried foot's color is the other one.
	_k -M logo -k Return -m logo
	_swapped=0
	_i=0
	while [ $_i -lt 20 ]; do
		if _half left "$VM_FOOT_COLOR" 0 $((VM_OUT_W / 2)) 60; then
			_swapped=1
			break
		fi
		sleep 0.5
		_i=$((_i + 1))
	done
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$GRIM" -t png "$SHOTS/vm_swapped_$1.png" 2>>"$LOG" || true
	if [ "$_swapped" -eq 1 ]; then
		pass "swapping the master moves the tile to the other half ($1)"
	else
		sed 's/^/    /' "$WORKDIR/tile.txt" 2>/dev/null
		fail "the master swap did not move the tile ($1)"
	fi

	# And the one it may not make: workspace 1 is the host's, not the
	# VM's, so the guest's window may not go there.  The host refuses
	# it by name -- session_default's, host, which owns every unnamed
	# workspace -- and the window stays where it was.
	_k -M logo -M shift -k 1 -m shift -m logo
	sleep 1
	if grep -q "mvws: cannot move across sessions (vm1 -> host)" "$LOG" &&
	    ! grep -q 'window moved from workspace 3 to workspace 1' "$LOG"; then
		pass "a guest's window may not be moved to the host's workspace ($1)"
	else
		grep -i 'mvws\|moved from' "$LOG" | tail -3 | sed 's/^/    /'
		fail "a guest's window escaped to a workspace of another session ($1)"
	fi
}

# ── A colliding config is refused before anything launches ──────────
# Two VM sessions whose names fold to one uid (session_uid) are one
# identity in two guests: a config error, and fatal, caught before a
# session launches so a running compositor never comes down with it.
echo "--- collision: two VM sessions given one session_uid ---"
CDIR=$(mktemp -d "$WORKDIR/coll.XXXXXX")
cat > "$CDIR/swm.conf" <<EOF
bar_enabled		= 0
session_default		= host
session_isolation[vm1]	= vm
session_daemon[vm1]	= $VMM
session_kernel[vm1]	= $BLOBFILE
session_disk[vm1]	= $DISK
session_uid[vm1]	= 500001
session_isolation[$VM_TWIN]	= vm
session_daemon[$VM_TWIN]	= $VMM
session_kernel[$VM_TWIN]	= $BLOBFILE
session_disk[$VM_TWIN]	= $DISK
session_uid[$VM_TWIN]	= 500001
workspace_session[2]	= vm1
workspace_session[3]	= $VM_TWIN
EOF
timeout 30 env WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$CDIR" \
    "$SWM_WL" -f "$CDIR/swm.conf" > "$CDIR/out.log" 2>&1
_crc=$?
# config_fatal's 122 (PRIVSEP_EXIT_CONFIG), not merely non-zero:
# timeout(1) exits 124 when it kills a process, and 124 is non-zero, so
# "-ne 0" would let a compositor that printed the refusal and then failed
# to exit pass a case whose whole property is that it exits.
if [ "$_crc" -eq 122 ] && \
    grep -q "share session_uid .*; give each its own" "$CDIR/out.log" && \
    ! grep -q 'session vm1: launched' "$CDIR/out.log" && \
    ! grep -q 'Running on Wayland display' "$CDIR/out.log" && \
    [ -z "$(ls -A "$CDIR" 2>/dev/null | grep '^wayland-')" ]; then
	pass "two VM sessions on one session_uid refuse the compositor before it has a socket"
else
	echo "    exit=$_crc"
	grep -iE 'session_uid|launched|isolation' "$CDIR/out.log" | sed 's/^/    /'
	fail "a colliding config did not refuse to start"
fi
# An isolated session with no session_uid is refused before anything
# launches.  The compositor's check runs at startup, before the display
# socket exists, so refusing one never takes a started compositor down.
NDIR=$(mktemp -d "$WORKDIR/nouid.XXXXXX")
cat > "$NDIR/swm.conf" <<EOF
bar_enabled		= 0
session_default		= host
session_isolation[vm1]	= vm
session_daemon[vm1]	= $VMM
session_kernel[vm1]	= $BLOBFILE
session_disk[vm1]	= $DISK
workspace_session[2]	= vm1
EOF
timeout 30 env WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$NDIR" \
    "$SWM_WL" -f "$NDIR/swm.conf" > "$NDIR/out.log" 2>&1
_nrc=$?
if [ "$_nrc" -eq 122 ] && \
    grep -q "session vm1: session_uid is required for an isolated session" \
    "$NDIR/out.log" && \
    ! grep -q 'session vm1: launched' "$NDIR/out.log" && \
    [ -z "$(ls -A "$NDIR" 2>/dev/null | grep '^wayland-')" ]; then
	pass "an isolated session with no session_uid refuses before it has a socket"
else
	echo "    exit=$_nrc"
	grep -iE 'session_uid|launched' "$NDIR/out.log" | sed 's/^/    /'
	fail "a VM with no session_uid did not refuse to start"
fi
rm -rf "$NDIR"

# A session_uid below the floor is refused at parse time, by name, and
# the config does not start.  The floor keeps a session off a system
# account's number; (uid_t)-1, the ceiling, is refused the same way.
FDIR=$(mktemp -d "$WORKDIR/floor.XXXXXX")
cat > "$FDIR/swm.conf" <<EOF
bar_enabled		= 0
session_default		= host
session_isolation[vm1]	= vm
session_daemon[vm1]	= $VMM
session_kernel[vm1]	= $BLOBFILE
session_disk[vm1]	= $DISK
session_uid[vm1]	= 499999
workspace_session[2]	= vm1
EOF
timeout 30 env WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$FDIR" \
    "$SWM_WL" -f "$FDIR/swm.conf" > "$FDIR/out.log" 2>&1
_frc=$?
if [ "$_frc" -eq 122 ] && \
    grep -q "invalid session_uid: 499999" "$FDIR/out.log" && \
    ! grep -q 'session vm1: launched' "$FDIR/out.log" && \
    [ -z "$(ls -A "$FDIR" 2>/dev/null | grep '^wayland-')" ]; then
	pass "a session_uid below the floor is refused at parse time, nothing launches"
else
	echo "    exit=$_frc"
	grep -iE 'session_uid|launched' "$FDIR/out.log" | sed 's/^/    /'
	fail "a below-floor session_uid was accepted, or the config started"
fi
rm -rf "$FDIR"

# A VM takes no session_env.  It would reach the VMM on the host's
# side of the boundary and never the guest's userland, so a key that
# silently did nothing is refused by name instead.
EDIR=$(mktemp -d "$WORKDIR/env.XXXXXX")
cat > "$EDIR/swm.conf" <<EOF
bar_enabled		= 0
session_default		= host
session_isolation[vm1]	= vm
session_daemon[vm1]	= $VMM
session_kernel[vm1]	= $BLOBFILE
session_disk[vm1]	= $DISK
session_env[vm1]	= LANG=en_US.UTF-8
session_uid[vm1]	= 500001
workspace_session[2]	= vm1
EOF
timeout 30 env WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$EDIR" \
    "$SWM_WL" -f "$EDIR/swm.conf" > "$EDIR/out.log" 2>&1
_erc=$?
# Refused by session_config_validate, which every driver reaches, so
# the rule holds wherever a session is launched from and not only
# where this compositor happens to walk its config.  The launch then
# fails, and a session that fails to launch is skipped, not fatal
# (c5cf577): its workspace refuses spawns in ws_spawn_session, so it
# never runs on the host, and the dom0 and every other session stay
# up.  So the compositor is still running when timeout(1) ends it:
# exit 124 exactly, the refusal by name, the skip, and no launch.
if [ "$_erc" -eq 124 ] &&
    grep -q "vm sessions take no session_env" "$EDIR/out.log" &&
    grep -q "session vm1: launch failed .* skipping" "$EDIR/out.log" &&
    ! grep -q 'session vm1: launched' "$EDIR/out.log"; then
	pass "a VM session with session_env is refused and skipped, nothing launches"
else
	echo "    exit=$_erc"
	grep -iE 'session_env|launch' "$EDIR/out.log" | sed 's/^/    /'
	fail "session_env on a VM was accepted, or the VM launched anyway"
fi

# The control: two VM names that fold apart must not be refused.
# Without this a pre-pass that refused any two VM sessions at all
# would pass every case above.
# Two VM sessions that fold apart, and no daemon for them: the
# compositor must refuse them for the daemon they lack, never for a
# fold — and refusing at all is what lets this case end, since a
# config it accepts would leave it in its event loop for good.
cat > "$CDIR/ok.conf" <<EOF
bar_enabled		= 0
session_default		= host
session_isolation[vm1]	= vm
session_kernel[vm1]	= $BLOBFILE
session_uid[vm1]	= 500001
session_isolation[vm2]	= vm
session_kernel[vm2]	= $BLOBFILE
session_uid[vm2]	= 500002
workspace_session[2]	= vm1
workspace_session[3]	= vm2
EOF
timeout 60 env WLR_BACKENDS=headless WLR_RENDERER=pixman \
    XDG_RUNTIME_DIR="$CDIR" \
    "$SWM_WL" -f "$CDIR/ok.conf" > "$CDIR/ok.log" 2>&1
if [ -s "$CDIR/ok.log" ] && grep -q 'requires session_daemon' "$CDIR/ok.log" &&
    ! grep -q "share session_uid" "$CDIR/ok.log"; then
	pass "two VM sessions with distinct uids are not refused for the uid"
else
	grep 'share session_uid' "$CDIR/ok.log" | sed 's/^/    /'
	fail "the uid check refuses sessions that do not collide"
fi

rm -rf "$CDIR"

# ── Leg 1: unprivileged, driver none ────────────────────────────────

echo "--- leg 1: driver none (unprivileged) ---"

# Streams stay apart on purpose: the VMM's guest serial rides the
# compositor's inherited stdout, warnx rides stderr, and two writers
# on one fd tear each other's lines mid-grep.
WLR_BACKENDS=headless WLR_RENDERER=pixman XDG_RUNTIME_DIR="$WORKDIR" \
    "$SWM_WL" -f "$WORKDIR/swm.conf" > "$SERIAL" 2> "$LOG" &
WM_PID=$!

if wait_log 'session vm1: launched (pid' "$LOG" 1200; then
	pass "vm session launched through the compositor"
else
	tail -5 "$LOG" | sed 's/^/    /'
	fail "vm session did not launch"
fi

# The launcher's record: the kernel it opened, at its length and with
# sha256sum's digest, and the disk by name; and the VMM's own word
# that it was held to that digest, or the launch above would have
# failed.
# The user the guest runs as is in the record too — the session_uid
# said in the config (vm1=500001) — and the VMM's command line carries
# the same number to the guest.
_uid=$(sed -n 's/.*session vm1: user vm1 uid \([0-9][0-9]*\)$/\1/p' "$LOG" | head -1)
if grep -q "session vm1: kernel $BLOBFILE $BLOB_LEN bytes sha256=$BLOB_SUM\$" "$LOG" && \
    grep -q "session vm1: disk $DISK " "$LOG" && \
    grep -q "booting kernel fd [0-9]* (held to the launcher's digest)" "$LOG" && \
    [ "$_uid" = 500001 ] && \
    grep -q "^swm-vmm: cmdline: .* swm_user=vm1:$_uid:$_uid\$" "$LOG"; then
	pass "the launcher's record names the kernel with sha256sum's digest, the disk and the user (none)"
else
	grep -E 'session vm1: (kernel|initrd|disk|user)|swm-vmm: cmdline' "$LOG" | sed 's/^/    /'
	fail "the launcher's record is wrong or missing (none)"
fi

# The compositor's own handshake answered by the guest agent, and the
# agent's serial line lands in the shared log (the VMM inherits the
# compositor's stdout/stderr).
if wait_log 'session vm1: handshake ok' "$LOG" 100; then
	pass "guest agent answered the bus handshake"
else
	tail -8 "$LOG" | sed 's/^/    /'
	fail "no handshake from the guest agent"
fi
if wait_log '\[compositor vm1\] wire ok' "$SERIAL" 100; then
	pass "the compositor reports the wire on serial, relayed by PID 1"
else
	tail -5 "$SERIAL" 2>/dev/null | sed 's/^/    /'
	fail "the compositor never reported the wire"
fi
# The answer came from the guest's compositor, and PID 1 says from the
# kernel's record of that child — not the child's word — that it is
# the user the launcher folded the session's name into, with no new
# privileges; and from its own proc that it holds the console, the
# compositor's log pipe, and nothing else — no wire, no window.
if grep -q "^vmm [0-9][0-9]*| guest-std vm1 compositor uid $_uid gid $_uid nnp 1 bnd 0" "$SERIAL"; then
	pass "the guest's compositor runs as the session's user, by the kernel's record (none)"
else
	grep 'guest-std compositor' "$SERIAL" | sed 's/^/    /'
	fail "the guest's compositor is not the session's user (none)"
fi
if grep -q '^vmm [0-9][0-9]*| guest-std vm1 init holds fds 0 1 2 3 and no window' "$SERIAL"; then
	pass "the guest's PID 1 holds its console and the log pipe, no wire, no window (none)"
else
	grep 'guest-std init holds' "$SERIAL" | sed 's/^/    /'
	fail "the guest's PID 1 holds more than its console and the log pipe (none)"
fi

# The guest's root is the disk: it says so before the wire, and the
# count it wrote there is the first.
if grep -q '^vmm [0-9][0-9]*| guest-std vm1 root on /dev/vda' "$SERIAL" && \
    grep -qE '^vmm [0-9]+\| guest-std vm1 initramfs deleted: [1-9][0-9]* entries' "$SERIAL"; then
	pass "guest switched root onto the disk and deleted the initramfs (none)"
else
	grep 'guest-std' "$SERIAL" | tail -5 | sed 's/^/    /'
	fail "guest did not switch root onto the disk (none)"
fi
if grep -qE '^vmm [0-9]+\| guest-std vm1 disk boot 1($|[^0-9])' "$SERIAL"; then
	pass "the first boot counted one on the disk (none)"
else
	grep 'guest-std disk' "$SERIAL" | sed 's/^/    /'
	fail "the boot count on the disk is not one (none)"
fi
# The userland the volume tool copied in, named from its os-release.
if grep -qE '^vmm [0-9]+\| guest-std vm1 userland void($|[^a-z0-9._-])' "$SERIAL"; then
	pass "the guest names the userland the volume tool copied in (none)"
else
	grep 'guest-std' "$SERIAL" | tail -5 | sed 's/^/    /'
	fail "the guest did not name the userland (none)"
fi

vm_pixels none
vm_app none
vm_tiles none
vm_menu none
vm_two none

VM_PID=$(sed -n 's/^.*session vm1: launched (pid \([0-9][0-9]*\), bus fd.*$/\1/p' "$LOG" | head -1)
if [ -z "$VM_PID" ]; then
	fail "vm pid not found in log"
	fail "compositor survives the killed VM: not reached"
else
	kill -9 "$VM_PID" 2>/dev/null
	if wait_log 'session vm1: bus hangup/error, session gone' "$LOG" 100 && \
	    wait_log 'session vm1: destroying' "$LOG" 100; then
		pass "killed VM funneled into teardown"
	else
		grep 'session vm1' "$LOG" | tail -4 | sed 's/^/    /'
		fail "killed VM not torn down"
	fi
	if kill -0 "$WM_PID" 2>/dev/null; then
		pass "compositor survives the killed VM"
	else
		fail "compositor died with the VM"
	fi
fi

# No host fall-through after a reload: the dead VM's config is flipped
# to isolation none and reloaded, and its workspace must still refuse
# the spawn.  A dead VM refuses through the same daemon_path clause
# whether it reads vm or none, so this proves the flip opens no host
# spawn, not that spawn behavior can see the flip; the reload itself
# is asserted, so a dropped SIGHUP cannot pass as a reload.  The
# focused workspace is still the VM's from the pixel leg.
if [ -z "$WTYPE" ]; then
	skip_note "wtype missing; the reload cases not asserted" 2
else
	sed -i 's/^session_isolation\[vm1\].*/session_isolation[vm1]\t= none/' "$WORKDIR/swm.conf"
	kill -HUP "$WM_PID" 2>/dev/null || true
	_reloaded=0
	wait_log 'SIGHUP received, reloading config' "$LOG" 50 && _reloaded=1
	_m2=$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)
	_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
	_wsn=$(nlog 'workspace 2 shown' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>>"$LOG" || true
	wait_more 'workspace 2 shown' "$LOG" "$_wsn" 100 || true
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k Return -m shift -m logo 2>>"$LOG" || true
	if [ "$_reloaded" -eq 1 ] && \
	    wait_log 'spawn_custom: session vm1 has no daemon; refusing host-side spawn' "$LOG" 50 && \
	    [ "$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)" = "$_m2" ]; then
		pass "a reloaded dead VM's workspace refuses the spawn, no host fall-through"
	else
		echo "    reloaded=$_reloaded"
		grep -iE 'spawn|reload' "$LOG" | tail -4 | sed 's/^/    /'
		fail "after the reload the dead VM's workspace spawned on the host, or the reload was not seen"
	fi
	# And a reload that cannot read its file changes nothing.  The
	# tear-down comes before the re-parse, so a config that has been
	# renamed, or whose directory went away, used to leave every
	# workspace with no session on it — and a workspace with no
	# session sends the spawn to the host, which is the one thing a
	# VM's workspace must never do.
	mv "$WORKDIR/swm.conf" "$WORKDIR/swm.conf.away"
	kill -HUP "$WM_PID" 2> /dev/null || true
	_kept=0
	wait_log 'keeping the running config' "$LOG" 50 && _kept=1
	_m3=$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)
	_before=$(nlog 'refusing host-side spawn' "$LOG")
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k Return -m shift -m logo 2>> "$LOG" ||
	    true
	_i=0
	_refused=0
	while [ $_i -lt 50 ]; do
		[ "$(nlog 'refusing host-side spawn' "$LOG")" -gt \
		    "$_before" ] && _refused=1 && break
		sleep 0.2
		_i=$((_i + 1))
	done
	mv "$WORKDIR/swm.conf.away" "$WORKDIR/swm.conf"
	if [ "$_kept" -eq 1 ] && [ "$_refused" -eq 1 ] && \
	    [ "$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)" = "$_m3" ]; then
		pass "a reload that cannot read its config keeps the workspace's session"
	else
		echo "    kept=$_kept refused=$_refused"
		grep -iE 'spawn|reload|keeping' "$LOG" | tail -4 | sed 's/^/    /'
		fail "an unreadable config un-owned the workspace, or the spawn reached the host"
	fi
	# Leg 2 boots the same config: put the VM back.
	sed -i 's/^session_isolation\[vm1\].*/session_isolation[vm1]\t= vm/' "$WORKDIR/swm.conf"
fi

# Bounded, like the one in cleanup: a compositor that does not go on
# TERM would otherwise hang the run here, between the legs, with two
# guests still to drain and nothing on the screen to say why.
kill_bounded "$WM_PID" 50
WM_PID=""

# And every VMM this leg started, by the pid the launcher printed.
# Leg 2 boots the same two disk images: a VMM this leg orphaned still
# holds one open read-write, and two VMMs on one XFS is a corruption
# the next leg would report as a wrong boot count.  The house rule is
# to record every pid started and sweep before the phase ends, and
# "the compositor was asked to go" is not the same as "its children
# are gone".
for _vp in $(sed -n 's/^.*session vm[12]: launched (pid \([0-9][0-9]*\).*$/\1/p' \
    "$LOG"); do
	exited "$_vp" && continue
	kill -9 "$_vp" 2> /dev/null || true
done
_i=0
while [ $_i -lt 50 ]; do
	_left=0
	for _vp in $(sed -n 's/^.*session vm[12]: launched (pid \([0-9][0-9]*\).*$/\1/p' \
	    "$LOG"); do
		exited "$_vp" || _left=$((_left + 1))
	done
	[ "$_left" -eq 0 ] && break
	sleep 0.1
	_i=$((_i + 1))
done
if [ "$_left" -eq 0 ]; then
	pass "leg 1 left no VMM behind for leg 2 to share a disk with"
else
	sed -n 's/^.*\(session vm[12]: launched (pid [0-9]*\).*$/    \1)/p' "$LOG"
	fail "leg 1 orphaned $_left VMM(s); leg 2 would boot their disks"
fi

# ── Leg 2: privsep monitor, kind=vm on the CREATE wire ─────────────

echo "--- leg 2: privsep monitor (root) ---"

if ! sudo -n true 2>/dev/null; then
	# Unreachable: the suite skipped at the top without sudo.  Kept
	# as a failure, not a skip standing in for the leg's asserts —
	# reaching it means that gate stopped working, and the count
	# tally will say so too.
	fail "the suite's own sudo gate let the privsep leg be skipped"
else
	SUDO_RAN=1
	# Each disk becomes its session's.  A root launcher opens a VM's
	# files as the session's uid (as_session_begin), so the kernel
	# judges each path as it would for the session itself: leg 1's
	# compositor was that user and opened them as marco, this leg's
	# session is 500001 or 500002, and a disk the volume tool left
	# 0600 to the invoking user is refused.  The volume directory is
	# made passable, not readable: the session reaches its own disk
	# by name and lists nothing.
	# The uids are the config's session_uid[vm1] and [vm2].
	chmod 0711 "$VOLDIR" &&
	    sudo -n chown 500001:500001 "$DISK" &&
	    sudo -n chown 500002:500002 "$DISK2" ||
	    echo "    cannot give the disks to their sessions; the launch will say so"
	LOG="$WORKDIR/wm-priv.log"
	SERIAL="$WORKDIR/serial-priv.log"
	sudo -n env WLR_BACKENDS=headless WLR_RENDERER=pixman \
	    XDG_RUNTIME_DIR="$WORKDIR" \
	    "$SWM_WL" -f "$WORKDIR/swm.conf" > "$SERIAL" 2> "$LOG" &
	# $! is the sudo job — a RECORDED pid; sudo forwards signals
	# to the root compositor.  No pgrep, per the house rule.
	WM_ROOT=$!
	# The launch budget must outlive a cold start, not just the
	# handshake.  Measured on the test box with caches dropped —
	# which is the fresh-boot case, since it makes the compositor,
	# wlroots, the VMM and the fifteen-megabyte image all cold at
	# once — a privsep VM took 65s to report launched on a cold box;
	# the volume's size is not in it, the launcher opens the disk and
	# hashes only the kernel and the initramfs.  Anything
	# near that fails the launch assert on a fresh boot while every
	# later assert, each with its own window, still passes: the
	# session was fine, the clock was not.  120s is roughly double
	# what was measured, and the loop still exits early the moment
	# the compositor dies.
	_i=0
	while [ $_i -lt 1200 ]; do
		grep -q 'session vm1: launched' "$LOG" 2>/dev/null && break
		# Confirm death before giving up: kill -0 on the just-launched
		# sudo job can read a transient false-negative right after
		# backgrounding, and a spurious break here fails the launch
		# assert even though the session comes up fine.  A truly dead
		# compositor stays dead across the recheck.
		if ! kill -0 "$WM_ROOT" 2>/dev/null; then
			sleep 0.3
			_i=$((_i + 3))
			kill -0 "$WM_ROOT" 2>/dev/null || break
		fi
		sleep 0.1
		_i=$((_i + 1))
	done

	# The time is part of the record: a launch that passes at 100s
	# is a fresh-boot failure waiting to happen.  On failure the wait
	# says which: the loop leaves early when the sudo job dies, so a
	# short wait with a dead job is a compositor that never came up,
	# and the whole budget with the job alive and an empty log is a
	# compositor that never spoke — neither is a slow guest.
	if grep -q 'session vm1: launching (driver=privsep)' "$LOG" && \
	    grep -q 'session vm1: launched (pid' "$LOG"; then
		echo "    launched in $((_i / 10)).$((_i % 10))s"
		pass "monitor CREATE launched the vm session (privsep)"
	else
		echo "    waited $((_i / 10)).$((_i % 10))s; sudo job alive: $(kill -0 "$WM_ROOT" 2>/dev/null && echo yes || echo no); log: $(wc -c < "$LOG" 2>/dev/null || echo missing) bytes"
		# What the monitor and the session said, not the log's
		# tail: the compositor goes on after a session fails, and
		# its last lines are then XWayland's, not the reason.
		grep -iE 'session|monitor|privsep' "$LOG" | tail -12 |
		    sed 's/^/    /'
		fail "vm session did not launch through the monitor"
	fi
	# The monitor's record, made as the compositor's user: the same
	# kernel at the same length and digest, and the disk by name.
	_uid=$(sed -n 's/.*session vm1: user vm1 uid \([0-9][0-9]*\)$/\1/p' "$LOG" | head -1)
	if grep -q "session vm1: kernel $BLOBFILE $BLOB_LEN bytes sha256=$BLOB_SUM\$" "$LOG" && \
	    grep -q "session vm1: disk $DISK " "$LOG" && \
	    grep -q "booting kernel fd [0-9]* (held to the launcher's digest)" "$LOG" && \
	    [ "$_uid" = 500001 ] && \
	    grep -q "^swm-vmm: cmdline: .* swm_user=vm1:$_uid:$_uid\$" "$LOG"; then
		pass "the monitor's record names the kernel with sha256sum's digest, the disk and the user (privsep)"
	else
		grep -E 'session vm1: (kernel|initrd|disk|user)|swm-vmm: cmdline' "$LOG" | sed 's/^/    /'
		fail "the monitor's record is wrong or missing (privsep)"
	fi
	# The monitor nulls session stdout for daemons, but hands its
	# saved original to kind=vm children — the guest console is
	# the only boot diagnostic a VM has — so the serial lands in
	# $SERIAL here too.  The handshake line is the wire proof;
	# the serial line is the monitor-stdout-restore proof.
	if wait_log 'session vm1: handshake ok' "$LOG" 100; then
		pass "guest agent answers under the monitor"
	else
		tail -6 "$LOG" | sed 's/^/    /'
		fail "no agent handshake under the monitor"
	fi
	if wait_log '\[compositor vm1\] wire ok' "$SERIAL" 100; then
		pass "guest serial reaches the log under the monitor"
	else
		tail -4 "$SERIAL" 2>/dev/null | sed 's/^/    /'
		fail "guest serial lost under the monitor"
	fi
	if grep -q "^vmm [0-9][0-9]*| guest-std vm1 compositor uid $_uid gid $_uid nnp 1 bnd 0" "$SERIAL"; then
		pass "the guest's compositor runs as the session's user, by the kernel's record (privsep)"
	else
		grep 'guest-std compositor' "$SERIAL" | sed 's/^/    /'
		fail "the guest's compositor is not the session's user (privsep)"
	fi
	if grep -q '^vmm [0-9][0-9]*| guest-std vm1 init holds fds 0 1 2 3 and no window' "$SERIAL"; then
		pass "the guest's PID 1 holds its console and the log pipe, no wire, no window (privsep)"
	else
		grep 'guest-std init holds' "$SERIAL" | sed 's/^/    /'
		fail "the guest's PID 1 holds more than its console and the log pipe (privsep)"
	fi
	# The same disk, opened by the monitor as the user: the guest
	# roots on it and reads the count leg 1 wrote.
	if grep -q '^vmm [0-9][0-9]*| guest-std vm1 root on /dev/vda' "$SERIAL" && \
	    grep -qE '^vmm [0-9]+\| guest-std vm1 initramfs deleted: [1-9][0-9]* entries' "$SERIAL"; then
		pass "guest switched root onto the disk and deleted the initramfs (privsep)"
	else
		grep 'guest-std' "$SERIAL" | tail -5 | sed 's/^/    /'
		fail "guest did not switch root onto the disk (privsep)"
	fi
	if grep -qE '^vmm [0-9]+\| guest-std vm1 disk boot 2($|[^0-9])' "$SERIAL"; then
		pass "the second boot read leg 1's count and wrote two (privsep)"
	else
		grep 'guest-std disk' "$SERIAL" | sed 's/^/    /'
		fail "the boot count on the disk is not two (privsep)"
	fi
	if grep -qE '^vmm [0-9]+\| guest-std vm1 userland void($|[^a-z0-9._-])' "$SERIAL"; then
		pass "the guest names the userland the volume tool copied in (privsep)"
	else
		grep 'guest-std' "$SERIAL" | tail -5 | sed 's/^/    /'
		fail "the guest did not name the userland (privsep)"
	fi
	if sudo -n test -d /sys/fs/cgroup/scrotwm/vm1; then
		pass "vm session has its cgroup"
	else
		fail "no cgroup for the vm session"
	fi
	# The ceiling crossed keyword -> wire -> kernel: 150% = 150ms
	# of quota per 100ms period.
	if [ "$(sudo -n cat /sys/fs/cgroup/scrotwm/vm1/cpu.max 2>/dev/null)" = "150000 100000" ]; then
		pass "session_cpu_max landed in cpu.max"
	else
		sudo -n cat /sys/fs/cgroup/scrotwm/vm1/cpu.max 2>/dev/null | sed 's/^/    /'
		fail "cpu.max not written from the config"
	fi

	vm_pixels privsep
	vm_app privsep
	vm_tiles privsep
	vm_menu privsep
	vm_two privsep

	VM_PID=$(sed -n 's/^.*session vm1: launched (pid \([0-9][0-9]*\), bus fd.*$/\1/p' "$LOG" | head -1)
	# kind=vm crossed the wire, structurally: the session pid IS the
	# VMM (comm), with no relay above it, and its root is a VMM's: an
	# empty tmpfs holding only proc (a daemon-kind launch would make the
	# host pid a relay whose root is the host's).
	if [ -n "$VM_PID" ]; then
		if [ "$(sudo -n cat /proc/$VM_PID/comm 2>/dev/null)" = "swm-vmm" ] && \
		    [ "$(sudo -n ls -A /proc/$VM_PID/root 2>/dev/null)" = "proc" ]; then
			pass "session pid is the VMM, its root a VMM's (kind crossed)"
		else
			fail "session pid shape wrong: kind did not cross the wire"
		fi
		vmm_jail "$VM_PID" vm1
	fi
	if [ -n "$VM_PID" ]; then
		sudo -n kill -9 "$VM_PID" 2>/dev/null
		if wait_log 'session vm1: bus hangup/error, session gone' \
		    "$LOG" 100 && \
		    wait_log 'session vm1: destroying' "$LOG" 100; then
			pass "killed VM torn down under the monitor"
		else
			grep 'session vm1' "$LOG" | tail -4 | sed 's/^/    /'
			fail "killed VM not torn down under the monitor"
		fi
		# The cgroup is the corpse detector: kill + rmdir done.
		_i=0
		while sudo -n test -d /sys/fs/cgroup/scrotwm/vm1 \
		    2>/dev/null && [ $_i -lt 30 ]; do
			sleep 0.1
			_i=$((_i + 1))
		done
		if sudo -n test -d /sys/fs/cgroup/scrotwm/vm1 2>/dev/null; then
			fail "vm cgroup not removed after the kill"
		else
			pass "vm cgroup killed and removed"
		fi
	else
		fail "vm pid not found under the monitor"
		fail "session pid is the VMM in the host mount ns: not reached"
		fail "vm cgroup killed and removed: not reached"
	fi
	if [ -n "$WM_ROOT" ] && kill -0 "$WM_ROOT" 2>/dev/null; then
		pass "monitor tree survives the killed VM"
	else
		fail "monitor tree died with the VM"
	fi

	# A hostile disk whose root carries /dev as a symlink: the guest
	# must refuse to move its devtmpfs through it and NOT root on the
	# disk.  Booted straight through swm-vmm (no compositor needed);
	# reverting the lstat S_ISDIR guard makes mkdir's EEXIST accept the
	# symlink and the boot proceeds to root on vda.  The volume is made
	# by mkfs.xfs from a protofile, as the user, root touching nothing:
	# a suite that proves root acts on no name it does not own must
	# not have root act on names in a user's directory to prove it.
	BADVOL="$WORKDIR/baddev.img"
	cat > "$WORKDIR/baddev.proto" <<EOF
dummy
0 0
d--755 0 0
dev l--777 0 0 /proc
proc d--555 0 0
\$
etc d--755 0 0
os-release ---644 0 0 $WORKDIR/baddev.osrelease
\$
\$
EOF
	printf 'NAME="Bad"\nID=bad\n' > "$WORKDIR/baddev.osrelease"
	if truncate -s 512M "$BADVOL" && \
	    mkfs.xfs -q -p "$WORKDIR/baddev.proto" "$BADVOL" > "$WORKDIR/badmkfs.log" 2>&1; then
		timeout 60 "$VMM" -d "$ROOT/build/kernel" -t 25 -b 9 \
		    9<> "$BADVOL" < /dev/null > "$WORKDIR/vmm-baddev.log" 2>&1
		tr -d '\r' < "$WORKDIR/vmm-baddev.log" > "$WORKDIR/vmm-baddev.txt"
		if grep -q '^vmm [0-9][0-9]*| guest-std nobody root: no /dev or /proc directory on the disk' \
		    "$WORKDIR/vmm-baddev.txt" && \
		    ! grep -q '^vmm [0-9][0-9]*| guest-std nobody root on /dev/vda' "$WORKDIR/vmm-baddev.txt"; then
			pass "a disk with /dev as a symlink is refused; the guest does not root on it"
		else
			grep 'guest-std' "$WORKDIR/vmm-baddev.txt" | tail -5 | sed 's/^/    /'
			fail "the /dev symlink guard did not fire"
		fi
	else
		sed 's/^/    /' "$WORKDIR/badmkfs.log"
		fail "could not make the bad-/dev volume"
	fi

	kill "$WM_ROOT" 2>/dev/null || true
	_i=0
	while [ $_i -lt 80 ]; do
		kill -0 "$WM_ROOT" 2>/dev/null || break
		sleep 0.1
		_i=$((_i + 1))
	done
	# -9 through sudo only kills the wrapper (KILL is not
	# forwarded), but it bounds the script; a TERM-deaf root
	# compositor is a FAIL to investigate, never a hang here.
	kill -9 "$WM_ROOT" 2>/dev/null || true
	wait "$WM_ROOT" 2>/dev/null || true
	WM_ROOT=""
fi

tally_done
