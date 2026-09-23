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
# test_vm_balloon.sh -- the guest gives memory back, proven live.
#
# The unit suite (test_vballoon) drives the balloon's ring; this proves
# the payoff on a booted guest: virtio-balloon free-page reporting means
# a cooperative guest's freed pages leave the VMM's host RSS without the
# host asking.  The guest RAM is the VMM's own
# MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE mapping, so a page the guest
# touches faults a host page (RSS up) and a page the guest frees and
# reports is madvise(MADV_DONTNEED)'d away (RSS down).  So: hog a fixed
# amount of the guest's tmpfs, watch the VMM's VmRSS climb, free it, watch
# VmRSS settle back.
#
# The mechanism is deterministic; the measurement is not exact -- free
# page reporting is asynchronous and threshold-driven, so the drop lags
# and can be partial, and the VMM's RSS carries a fixed baseline (the
# framebuffer, bounce buffers, stacks).  So the workload is a fixed hog
# and the assertions are tolerant: the hog must fault most of its size
# into RSS, and freeing must give back at least half of that within a
# bounded poll.
#
# An RSS drop alone is not proof -- host memory pressure could evict the
# VMM's cold pages with the balloon dead.  So the VMM logs a running
# total of what free-page reporting madvise'd away, and the test asserts
# that total grew across the free: the drop is tied to the mechanism, not
# to kswapd.  A balloon turned off would report nothing and leave RSS at
# the peak, so both the counter and the RSS assertions would fail.
#
# Privsep only -- the VMM runs as the session_uid under the monitor.  The
# guest's /tmp is tmpfs (RAM-backed), which the hog probe verifies, so the
# hog is guest anon RAM and not disk-backed page cache.
#
# usage: test_vm_balloon.sh <swm-wl>

SWM_WL="${1:?usage: $0 <swm-wl>}"

# A1 launched, A2 no botched-drop SIGKILL, A3 the hog faults into the
# VMM's RSS, A4 freeing it gives at least half back, A5 the balloon
# reported the reclaim (the drop is the mechanism, not host pressure).
PLAN=5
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

exited() {
	_s=$(sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f1)
	case "$_s" in
	"" | Z)	return 0 ;;
	esac
	return 1
}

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

# The VMM's resident size in KiB, or empty if it is gone.
vmm_rss() {
	awk '/^VmRSS:/ { print $2 }' "/proc/$1/status" 2>/dev/null
}

# The balloon's lifetime reclaimed total (KiB) from the last line it
# logged to the VMM's stderr, or 0 if it has reported nothing yet.  This
# is the positive signal that free-page reporting -- not host pressure --
# moved the RSS.
reclaimed_kib() {
	_v=$(grep -a 'virtio-balloon: reclaimed' "$LOG" 2>/dev/null | tail -1 |
	    sed -n 's/.*reclaimed \([0-9]*\) KiB.*/\1/p')
	echo "${_v:-0}"
}

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VMM="$ROOT/build/vmm/swm-vmm"
WTYPE="$(command -v wtype 2>/dev/null || true)"
ROOTFS="${ROOTFS:-$HOME/scrotwmos-root}"
VMUID=500002
HOG_MB=512
HOG_KIB=$((HOG_MB * 1024))

echo "=== VM balloon tests ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -x "$SWM_WL" ] || skip "no swm-wl"
sudo -n true 2>/dev/null || skip "no passwordless sudo (privsep)"
cgroup_guard
[ -d "$ROOTFS/usr/share/X11/xkb" ] || skip "no xkb data in $ROOTFS"

BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index" \
    2>/dev/null)
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] || skip "no guest-std blob (make kernel)"

# A SIGKILL'd prior run (the trap cannot fire on -9) leaves a root-owned
# WORKDIR; sweep with sudo so a root subdir cannot be stranded.
for _d in /tmp/swm-vmballoon.*; do
	[ -e "$_d" ] && sudo -n rm -rf "$_d" 2>/dev/null
done
rm -rf "$ROOT"/build/regress/swm-vmballoon.* 2>/dev/null || true

WORKDIR=$(mktemp -d /tmp/swm-vmballoon.XXXXXX)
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
	[ -n "$VOLDIR" ] && rm -rf "$VOLDIR"
	sudo -n rm -rf "$WORKDIR" 2>/dev/null || rm -rf "$WORKDIR"
	for _cg in /sys/fs/cgroup/scrotwm/*; do
		[ -d "$_cg" ] && sudo -n rmdir "$_cg" 2>/dev/null || true
	done
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The guest's disk, given to the session uid (the monitor opens it as
# that uid), its enclosing dir made traversable, and every ancestor
# checked for o+x so a 0700 home is a clean skip, not a boot failure.
mkdir -p "$ROOT/build/regress"
VOLDIR=$(mktemp -d "$ROOT/build/regress/swm-vmballoon.XXXXXX")
DISK="$VOLDIR/disk.img"
sudo -n sh "$ROOT/scripts/mkvolume.sh" "$ROOTFS" "$DISK" 4G \
    > "$WORKDIR/mkvolume.log" 2>&1 || {
	sed 's/^/    /' "$WORKDIR/mkvolume.log"
	skip "the volume tool failed"
}
sudo -n chown "$VMUID:$VMUID" "$DISK" || skip "cannot own the disk"
chmod 0755 "$VOLDIR"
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

# A VM session on workspace 2, sized so the hog fits with headroom (no
# session_mem_max: a cgroup cap would fight the balloon, which is the
# whole point).  Two probes: hog fills the guest's tmpfs, free removes
# it; each prints a Z-tagged end marker.
cat > "$WORKDIR/swm.conf" <<EOF
bar_enabled		= 0
modkey			= Mod4
wayland_output_width	= 1280
wayland_output_height	= 720
session_isolation[vm]	= vm
session_daemon[vm]	= $VMM
session_kernel[vm]	= $BLOBFILE
session_disk[vm]	= $DISK
session_cpu_max[vm]	= 150
session_ram[vm]		= 2G
session_uid[vm]		= $VMUID
workspace_session[2]	= vm
session_default		= host
program[hog]	= sh -c 'dd if=/dev/zero of=/tmp/hog bs=1M count=$HOG_MB 2>/dev/null; sync; echo ZHFS=\$(stat -f -c %T /tmp); echo ZHOG=\$(stat -c %s /tmp/hog 2>/dev/null)'
bind[hog]	= MOD+Shift+h
program[fre]	= sh -c 'rm -f /tmp/hog; sync; echo ZFRE'
bind[fre]	= MOD+Shift+r
EOF

# The set of swm-vmm processes already running (Marco may have live VM
# sessions); ours is the one that appears after launch.
_before=$(pgrep -x swm-vmm 2>/dev/null | tr '\n' ' ')

sudo -n env WLR_BACKENDS=headless WLR_RENDERER=pixman \
    XDG_RUNTIME_DIR="$WORKDIR" HOME="$HOME" \
    "$SWM_WL" -f "$WORKDIR/swm.conf" > "$SERIAL" 2> "$LOG" &
WM_ROOT=$!

# A1: the session launches.
if wait_log 'session vm: launched (pid' "$LOG" 1200; then
	pass "the vm session launches"
else
	tail -6 "$LOG" | sed 's/^/    /'
	fail "the vm session did not launch"
	skip_note "no session, the balloon is not exercised" 4
	tally_done
fi

# A2: the guest compositor comes up without a botched-drop SIGKILL.
if wait_log 'entering event loop' "$SERIAL" 600 &&
    ! grep -qa 'compositor keeps groups' "$SERIAL"; then
	pass "the guest compositor is up, no botched-drop SIGKILL"
else
	grep -a 'compositor keeps groups' "$SERIAL" | sed 's/^/    /'
	fail "the guest compositor was killed or never came up"
fi

if [ -z "$WTYPE" ]; then
	skip_note "wtype missing; the balloon is not driven" 3
	tally_done
fi

# Our VMM is the swm-vmm that (a) appeared after launch and (b) runs as
# our session_uid.  The flip makes the VMM run as VMUID, and the monitor
# keeps that number unique among live sessions, so uid + newness pins it
# even if Marco starts another VM mid-boot.  (No process substitution --
# loksh has none.)
VMMPID=""
for _p in $(pgrep -x swm-vmm 2>/dev/null); do
	case " $_before " in
	*" $_p "*)	continue ;;		# already running, not ours
	esac
	[ "$(stat -c %u "/proc/$_p" 2>/dev/null)" = "$VMUID" ] || continue
	VMMPID="$_p"
	break
done
if [ -z "$VMMPID" ] || [ -z "$(vmm_rss "$VMMPID")" ]; then
	skip_note "no VMM pid/RSS for this guest; not measured" 3
	tally_done
fi

_sock=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)
if [ -z "$_sock" ]; then
	skip_note "no wayland socket parsed; the balloon is not driven" 3
	tally_done
fi

# The compositor logs a child's output prefixed with the command string,
# so match "] <marker>", never the bare marker (it is in the prefix too).
key() {
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>>"$LOG" || true
	sleep 1
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k "$1" -m shift -m logo 2>>"$LOG" || true
	wait_log "] $2" "$SERIAL" 600
}
# Did the guest print this line (as real output, not the command echo)?
said() { grep -qa "] $1" "$SERIAL"; }

# Baseline: sample until VmRSS is stable across two reads (a fixed sleep
# can catch userland still faulting in, which inflates GREW and, worse,
# keeps climbing during the free and hides the drop).
BASE=$(vmm_rss "$VMMPID")
[ -n "$BASE" ] || { skip_note "VMM gone before baseline; not measured" 3; tally_done; }
_j=0
while [ "$_j" -lt 20 ]; do
	sleep 0.5
	_r=$(vmm_rss "$VMMPID")
	[ -n "$_r" ] || break
	_d=$((_r - BASE)); [ "$_d" -lt 0 ] && _d=$((-_d))
	BASE="$_r"
	[ "$_d" -lt 4096 ] && break			# within ~4 MiB: settled
	_j=$((_j + 1))
done

R0=$(reclaimed_kib)		# the balloon's reclaim total before the hog

# Hog: fill HOG_MB of the guest's tmpfs.  Gate on the probe's own end
# marker so a keystroke that never ran the program is a failure, not a
# measure-anyway; require /tmp to be tmpfs and the file to have actually
# filled, so a short/ENOSPC hog is distinct from a dead balloon.
HOG_OK=0
if key h 'ZHOG=' && said 'ZHFS=tmpfs'; then
	_sz=$(grep -a '] ZHOG=' "$SERIAL" | tail -1 |
	    sed -n 's/.*ZHOG=\([0-9]*\).*/\1/p')
	[ -n "$_sz" ] && [ "$_sz" -ge $((HOG_MB * 1024 * 1024 * 9 / 10)) ] &&
	    HOG_OK=1
fi
PEAK=$(vmm_rss "$VMMPID"); [ -n "$PEAK" ] || PEAK="$BASE"
_j=0
while [ "$_j" -lt 15 ]; do
	_r=$(vmm_rss "$VMMPID")
	[ -n "$_r" ] && [ "$_r" -gt "$PEAK" ] && PEAK="$_r"
	sleep 0.2
	_j=$((_j + 1))
done

GREW=$((PEAK - BASE))
NEED=$((HOG_KIB * 6 / 10))
if [ "$HOG_OK" -eq 1 ] && [ "$GREW" -ge "$NEED" ]; then
	pass "the guest's hog faults into the VMM's RSS (grew ${GREW}K >= ${NEED}K)"
else
	echo "    hog_ok=$HOG_OK base=${BASE}K peak=${PEAK}K grew=${GREW}K need=${NEED}K"
	fail "the hog did not run cleanly or did not grow the VMM's RSS"
fi

# Free it and poll VmRSS down; free page reporting is async, so a bounded
# window and the low-water mark.
key r ZFRE || true
SETTLED="$PEAK"
_j=0
while [ "$_j" -lt 40 ]; do
	_r=$(vmm_rss "$VMMPID")
	[ -n "$_r" ] && [ "$_r" -lt "$SETTLED" ] && SETTLED="$_r"
	[ $((PEAK - SETTLED)) -ge $((GREW / 2)) ] && break
	sleep 0.5
	_j=$((_j + 1))
done

# A4: at least half the grown RSS came back.  WANT is floored absolutely
# so RSS jitter cannot satisfy a tiny GREW from a hog that never ran, and
# gated on the hog having really grown so this cannot pass on a dead hog.
BACK=$((PEAK - SETTLED))
WANT=$((GREW / 2))
_floor=$((HOG_KIB * 3 / 10))
[ "$WANT" -lt "$_floor" ] && WANT="$_floor"
if [ "$GREW" -ge "$NEED" ] && [ "$BACK" -ge "$WANT" ]; then
	pass "freeing gives at least half the hog back (reclaimed ${BACK}K >= ${WANT}K)"
else
	echo "    base=${BASE}K peak=${PEAK}K settled=${SETTLED}K back=${BACK}K want=${WANT}K"
	fail "the VMM's RSS did not fall after the guest freed the hog"
fi

# A5: the balloon reported the reclaim -- the RSS drop is free-page
# reporting's madvise, not host pressure evicting cold pages.  The counter
# grows on the same madvise that drops RSS, so poll it across the free.
_j=0
while [ "$_j" -lt 20 ]; do
	[ $(( $(reclaimed_kib) - R0 )) -ge $((HOG_KIB * 4 / 10)) ] && break
	sleep 0.5
	_j=$((_j + 1))
done
R1=$(reclaimed_kib)
REPORTED=$((R1 - R0))
WANTR=$((HOG_KIB * 4 / 10))
if [ "$REPORTED" -ge "$WANTR" ]; then
	pass "the balloon reported the reclaim (${REPORTED}K >= ${WANTR}K madvised)"
else
	echo "    r0=${R0}K r1=${R1}K reported=${REPORTED}K want=${WANTR}K"
	fail "the balloon did not report reclaiming the freed pages"
fi

tally_done
