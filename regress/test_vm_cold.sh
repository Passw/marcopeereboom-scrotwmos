#!/bin/sh
#
# Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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

# test_vm_cold.sh -- a disposable's cold start, key press to first frame.
#
# A disposable boots cold each time: no memory snapshot is cloned and
# no page is merged (design-disposable.md, rule 11).  So its start time
# is what the owner waits, every time.  COLD_STARTS starts of a shape
# whose program is wl_testapp, each from its key (the time taken just
# before wtype sends MOD+Shift+F7; the shapes' list it opens picks the
# first at once, disp_pick, so that press is the pick that starts the
# shape) to the compositor's "first frame" line for it
# (the time taken when the line is seen, polled every 10 ms), each
# ended by its window's close before the next.  The p99 of them, by
# nearest rank, is held to COLD_BAR_MS.
#
# The bar: 20 starts on moid (i5-11400, KVM, not nested) took 658 to
# 707 ms, p50 683, p99 707; the bar is twice the p99, rounded up to
# 1500 ms.  A bar near its measure fails on a loaded box for no fault
# of the code (vm_load's did); twice still fails a start that got
# twice as slow.
#
# usage: test_vm_cold.sh <swm-wl>

SWM_WL="${1:?usage: $0 <swm-wl>}"

# A1 the owner runs, A2 every start drew and ended, A3 the p99 under
# the bar, A4 the VMM asks no merge and no generation ID, A5 the host
# merges no page during the run.
PLAN=5
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VMM="$ROOT/build/vmm/swm-vmm"
TESTAPP="$ROOT/build/regress/wl_testapp"
WTYPE="$(command -v wtype 2>/dev/null || true)"
ROOTFS="${ROOTFS:-$HOME/scrotwmos-root}"
VMUID=500003
COLD_STARTS="${COLD_STARTS:-20}"
COLD_BAR_MS="${COLD_BAR_MS:-1500}"

echo "=== VM cold start tests ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$SWM_WL" ] || skip "no swm-wl"
[ -x "$TESTAPP" ] || skip "no wl_testapp (make -C regress)"
[ -n "$WTYPE" ] || skip "no wtype"
sudo -n true 2>/dev/null || skip "no passwordless sudo (privsep)"
cgroup_guard
[ -d "$ROOTFS/usr/share/X11/xkb" ] || skip "no xkb data in $ROOTFS"
guest_blob

sweep_dead /tmp/swm-vmcold
sweep_dead "$ROOT/build/regress/swm-vmcold"

WORKDIR=$(run_dir /tmp/swm-vmcold)
[ -n "$WORKDIR" ] && [ -d "$WORKDIR" ] || exit 1
LOG="$WORKDIR/wm.log"
SERIAL="$WORKDIR/serial.log"
WM_ROOT=""
VOLDIR=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	trap - EXIT
	kill_bounded "$WM_ROOT" 50
	sudo -n umount "$WORKDIR/mnt" 2>/dev/null || true
	[ -n "$VOLDIR" ] && sudo -n rm -rf "$VOLDIR"
	sudo -n rm -rf "$WORKDIR" 2>/dev/null || rm -rf "$WORKDIR"
	cgroup_sweep
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The owner's disk, and the shape's: a copy of it with wl_testapp in,
# read-only to every disposable uid.
guest_disk swm-vmcold "$VMUID"
SHAPE_DISK="$VOLDIR/shape.img"
mkdir -p "$WORKDIR/mnt"
sudo -n cp --reflink=auto "$DISK" "$SHAPE_DISK" &&
    sudo -n mount -o loop "$SHAPE_DISK" "$WORKDIR/mnt" &&
    sudo -n install -m 0755 "$TESTAPP" "$WORKDIR/mnt/usr/local/bin/" &&
    sudo -n umount "$WORKDIR/mnt" &&
    sudo -n chown 0:0 "$SHAPE_DISK" && sudo -n chmod 0644 "$SHAPE_DISK" ||
    skip "the shape's disk not made"

cat > "$WORKDIR/swm.conf" <<EOF
bar_enabled		= 0
guru_grab		= 0
modkey			= Mod4
wayland_output_width	= 1280
wayland_output_height	= 720
session_isolation[vm1]	= vm
session_daemon[vm1]	= $VMM
session_kernel[vm1]	= $BLOBFILE
session_disk[vm1]	= $DISK
session_uid[vm1]	= $VMUID
session_class[cold]	= disposable
session_isolation[cold]	= vm
session_daemon[cold]	= $VMM
session_kernel[cold]	= $BLOBFILE
session_disk[cold]	= $SHAPE_DISK
session_program[cold]	= testapp
session_disposable[vm1]	= cold
workspace_session[2]	= vm1
session_default		= host
program[testapp]	= wl_testapp -t cold
bind[disposable]	= MOD+Shift+F7
$(disp_pick)
EOF

unset LD_PRELOAD
vm_launch
if ! wait_log 'session vm1: handshake ok' "$LOG" 1200; then
	grep 'session vm1' "$LOG" | tail -3 | sed 's/^/    /'
	fail "the owner VM did not come up"
	skip_note "no start measured" 4
	tally_done
fi
pass "the owner VM runs"
SOCK=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
key() {
	env -u DISPLAY XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$SOCK" \
	    "$WTYPE" "$@" 2>>"$LOG" || true
}
key -M logo -k 2 -m logo
wait_log 'workspace 2 shown' "$LOG" 100 || true

# now_ms: the time, in milliseconds.
now_ms() {
	echo $(($(date +%s%N) / 1000000))
}
: > "$WORKDIR/ms"
_i=1
_ok=0
while [ "$_i" -le "$COLD_STARTS" ]; do
	_t0=$(now_ms)
	key -M logo -M shift -k F7 -m shift -m logo
	_n=0
	until grep -q "session cold-$_i: first frame" "$LOG" 2>/dev/null; do
		_n=$((_n + 1))
		[ "$_n" -lt 6000 ] || break
		sleep 0.01
	done
	[ "$_n" -lt 6000 ] || break
	echo $(($(now_ms) - _t0)) >> "$WORKDIR/ms"
	key -M logo -k x -m logo
	wait_log "session cold-$_i: .*session gone" "$LOG" 600 || break
	_ok=$_i
	_i=$((_i + 1))
done
if [ "$_ok" -eq "$COLD_STARTS" ]; then
	pass "$COLD_STARTS starts each drew its first frame and ended"
else
	grep "cold-$_i" "$LOG" | tail -4 | sed 's/^/    /'
	fail "start $_i of $COLD_STARTS did not draw or did not end"
fi

# Nearest rank: the k-th of n sorted, k = ceil(n * p / 100).
rank() {
	_k=$(( ($2 * $1 + 99) / 100 ))
	[ "$_k" -ge 1 ] || _k=1
	sort -n "$WORKDIR/ms" | sed -n "${_k}p"
}
_n=$(wc -l < "$WORKDIR/ms" | tr -d ' ')
if [ "$_n" -gt 0 ]; then
	_p50=$(rank 50 "$_n")
	_p90=$(rank 90 "$_n")
	_p99=$(rank 99 "$_n")
	_max=$(sort -n "$WORKDIR/ms" | tail -1)
	echo "    starts $_n: p50 $_p50 ms, p90 $_p90 ms, p99 $_p99 ms," \
	    "max $_max ms; each: $(tr '\n' ' ' < "$WORKDIR/ms")"
	if [ "$_n" -eq "$COLD_STARTS" ] && [ "$_p99" -le "$COLD_BAR_MS" ]; then
		pass "the p99 start, $_p99 ms, is under $COLD_BAR_MS ms"
	else
		fail "the p99 start, $_p99 ms of $_n, is not under $COLD_BAR_MS ms"
	fi
else
	fail "no start measured"
fi

if grep -rqE 'MADV_MERGEABLE|PR_SET_MEMORY_MERGE|vmgenid|VMGENID' \
    "$ROOT/vmm"; then
	grep -rnE 'MADV_MERGEABLE|PR_SET_MEMORY_MERGE|vmgenid|VMGENID' \
	    "$ROOT/vmm" | sed 's/^/    /'
	fail "the VMM asks pages merged or a generation ID"
else
	pass "the VMM asks no page merged and no generation ID"
fi
_ksm=$(cat /sys/kernel/mm/ksm/run 2>/dev/null || echo 0)
if [ "$_ksm" = 0 ]; then
	pass "the host merged no page during the run"
else
	fail "the host's KSM runs ($_ksm): starts not cold"
fi

tally_done
