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

# Leg 1 (driver none) makes 19 asserts, leg 2 (privsep) 23.
PLAN=42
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

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VMM="$ROOT/build/vmm/swm-vmm"
PPM_REGION="$ROOT/build/regress/ppm_region"
GRIM="$(command -v grim 2>/dev/null || true)"
SHOTS="$ROOT/regress/screenshots"

# The guest paints exactly one color (kernel/init.c, fb_draw), so the
# screen assert looks for that color and not for "something that is
# not black": a guest that drew nothing and one that drew the wrong
# thing must not look alike from here.  R c0, G 80, B 40.
VM_FB_COLOUR=c08040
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
# Stale blobs boot a different-era agent and fail misleadingly; skip
# honestly instead (same guard as test_kernel.sh).
for _src in "$ROOT/kernel"/* "$ROOT/kernel/keys"/* \
    "$ROOT/scripts/mkkernel.sh"; do
	[ -f "$_src" ] || continue
	if [ "$_src" -nt "$ROOT/build/kernel/index" ]; then
		skip "kernel artifacts older than $_src (make kernel)"
	fi
done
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
cleanup() {
	if [ -n "$WM_PID" ]; then
		kill "$WM_PID" 2>/dev/null || true
		_i=0
		while [ $_i -lt 50 ]; do
			kill -0 "$WM_PID" 2>/dev/null || break
			sleep 0.1
			_i=$((_i + 1))
		done
		kill -9 "$WM_PID" 2>/dev/null || true
		wait "$WM_PID" 2>/dev/null || true
	fi
	# Interrupt during leg 2: the sudo job pid is recorded in
	# WM_ROOT; sudo forwards TERM to the root compositor.  Never
	# leave a root wlroots behind.
	if [ -n "$WM_ROOT" ]; then
		kill "$WM_ROOT" 2>/dev/null || true
		_i=0
		while [ $_i -lt 50 ]; do
			kill -0 "$WM_ROOT" 2>/dev/null || break
			sleep 0.1
			_i=$((_i + 1))
		done
		kill -9 "$WM_ROOT" 2>/dev/null || true
		wait "$WM_ROOT" 2>/dev/null || true
	fi
	if [ -n "$SUDO_RAN" ]; then
		sudo -n rm -rf "$WORKDIR" 2>/dev/null || rm -rf "$WORKDIR"
		sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
	else
		rm -rf "$WORKDIR"
	fi
}
trap cleanup EXIT INT TERM HUP

# The VM's disk: a file the launcher opens read-write and names in
# its record, an XFS the guest makes its root.  Made by the volume
# tool from a fake rootfs whose os-release the agent names, when sudo
# lets the tool mount; otherwise an empty XFS, and the userland
# asserts are announced as skipped.  The tool allocates its volume
# in full (512M; XFS wants 300M at least); the
# fallback is sparse.  Both legs boot it, so the count leg 2 reads is
# the one leg 1 wrote.
DISK="$WORKDIR/disk.img"
VOLUME_OK=0
if sudo -n true 2> /dev/null; then
	mkdir -p "$WORKDIR/rootfs/etc"
	printf 'NAME="Fake"\nID=fake\n' > "$WORKDIR/rootfs/etc/os-release"
	sudo -n sh "$ROOT/scripts/mkvolume.sh" "$WORKDIR/rootfs" "$DISK" 512M \
	    > "$WORKDIR/mkvolume.log" 2>&1 || {
		sed 's/^/    /' "$WORKDIR/mkvolume.log"
		exit 1
	}
	VOLUME_OK=1
else
	truncate -s 512M "$DISK"
	mkfs.xfs -q "$DISK" > "$WORKDIR/mkfs.log" 2>&1 || {
		sed 's/^/    /' "$WORKDIR/mkfs.log"
		exit 1
	}
fi


# The VM owns workspace 2, not the one focused at startup: its window
# must land there, unhinted.  A fat focus border in a color the guest
# never paints, so the capture can tell the border from the window on
# every side.
cat > "$WORKDIR/swm.conf" <<EOF
bar_enabled		= 0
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
workspace_session[2]	= vm1
program[term]		= touch $WORKDIR/spawned
bind[term]		= MOD+Shift+Return
EOF

# The guest draws, the compositor maps what it drew, and the pixels
# reach the screen; then a spawn on the VM's workspace is refused.
# Separate asserts because each fails in a different place, and a
# single "pixels arrived" would not say which.  $1 names the leg.
vm_pixels() {
	if wait_log 'guest-std drew a surface' "$SERIAL" 600; then
		pass "guest drew into its window ($1)"
	else
		tail -4 "$SERIAL" 2>/dev/null | sed 's/^/    /'
		fail "guest never drew ($1)"
		fail "compositor mapped the guest surface ($1): not reached"
		fail "the guest surface is on the VM's workspace ($1): not reached"
		fail "the guest surface stays off screen ($1): not reached"
		fail "the guest followed its tile ($1): not reached"
		fail "the guest's pixels are on screen ($1): not reached"
		fail "the focus border shows on all four sides ($1): not reached"
		fail "the spawn key on the host's workspace runs on the host ($1): not reached"
		fail "a spawn into the VM is refused ($1): not reached"
		return
	fi
	if wait_log 'session vm1: surface 1 created' "$LOG" 100; then
		pass "compositor mapped the guest surface ($1)"
	else
		grep 'session vm1' "$LOG" | tail -4 | sed 's/^/    /'
		fail "compositor did not map the guest surface ($1)"
		fail "the guest surface is on the VM's workspace ($1): not reached"
		fail "the guest surface stays off screen ($1): not reached"
		fail "the guest followed its tile ($1): not reached"
		fail "the guest's pixels are on screen ($1): not reached"
		fail "the focus border shows on all four sides ($1): not reached"
		fail "the spawn key on the host's workspace runs on the host ($1): not reached"
		fail "a spawn into the VM is refused ($1): not reached"
		return
	fi
	# Unhinted, the surface lands on the workspace the config bound to
	# the VM, not on the host's workspace that was focused.
	if grep -q 'session vm1: surface 1 created .* on ws 2$' "$LOG"; then
		pass "the guest surface is on the VM's workspace ($1)"
	else
		grep 'surface 1 created' "$LOG" | sed 's/^/    /'
		fail "the guest surface landed on the wrong workspace ($1)"
	fi
	if [ -z "$GRIM" ] || [ -z "$WTYPE" ] || [ ! -x "$PPM_REGION" ]; then
		skip_note "grim/wtype/ppm_region missing; the hidden surface, tile, pixels, border and spawns not asserted ($1)" 6
		return
	fi
	_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
	# Workspace 1, the host's, has no session: the spawn key runs its
	# program on the host, and does not go to the VM just because the
	# VM is the only session configured.  The program touches a file;
	# a new mtime is the proof.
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
	    ! grep -q 'is a VM; its guest runs nothing yet' "$LOG"; then
		pass "the spawn key on the host's workspace runs on the host ($1)"
	else
		grep -i 'spawn' "$LOG" | tail -3 | sed 's/^/    /'
		fail "the spawn key on the host's workspace went to the VM, or nowhere ($1)"
	fi
	_m1=$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)
	# Workspace 1, the host's, is still on screen and the VM's window
	# is not: none of the guest's color anywhere in a capture taken
	# now.  Two frames' grace for the surface to have been drawn at
	# all, then the capture must stay clean.
	sleep 1
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$GRIM" -t ppm "$WORKDIR/shot1.ppm" 2>>"$LOG" || true
	# ppm_region answers 1 when the color's share is outside the
	# band: below one percent here.  0 is the guest on screen; 2 is
	# no capture at all.  Both fail.
	"$PPM_REGION" -c "$VM_FB_COLOUR" "$WORKDIR/shot1.ppm" \
	    0 0 $VM_OUT_W $VM_OUT_H 1 100 > "$WORKDIR/shot1.txt" 2>&1
	if [ $? -eq 1 ]; then
		pass "the guest surface stays off screen while its workspace is ($1)"
	else
		sed 's/^/    /' "$WORKDIR/shot1.txt" 2>/dev/null
		fail "the guest surface was drawn over the host's workspace ($1)"
	fi
	# Switch to the VM's workspace: the compositor lays the window out
	# in its tile, one window inside the focus border, and the guest
	# must repaint at that size and say so.
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>>"$LOG" || true
	if wait_log "guest-std resized to $VM_TILE_W""x$VM_TILE_H" "$SERIAL" 300; then
		pass "the guest followed its tile ($1)"
	else
		grep 'guest-std' "$SERIAL" | tail -3 | sed 's/^/    /'
		fail "the guest did not repaint at the tile's size ($1)"
	fi
	# Inside the border, the guest's color nearly everywhere; on all
	# four edges, the focus border's color and nothing of the guest's.
	# Retried: damage lands on the next frame, and a capture can
	# arrive a frame early.
	_ok=0
	_border=0
	_i=0
	while [ $_i -lt 30 ]; do
		env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
		    "$GRIM" -t ppm "$WORKDIR/shot.ppm" 2>>"$LOG" || true
		if "$PPM_REGION" -c "$VM_FB_COLOUR" "$WORKDIR/shot.ppm" \
		    $((VM_BORDER + 2)) $((VM_BORDER + 2)) \
		    $((VM_OUT_W - VM_BORDER - 2)) $((VM_OUT_H - VM_BORDER - 2)) \
		    95 > "$WORKDIR/shot.txt" 2>&1; then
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
	    "$GRIM" -t png "$SHOTS/vm_pixels_$1.png" 2>>"$LOG" || true
	if [ "$_ok" -eq 1 ]; then
		pass "the guest's pixels are on screen ($1)"
	else
		sed 's/^/    /' "$WORKDIR/shot.txt" 2>/dev/null
		fail "the guest's pixels did not reach the screen ($1)"
	fi
	if [ "$_border" -eq 1 ]; then
		pass "the focus border shows on all four sides ($1)"
	else
		sed 's/^/    /' "$WORKDIR/shot.txt" 2>/dev/null
		fail "the focus border is missing on a side ($1)"
	fi
	# On the VM's workspace the spawn key goes to the VM's session,
	# whose guest runs nothing yet: refused by name, and not run on
	# the host either — the file's mtime stays what the host's
	# workspace left it.
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k Return -m shift -m logo 2>>"$LOG" || true
	if wait_log 'spawn_custom: session vm1 is a VM; its guest runs nothing yet' "$LOG" 50 && \
	    [ "$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)" = "$_m1" ]; then
		pass "a spawn into the VM is refused, and not run on the host ($1)"
	else
		grep -i 'spawn' "$LOG" | tail -3 | sed 's/^/    /'
		fail "a spawn into the VM was not refused, or ran on the host ($1)"
	fi
}

unset LD_PRELOAD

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
if grep -q "session vm1: kernel $BLOBFILE $BLOB_LEN bytes sha256=$BLOB_SUM\$" "$LOG" && \
    grep -q "session vm1: disk $DISK " "$LOG" && \
    grep -q "booting kernel fd [0-9]* (held to the launcher's digest)" "$LOG"; then
	pass "the launcher's record names the kernel with sha256sum's digest and the disk (none)"
else
	grep -E 'session vm1: (kernel|initrd|disk)' "$LOG" | sed 's/^/    /'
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
if wait_log 'guest-std wire ok' "$SERIAL" 100; then
	pass "agent reports the wire on serial"
else
	tail -5 "$SERIAL" 2>/dev/null | sed 's/^/    /'
	fail "agent never reported the wire"
fi

# The guest's root is the disk: it says so before the wire, and the
# count it wrote there is the first.
if grep -q '^guest-std root on /dev/vda' "$SERIAL"; then
	pass "guest switched root onto the disk (none)"
else
	grep 'guest-std' "$SERIAL" | tail -5 | sed 's/^/    /'
	fail "guest did not switch root onto the disk (none)"
fi
if grep -qE '^guest-std disk boot 1($|[^0-9])' "$SERIAL"; then
	pass "the first boot counted one on the disk (none)"
else
	grep 'guest-std disk' "$SERIAL" | sed 's/^/    /'
	fail "the boot count on the disk is not one (none)"
fi
# The userland the volume tool copied in, named from its os-release.
if [ "$VOLUME_OK" -ne 1 ]; then
	skip_note "no passwordless sudo; the volume tool mounts" 1
elif grep -qE '^guest-std userland fake($|[^a-z0-9._-])' "$SERIAL"; then
	pass "the guest names the userland the volume tool copied in (none)"
else
	grep 'guest-std' "$SERIAL" | tail -5 | sed 's/^/    /'
	fail "the guest did not name the userland (none)"
fi

vm_pixels none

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
	skip_note "wtype missing; the reload flip not asserted" 1
else
	sed -i 's/^session_isolation\[vm1\].*/session_isolation[vm1]\t= none/' "$WORKDIR/swm.conf"
	kill -HUP "$WM_PID" 2>/dev/null || true
	_reloaded=0
	wait_log 'SIGHUP received, reloading config' "$LOG" 50 && _reloaded=1
	_m2=$(stat -c %y "$WORKDIR/spawned" 2>/dev/null || true)
	_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>>"$LOG" || true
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
	# Leg 2 boots the same config: put the VM back.
	sed -i 's/^session_isolation\[vm1\].*/session_isolation[vm1]\t= vm/' "$WORKDIR/swm.conf"
fi

kill "$WM_PID" 2>/dev/null || true
wait "$WM_PID" 2>/dev/null || true
WM_PID=""

# ── Leg 2: privsep monitor, kind=vm on the CREATE wire ─────────────

echo "--- leg 2: privsep monitor (root) ---"

if ! sudo -n true 2>/dev/null; then
	skip_note "no passwordless sudo; privsep leg needs root" 23
else
	SUDO_RAN=1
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
	# once — a privsep VM takes 65s to report launched.  Anything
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
		tail -6 "$LOG" | sed 's/^/    /'
		fail "vm session did not launch through the monitor"
	fi
	# The monitor's record, made as the compositor's user: the same
	# kernel at the same length and digest, and the disk by name.
	if grep -q "session vm1: kernel $BLOBFILE $BLOB_LEN bytes sha256=$BLOB_SUM\$" "$LOG" && \
	    grep -q "session vm1: disk $DISK " "$LOG" && \
	    grep -q "booting kernel fd [0-9]* (held to the launcher's digest)" "$LOG"; then
		pass "the monitor's record names the kernel with sha256sum's digest and the disk (privsep)"
	else
		grep -E 'session vm1: (kernel|initrd|disk)' "$LOG" | sed 's/^/    /'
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
	if wait_log 'guest-std wire ok' "$SERIAL" 100; then
		pass "guest serial reaches the log under the monitor"
	else
		tail -4 "$SERIAL" 2>/dev/null | sed 's/^/    /'
		fail "guest serial lost under the monitor"
	fi
	# The same disk, opened by the monitor as the user: the guest
	# roots on it and reads the count leg 1 wrote.
	if grep -q '^guest-std root on /dev/vda' "$SERIAL"; then
		pass "guest switched root onto the disk (privsep)"
	else
		grep 'guest-std' "$SERIAL" | tail -5 | sed 's/^/    /'
		fail "guest did not switch root onto the disk (privsep)"
	fi
	if grep -qE '^guest-std disk boot 2($|[^0-9])' "$SERIAL"; then
		pass "the second boot read leg 1's count and wrote two (privsep)"
	else
		grep 'guest-std disk' "$SERIAL" | sed 's/^/    /'
		fail "the boot count on the disk is not two (privsep)"
	fi
	if grep -qE '^guest-std userland fake($|[^a-z0-9._-])' "$SERIAL"; then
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

	VM_PID=$(sed -n 's/^.*session vm1: launched (pid \([0-9][0-9]*\), bus fd.*$/\1/p' "$LOG" | head -1)
	# kind=vm crossed the wire, structurally: the session pid IS
	# the VMM (comm) and shares the host mount namespace — a
	# daemon-kind launch would make the host pid a relay in its
	# own mnt ns.
	if [ -n "$VM_PID" ]; then
		if [ "$(sudo -n cat /proc/$VM_PID/comm 2>/dev/null)" = "swm-vmm" ] && \
		    [ "$(sudo -n readlink /proc/$VM_PID/ns/mnt 2>/dev/null)" = "$(sudo -n readlink /proc/1/ns/mnt)" ]; then
			pass "session pid is the VMM in the host mount ns (kind crossed)"
		else
			fail "session pid shape wrong: kind did not cross the wire"
		fi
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
	# symlink and the boot proceeds to root on vda.
	BADVOL="$WORKDIR/baddev.img"
	BADMNT=$(mktemp -d "$WORKDIR/badmnt.XXXXXX")
	# Every setup step checked: a bare volume (mount or link failed)
	# would make the guest root on it and the correct guard read as a
	# failure.
	if sudo -n truncate -s 512M "$BADVOL" && \
	    sudo -n mkfs.xfs -q "$BADVOL" > "$WORKDIR/badmkfs.log" 2>&1 && \
	    sudo -n mount -o loop "$BADVOL" "$BADMNT" 2>> "$WORKDIR/badmkfs.log" && \
	    sudo -n ln -s proc "$BADMNT/dev" 2>> "$WORKDIR/badmkfs.log" && \
	    sudo -n umount "$BADMNT" 2>> "$WORKDIR/badmkfs.log" && \
	    rmdir "$BADMNT" && \
	    sudo -n chown "$(id -u):$(id -g)" "$BADVOL"; then
		timeout 60 "$VMM" -d "$ROOT/build/kernel" -t 25 -b 9 \
		    9<> "$BADVOL" < /dev/null > "$WORKDIR/vmm-baddev.log" 2>&1
		tr -d '\r' < "$WORKDIR/vmm-baddev.log" > "$WORKDIR/vmm-baddev.txt"
		if grep -q 'guest-std root: no /dev or /proc directory on the disk' \
		    "$WORKDIR/vmm-baddev.txt" && \
		    ! grep -q '^guest-std root on /dev/vda' "$WORKDIR/vmm-baddev.txt"; then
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
