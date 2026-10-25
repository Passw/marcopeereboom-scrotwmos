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
# test_vm_dmabuf.sh -- a VM's frames as dma-bufs, end to end
# (doc/design-vm-frames.md): the measure's test build of swm-wl
# (GPU_SHARED_ON 1), headless, GLES2 on the box's Intel display GPU, its
# monitor root (sudo -n); one VM on the path the monitor picks, its
# vmm-gfx the musl one the monitor finds in the tree
# (build/vmm-gfx/vmm-gfx); the guest the agent's own, its root a volume
# of the rootfs.  The monitor gives a VM a GPU only once it has read the
# box's GPUs (lib/libsession/gpu.h, GPU_BOX_READ), which it does only
# as PID 1 on a kernel with pci-stub: a VM it gives none (-G none), or a
# vmm-gfx it may not run, the script says and skips.  make
# check-vm-dmabuf runs it with FAIL_ON_SKIP=1, so there a skip fails.
#
#   1. The VM launched through the monitor, its vmm-gfx given -F, the
#      frame channel's end.
#   2. dom0 offers the VM modifiers, "its frames may come as dma-bufs".
#   3. The guest's compositor takes them, "frames as dma-bufs"; on
#      Venus with no native fence it copies by design, said and skipped.
#   4. A guest terminal, its background 0x001122, drawn on every frame
#      it can, is on dom0's output: its pixels came through the
#      guest's buffer, exported by vmm-gfx and imported by dom0.
#   5. No buffer refused, no export unanswered or failed, the channel
#      unbroken, and no frame copied by either end.
#   6. Shown for 2 s, every drm-engine-* line of every DRM file of
#      vmm-gfx's, summed, grows: the counter is read and moves.  Its
#      workspace hidden for 10 s: the same sum grows by at most 10 ms,
#      vmm-gfx alive at both ends.
#   7. Shown again: the terminal's pixels on dom0's output within 2 s
#      (the time to them is the measure's).
#   8. The VMM stopped, so the guest can send nothing, and vmm-gfx
#      killed: dom0 says it ended, and its capture holds the VM's pixels
#      with no copied frame come, the kept buffer's.  The VMM let go: 5 s
#      on the window still shows them; ALERT_GPU_LOST once, no
#      ALERT_BUF_REFUSED at the end; dom0 lives on.
#
# usage: test_vm_dmabuf.sh <swm-wl test build> <ppm_region>

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=15
U="usage: test_vm_dmabuf.sh <swm-wl test build> <ppm_region>"
SWM_WL="${1:?$U}"
PPM="${2:?$U}"
VMM="$ROOT/build/vmm/swm-vmm"
GFX="$ROOT/build/vmm-gfx/vmm-gfx"
CG=/sys/fs/cgroup/scrotwm/vm1
CGGFX=/sys/fs/cgroup/scrotwm-gfx/vm1

echo "=== VM frames as dma-bufs ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$SWM_WL" ] || skip "no $SWM_WL (make -C regress swm-wl-sharedtest)"
[ -x "$GFX" ] ||
    skip "no $GFX (make musl-dom0, then check-vm installs it)"
[ -x "$PPM" ] || skip "no $PPM (make -C regress)"
command -v grim > /dev/null 2>&1 || skip "no grim"
command -v wtype > /dev/null 2>&1 || skip "no wtype"
command -v mkfs.xfs > /dev/null 2>&1 || skip "no mkfs.xfs"
command -v fallocate > /dev/null 2>&1 || skip "no fallocate"
sudo -n true 2> /dev/null || skip "no passwordless sudo (the monitor)"
cgroup_guard
ROOTFS="${ROOTFS:-$HOME/scrotwmos-root}"
[ -x "$ROOTFS/usr/bin/foot" ] || skip "no rootfs with foot at $ROOTFS"
NODE=""
for n in /dev/dri/renderD*; do
	[ -c "$n" ] && { NODE=$n; break; }
done
[ -n "$NODE" ] || skip "no render node"
[ "$(basename "$(readlink -f "/sys/class/drm/${NODE##*/}/device/driver")")" = \
    i915 ] || skip "the first render node is not i915"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] || skip "no guest-std blob (make kernel)"
# The monitor opens the blob as the session's user: each directory above
# it one others may enter, the blob one others may read.
_d=$(dirname "$BLOBFILE")
while [ "$_d" != / ] && [ -n "$(find "$_d" -maxdepth 0 -perm -o+x)" ]; do
	_d=$(dirname "$_d")
done
[ "$_d" = / ] && [ -n "$(find "$BLOBFILE" -perm -o+r)" ] || skip \
    "the session's user cannot reach $BLOBFILE ($_d: $(stat -c %A "$_d"))"

WORKDIR=$(mktemp -d /tmp/swm-vmdb.XXXXXX)
[ -n "$WORKDIR" ] && [ -d "$WORKDIR" ] || exit 1
LOG="$WORKDIR/wm.log"
SERIAL="$WORKDIR/serial.log"
WM_ROOT=""
VOLDIR=""
VMMPID=""
cleanup() {
	trap : INT TERM HUP
	# A VMM this script stopped goes on, so the session can end.
	[ -n "$VMMPID" ] && sudo -n kill -CONT "$VMMPID" 2> /dev/null
	if [ -n "$WM_ROOT" ]; then
		kill "$WM_ROOT" 2> /dev/null
		sleep 2
		kill -9 "$WM_ROOT" 2> /dev/null
		wait "$WM_ROOT" 2> /dev/null
	fi
	[ -n "$VOLDIR" ] && rm -rf "$VOLDIR"
	sudo -n rm -rf "$WORKDIR" 2> /dev/null || rm -rf "$WORKDIR"
	for _cg in /sys/fs/cgroup/scrotwm/* /sys/fs/cgroup/scrotwm-gfx/*; do
		[ -d "$_cg" ] || continue
		sudo -n rmdir "$_cg" 2> /dev/null || true
	done
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

mkdir -p "$ROOT/build/regress"
VOLDIR=$(mktemp -d "$ROOT/build/regress/swm-vmdb.XXXXXX")
DISK="$VOLDIR/disk.img"
sudo -n sh "$ROOT/scripts/mkvolume.sh" "$ROOTFS" "$DISK" 4G \
    > "$WORKDIR/mkvolume.log" 2>&1 || {
	sed 's/^/    /' "$WORKDIR/mkvolume.log"
	exit 1
}
chmod 0711 "$VOLDIR"
sudo -n chown 500001:500001 "$DISK"

cat > "$WORKDIR/swm.conf" <<EOC
bar_enabled		= 0
guru_grab		= 0
modkey			= Mod4
wayland_output_width	= 1920
wayland_output_height	= 1080
session_isolation[vm1]	= vm
session_daemon[vm1]	= $VMM
session_kernel[vm1]	= $BLOBFILE
session_disk[vm1]	= $DISK
session_uid[vm1]	= 500001
workspace_session[2]	= vm1
session_default		= host
program[gterm]		= foot -o colors-dark.background=001122 \\
			  sh -c 'while :; do date; done'
bind[gterm]		= MOD+Shift+f
EOC

# The rest of the suite stands skipped, for why ($1); the tally ends.
skip_rest() {
	skip_note "$1" $((PLAN - PASS - FAIL))
	tally_done
}

# The pixels of the guest's terminal on dom0's output: 40% of the middle
# of the tile its background (its text is the rest).  $1 the capture.
shot() {
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$SOCK" \
	    grim -t ppm "$WORKDIR/$1.ppm" 2> "$WORKDIR/grim.err" &&
	    "$PPM" -c 001122 "$WORKDIR/$1.ppm" 100 100 1800 1000 40 \
	    > "$WORKDIR/$1.out" 2>&1
}

key() {
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$SOCK" \
	    wtype "$@" 2>> "$WORKDIR/wtype.err" || true
}

# The first pid of cgroup $1, read as root: the monitor's child, not
# this script's (session.h, SESSION_CGROUP_ROOT and _GFX_ROOT, one
# cgroup a session, named for it).
cg_pid() {
	sudo -n cat "$1/cgroup.procs" 2> /dev/null | head -1
}

# GPU time, ns, of every engine of every DRM file of pid $1 (i915's
# fdinfo, drm-engine-<class>); nothing when no such line was read.
gfx_ns() {
	[ -n "$1" ] || return 0
	sudo -n sh -c "cat /proc/$1/fdinfo/* 2> /dev/null" |
	    awk '/^drm-engine-/ { s += $2; n++ }
		END { if (n > 0) printf "%.0f\n", s }'
}

alive() {
	[ -n "$1" ] && sudo -n kill -0 "$1" 2> /dev/null
}

# The time since boot in hundredths of a second, the clock a step's
# limit is read on.
now_cs() {
	awk '{ printf "%d\n", $1 * 100 }' /proc/uptime
}

sudo -n env WLR_BACKENDS=headless WLR_RENDERER=gles2 \
    XDG_RUNTIME_DIR="$WORKDIR" \
    "$SWM_WL" -f "$WORKDIR/swm.conf" > "$SERIAL" 2> "$LOG" &
WM_ROOT=$!

# 1. The launch, through the monitor, on the path it picks.
wait_lines_above "$LOG" 'session vm1: handshake ok' 0 1200
VMMPID=$(cg_pid "$CG")
_vargv=$(sudo -n cat "/proc/$VMMPID/cmdline" 2> /dev/null | tr '\0' ' ')
GFXPID=$(cg_pid "$CGGFX")
# The test build says the hang gate, and a box no gate passes goes on.
if ! grep -q 'gpu: shared paths off:' "$LOG" && { ! grep -q \
    'gpu: the gate fails:' "$LOG" || grep -q \
    'gpu: the gate fails: .*; the GPU_SHARED_TEST build goes on' "$LOG"; }
then
	pass "the test build says the hang gate and keeps its paths"
else
	grep 'gpu: ' "$LOG" | head -2 | sed 's/^/    /'
	fail "the test build held the hang gate"
fi
if grep -q 'monitor: no vmm-gfx:' "$LOG"; then
	grep 'monitor: no vmm-gfx:' "$LOG" | head -1 | sed 's/^/    /'
	skip "the monitor may run no vmm-gfx from this tree"
fi
if [ -n "$VMMPID" ] && echo "$_vargv" | grep -q ' -G none ' &&
    ! grep -q 'gpu: vm1: ' "$LOG"; then
	grep -E 'session vm1|gpu: ' "$LOG" | tail -4 | sed 's/^/    /'
	_w="it reads the GPUs only as PID 1, on a kernel with pci-stub"
	skip "the monitor gave vm1 no GPU (-G none): $_w (gpu.h, GPU_BOX_*)"
fi
if grep -q 'session vm1: handshake ok' "$LOG" && alive "$GFXPID" &&
    sudo -n cat "/proc/$GFXPID/cmdline" | tr '\0' ' ' |
    grep -q ' -F [0-9]'; then
	pass "the VM launched through the monitor, its vmm-gfx given -F"
else
	echo "    VMM: $_vargv"
	grep -E 'session vm1|gpu: |vmm-gfx' "$LOG" | tail -8 | sed 's/^/    /'
	fail "no VM with a vmm-gfx on a frame channel"
fi

# 2 and 3. The offer and the guest's answer.
if wait_lines_above "$LOG" 'session vm1: its frames may come as dma-bufs' \
    0 300; then
	pass "dom0 offers the VM modifiers"
else
	fail "dom0 offers the VM no modifier"
fi
wait_lines_above "$SERIAL" 'frames (as dma-bufs|copied)' 0 300
if grep -qa 'frames as dma-bufs' "$SERIAL"; then
	pass "the guest's compositor takes dma-buf mode"
elif grep -qa 'frames copied (no fence to wait on a frame)' "$SERIAL"; then
	grep -a 'a frame waits on' "$SERIAL" | head -1 | sed 's/^/    /'
	skip_rest "the guest copies by design: Venus with no native fence"
else
	grep -aE 'frames copied|gpu: |renderer' "$SERIAL" | tail -4 |
	    sed 's/^/    /'
	fail "the guest's compositor copies its frames"
fi

# 4. A terminal in the guest, on the VM's workspace.
SOCK=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
_n=$(lines_matching "$LOG" 'workspace 2 shown')
key -M logo -k 2 -m logo
wait_lines_above "$LOG" 'workspace 2 shown' "$_n" 100
key -M logo -M shift -k f -m shift -m logo
wait_lines_above "$LOG" 'session vm1: surface 1 created' 0 300
# The terminal's first frames take a moment to reach dom0: captured
# until its pixels are there, 10 s at most.
_ok=0
_t0=$(now_cs)
while [ $(($(now_cs) - _t0)) -lt 1000 ]; do
	shot vm && { _ok=1; break; }
	sleep 0.1
done
if [ "$_ok" = 1 ]; then
	pass "the guest's terminal is on dom0's output"
else
	sed 's/^/    /' "$WORKDIR/vm.out" | tail -3
	fail "the guest's terminal is not on dom0's output"
fi

# 5. Nothing refused, nothing copied: 4's pixels came as dma-bufs.
BAD='session vm1: (a buffer refused|vmm-gfx did not answer|'
BAD="${BAD}vmm-gfx could not export|its frame channel broke|first frame)"
if ! grep -qE "$BAD" "$LOG" && ! grep -qa 'frames copied' "$SERIAL"; then
	pass "no buffer refused, no export missed, no frame copied"
else
	grep -E "$BAD" "$LOG" | head -4 | sed 's/^/    /'
	grep -a 'frames copied' "$SERIAL" | head -2 | sed 's/^/    /'
	fail "a buffer refused, an export missed or a frame copied"
fi

# 6. Shown, vmm-gfx's GPU time moves; hidden, the VM draws nothing, so
# vmm-gfx's GPU stays idle.
_s=$(gfx_ns "$GFXPID")
sleep 2
_t=$(gfx_ns "$GFXPID")
echo "    vmm-gfx's GPU time shown 2 s: $(((${_t:-0} - ${_s:-0}) / 1000)) us"
if [ -n "$_s" ] && [ -n "$_t" ] && [ "$_t" -gt "$_s" ]; then
	pass "vmm-gfx's GPU time is read and grows while the VM is shown"
else
	fail "no GPU time read for vmm-gfx (pid '$GFXPID')"
fi
_n=$(lines_matching "$LOG" 'workspace 1 shown')
key -M logo -k 1 -m logo
wait_lines_above "$LOG" 'workspace 1 shown' "$_n" 100
# The work the VM sent before it was hidden drained first: vmm-gfx's GPU
# time the same over 0.1 s, 2 s at most.
_t0=$(now_cs)
_a=$(gfx_ns "$GFXPID")
while [ $(($(now_cs) - _t0)) -lt 200 ]; do
	sleep 0.1
	_p=$_a
	_a=$(gfx_ns "$GFXPID")
	[ "$_a" = "$_p" ] && break
done
_up=0
alive "$GFXPID" && _up=1
sleep 10
_b=$(gfx_ns "$GFXPID")
echo "    vmm-gfx's GPU time hidden 10 s: $(((${_b:-0} - ${_a:-0}) / 1000)) us"
if [ -n "$_a" ] && [ -n "$_b" ] && [ "$_up" = 1 ] && alive "$GFXPID" &&
    [ $((_b - _a)) -le 10000000 ]; then
	pass "a hidden VM uses at most 10 ms of GPU in 10 s"
else
	fail "a hidden VM's vmm-gfx kept the GPU busy, or none was read"
fi

# 7. Shown again: the buffer dom0 kept was built with the windows
# hidden, so it holds the guest's background where they were
# (doc/design-vm-frames.md, "Hidden workspaces"); the configure without
# HIDDEN is damage, and the guest's next frame has the terminal.  Its
# pixels on dom0's output within 2 s of the switch; the time to them is
# the measure's.
_n=$(lines_matching "$LOG" 'workspace 2 shown')
_t0=$(now_cs)
key -M logo -k 2 -m logo
wait_lines_above "$LOG" 'workspace 2 shown' "$_n" 100
# A capture that ends within 2 s had the pixels within 2 s; one that
# starts within 2 s may still end past it, so it is tried, not counted.
_dt=""
while [ $(($(now_cs) - _t0)) -lt 200 ]; do
	if shot back; then
		_dt=$(($(now_cs) - _t0))
		break
	fi
	sleep 0.1
done
[ -n "$_dt" ] && echo "    shown again to the VM's pixels: ${_dt}0 ms"
if [ -n "$_dt" ] && [ "$_dt" -le 200 ]; then
	pass "shown again, the VM's pixels are on dom0's output in 2 s"
else
	[ -f "$WORKDIR/back.out" ] &&
	    sed 's/^/    /' "$WORKDIR/back.out" | tail -3
	fail "shown again, the VM's pixels are not on dom0's output in 2 s"
fi

# 8. The VMM stopped, so the guest can send nothing, and vmm-gfx killed:
# the VM's GPU lost, its last good frame kept.  What the guest does
# then is the full Mesa's: its GPU renderer is lost, and a copied frame, if
# one comes, replaces the kept one.  The count of first frames read once
# it holds for 0.5 s, 2 s at most: a frame of the switch still on its
# way would count after the kill as a copied frame.
_t0=$(now_cs)
_f=$(lines_matching "$LOG" 'session vm1: first frame')
_s=$_t0
while [ $(($(now_cs) - _t0)) -lt 200 ] && [ $(($(now_cs) - _s)) -lt 50 ]; do
	sleep 0.1
	_p=$_f
	_f=$(lines_matching "$LOG" 'session vm1: first frame')
	[ "$_f" = "$_p" ] || _s=$(now_cs)
done
_n=$(wc -l < "$LOG")
ENDED=0
if alive "$VMMPID" && alive "$GFXPID" &&
    sudo -n kill -STOP "$VMMPID" && sudo -n kill -9 "$GFXPID" &&
    wait_lines_above "$LOG" \
    'session vm1: vmm-gfx ended; its frames are copied' 0 100; then
	ENDED=1
	pass "dom0 sees vmm-gfx end"
else
	fail "dom0 did not see vmm-gfx end (VMM '$VMMPID', vmm-gfx '$GFXPID')"
fi
if [ "$ENDED" = 1 ] && shot dead &&
    [ "$(lines_matching "$LOG" 'session vm1: first frame')" = "$_f" ]; then
	pass "after vmm-gfx's end the window keeps the VM's kept frame"
else
	[ -f "$WORKDIR/dead.out" ] &&
	    sed 's/^/    /' "$WORKDIR/dead.out" | tail -3
	tail -n "+$((_n + 1))" "$LOG" | grep 'session vm1' | sed 's/^/    /'
	fail "after vmm-gfx's end the window lost the VM's kept frame"
fi
[ -n "$VMMPID" ] && sudo -n kill -CONT "$VMMPID"
sleep 5
if shot after; then
	if [ "$(lines_matching "$LOG" 'session vm1: first frame')" = "$_f" ]
	then
		echo "    no copied frame came: the kept frame is shown"
	else
		echo "    a copied frame came and replaced the kept one"
	fi
	pass "5 s after, the VM going on, its window shows its pixels"
else
	sed 's/^/    /' "$WORKDIR/after.out" | tail -3
	fail "5 s after vmm-gfx's end, the VM's window lost its pixels"
fi
if [ "$(grep -c 'alert #08030001' "$LOG")" = 1 ] &&
    grep 'alert #08030001' "$LOG" | grep -q vm1; then
	pass "ALERT_GPU_LOST once, naming the VM"
else
	grep 'alert #' "$LOG" | sed 's/^/    /'
	fail "ALERT_GPU_LOST not raised once for the VM"
fi
if [ "$ENDED" = 1 ] && ! tail -n "+$((_n + 1))" "$LOG" |
    grep -qE 'alert #02040001|session vm1: a buffer refused'; then
	pass "no buffer refused and no ALERT_BUF_REFUSED at vmm-gfx's end"
else
	fail "vmm-gfx's end counted as a refusal, or not seen"
fi
if kill -0 "$WM_ROOT" 2> /dev/null; then
	pass "dom0 lives on"
else
	tail -5 "$LOG" | sed 's/^/    /'
	fail "dom0 died"
fi

tally_done
