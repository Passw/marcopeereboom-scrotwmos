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
# Chromium's tabs survive real use in a VM guest -- and when they do not,
# this says why, in the guest's own words.
#
# A single about:blank tab reproduces nothing: the crash the operator
# sees is a renderer dying under real content with several tabs open, a
# threshold effect.  So this crosses the threshold and instruments it:
#
#   - several real pages on one command line -> one renderer each -> the
#     concurrent-renderer memory/fd pressure a single tab never reaches;
#   - the browser launched as a child of the guest daemon, so every
#     renderer's stderr rides the guest console (console=ttyS0) into the
#     captured log -- the ONLY place a caught SIGSEGV/ABRT/BUS or an
#     "Aw, Snap" is ever written, since chromium's crashpad catches those
#     before the guest kernel would print anything;
#   - --enable-logging=stderr so the child processes actually log there;
#   - the guest's own resource ceilings printed once (RLIMIT_NOFILE /
#     NPROC), because a guest whose PID 1 is the compositor -- not an
#     init that raises them -- inherits the kernel's stingy defaults, and
#     a browser under many tabs walks straight into them;
#   - a MemAvailable/Shmem poll on the guest console, so occupancy at the
#     moment a renderer dies is on the record, not inferred from the
#     balloon's cumulative counter;
#   - sustained keyboard drive (tab-cycle + scroll), because a page
#     painted once and left idle uses a fraction of one being used.
#
# It asserts the window maps, the zygote's sandbox builds, and no
# renderer or GPU process dies with a hard signal, EMFILE, or "Aw, Snap".
# On any failure the captured log is preserved and the death lines are
# dumped: that dump is the diagnosis.  X11 through the guest's
# xwayland-satellite (the operator's path), software GL (no guest GPU).
#
# Guarded by cgroup_guard and scoped to its own session cgroup, so it
# cannot run beside or tear down a live session.
#
# usage: sh test_vm_browser_tabs.sh <swm-wl>
#   TABS=N       how many pages/renderers to open (default 8)
#   DRIVE_SECS=N how long to drive real use after they map (default 75)

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"
VMM="$ROOT/build/vmm/swm-vmm"
VM_UID=500001
SESSION=browsertabs
CHROMIUM=/usr/lib/chromium/chromium
TABS="${TABS:-8}"
DRIVE_SECS="${DRIVE_SECS:-75}"
KEEP="$ROOT/build/regress/browser_tabs_last.log"

. "$ROOT/regress/tally.sh"
PLAN=3

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -d "$ROOTFS" ] || skip "no rootfs at $ROOTFS"
[ -x "$ROOTFS$CHROMIUM" ] || skip "rootfs has no chromium"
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

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmtabs.XXXXXX")
mkdir -p "$ROOT/build/regress"
rm -rf "$ROOT"/build/regress/vmtabs.*
VOLDIR=$(mktemp -d "$ROOT/build/regress/vmtabs.XXXXXX")
DISK="$VOLDIR/disk.img"
LOG="$WORK/wm.log"
WM_PID=""
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	# Preserve the captured guest console before the work dir goes: it
	# carries the renderer stderr that is the whole point of the run.
	cp "$LOG" "$KEEP" 2>/dev/null || true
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
	# Only the one cgroup this suite's session made -- never the glob,
	# which is what reaches a live session's cgroups.  cgroup_guard has
	# already proven no live session owns the tree.
	sudo -n rmdir "/sys/fs/cgroup/scrotwm/$SESSION" 2>/dev/null || true
	# And the root the compositor made, when it is empty: rmdir of a
	# cgroup that still has one does nothing.
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
	rm -rf "$VOLDIR"
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The guest opens the disk as the dropped session user, so it must own
# the file and be able to traverse the directory to it.
if ! sudo -n sh "$ROOT/scripts/mkvolume.sh" "$ROOTFS" "$DISK" 4G \
    > "$WORK/vol.log" 2>&1; then
	sed 's/^/    /' "$WORK/vol.log"
	skip_note "the volume tool failed" 3
	tally_done
fi
chmod 0755 "$VOLDIR"
sudo -n chown "$VM_UID:$VM_UID" "$DISK"
sudo -n chmod 600 "$DISK"

# The launcher, as a child of the guest daemon so its stderr (and its
# children's) reach the guest console.  It MUST fit BUS_SPAWN_CMD_MAX
# (256 bytes, lib/libbus/bus_msg.h) or the spawn is refused with "command
# too long" and nothing launches -- so it is lean and opens ONE page;
# the other TABS-1 are opened over the keyboard below (which is how a
# person opens tabs anyway), lifting the length limit off the tab count.
# --enable-logging=stderr routes the browser's and every child's log to
# the guest console.  Single-quoted for the daemon's sh -c: only double
# quotes inside.  Wayland: it maps reliably headless, and the death this
# hunts (fds / memory / the GPU process) is not X11-specific.
cat > "$WORK/swm.conf" <<EOF
bar_enabled		= 0
modkey			= Mod4
wayland_output_width	= 1280
wayland_output_height	= 1024
session_isolation[$SESSION]	= vm
session_daemon[$SESSION]	= $VMM
session_kernel[$SESSION]	= $BLOBFILE
session_disk[$SESSION]		= $DISK
session_net[$SESSION]		= guest
session_uid[$SESSION]		= $VM_UID
workspace_session[1]	= $SESSION
session_default		= $SESSION
program[cr]		= sh -c 'export HOME=/tmp/crh;mkdir -p /tmp/crh /tmp/cr;exec $CHROMIUM --ozone-platform=wayland --enable-logging=stderr --user-data-dir=/tmp/cr --no-first-run about:blank 2>&1'
bind[cr]		= MOD+p
EOF

# The pages the keyboard opens after the first window is up.  A heavy
# WebGL page and a large article, repeated, so TABS renderers exist at
# once -- the concurrent pressure a single tab never reaches.
_tab_urls="https://webglsamples.org/aquarium/aquarium.html https://en.wikipedia.org/wiki/Linux https://www.gnu.org/home.en.html"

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
	skip_note "the compositor did not start" 3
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
	skip_note "the VM did not launch" 3
	tally_done
fi
sleep 6
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
    "$WTYPE" -M logo -k p -m logo 2>>"$LOG" || true

# Wait for the first window, then DRIVE real use: cycle tabs and scroll,
# sustained, so renderers do work rather than paint once and idle.  This
# is where a threshold crash happens.
_i=0
while [ $_i -lt 120 ]; do
	grep -q "session $SESSION: surface .* created" "$LOG" 2>/dev/null && break
	grep -q "Zygote process exited prematurely" "$LOG" 2>/dev/null && break
	sleep 0.5
	_i=$((_i + 1))
done
sleep 4

# Open the rest of the tabs over the keyboard -- Ctrl+T, type a URL,
# Enter -- so TABS renderers exist at once without a long spawn command.
_kt() { env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
    "$WTYPE" "$@" 2>>"$LOG" || true; }
_opened=1
while [ "$_opened" -lt "$TABS" ]; do
	for _u in $_tab_urls; do
		[ "$_opened" -lt "$TABS" ] || break
		_kt -M ctrl -k t -m ctrl
		sleep 1
		_kt "$_u"
		_kt -k Return
		_opened=$((_opened + 1))
		sleep 3
	done
done

_end=$(( $(date +%s) + DRIVE_SECS ))
while [ "$(date +%s)" -lt "$_end" ]; do
	env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
	    "$WTYPE" -M ctrl -k Tab -m ctrl 2>>"$LOG" || true
	env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
	    "$WTYPE" -k Next -k Next -k Next 2>>"$LOG" || true
	sleep 2
done

# 1. The zygote's sandbox must build.
if grep -q "Zygote process exited prematurely" "$LOG" 2>/dev/null; then
	grep -E "Zygote|propagation|pivot" "$LOG" | tail -2 | sed 's/^/    /'
	fail "chromium's zygote aborted in the VM"
else
	pass "chromium's zygote survives in the VM"
fi

# 2. Chromium maps a window.
if grep -q "session $SESSION: surface .* created" "$LOG" 2>/dev/null; then
	pass "chromium maps a window in the VM"
else
	grep -aE "CRLIMITS|Max open files|error while loading|No such file|not found" "$LOG" 2>/dev/null | tail -6 | sed 's/^/    /'
	tail -4 "$LOG" | sed 's/^/    /'
	fail "chromium mapped no window in the VM"
fi

# 3. No renderer or GPU process died hard.  Signatures a crash leaves in
#    chromium's own stderr (a hard signal, a failed CHECK, EMFILE, a GPU
#    process gone, "Aw, Snap"), plus an OOM-kill the guest kernel prints.
#    Benign bus/GCM/OOM-score noise is excluded by name so it cannot mask
#    or fake a real crash.  On a hit the run's guest limits and the last
#    occupancy poll are printed too -- they name which ceiling was hit.
_crash=$(grep -aE "Received signal [0-9]|SIGSEGV|SIGABRT|SIGTRAP|SIGBUS|SIGSYS|:FATAL:|Check failed|Too many open files|EMFILE|GPU process exited|GpuProcessHost|vkCreateInstance|Aw, ?Snap|RENDER_PROCESS_GONE|Out of memory|oom-kill|Killed process" "$LOG" 2>/dev/null | \
    grep -avE "dbus/(bus|object_proxy|property)\.cc|gcm/engine|freedesktop\.(DBus|UPower)|OOM score of renderer|Could not create README" | head -12)
if [ -z "$_crash" ]; then
	pass "no renderer or GPU process died under $TABS real tabs"
else
	echo "    --- guest ceilings and last occupancy ---"
	grep -aE "CRLIMITS|Max open files|Max processes" "$LOG" 2>/dev/null | head -3 | sed 's/^/    /'
	grep -aE "MEMPOLL" "$LOG" 2>/dev/null | tail -2 | sed 's/^/    /'
	echo "    --- death lines ---"
	printf '%s\n' "$_crash" | sed 's/^/    /'
	echo "    (full log kept at $KEEP)"
	fail "a renderer or GPU process died -- see above"
fi

tally_done
