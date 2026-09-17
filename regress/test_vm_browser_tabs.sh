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
# Chromium's tabs survive real use in a VM guest.
#
# A single about:blank tab tells us nothing: the crash the operator sees
# is a renderer dying under real content, several tabs at once.  So this
# launches the actual chromium from the rootfs with several real pages
# on the command line -- one renderer per page -- as a child of the
# guest's own daemon, so the renderer's stderr rides the guest console
# into the log this reads.  It runs on X11 (--ozone-platform=x11), the
# path the guest presents through xwayland-satellite and the one the
# operator hits; the guest has no GPU, so this exercises the software GL
# stack the rootfs ships (swrast/llvmpipe, chromium's SwiftShader).
#
# The window must map, the zygote must not abort, and no renderer or GPU
# process may die with a hard signal or chromium's own "Aw, Snap"; the
# captured stderr is dumped on any failure, because that stderr IS the
# diagnosis and lives nowhere else once the guest is gone.
#
# This suite writes the cgroup hierarchy through the compositor it boots,
# so cgroup_guard refuses to run it beside a live session, and its
# cleanup removes only the one session cgroup it made -- never the glob.
#
# usage: sh test_vm_browser_tabs.sh <swm-wl>

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"
VMM="$ROOT/build/vmm/swm-vmm"
VM_UID=500001
SESSION=browsertabs
CHROMIUM=/usr/lib/chromium/chromium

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
	# already proven no live session owns the tree, and the name is this
	# suite's own, so there is nothing of anyone else's here to remove.
	sudo -n rmdir "/sys/fs/cgroup/scrotwm/$SESSION" 2>/dev/null || true
	rm -rf "$VOLDIR"
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT INT TERM HUP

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

# Several real pages -> several renderers, the shape that crashes where
# one tab does not.  A writable HOME on the guest tmpfs so crashpad and
# the profile have somewhere to live; stderr merged so the renderer's
# own words reach the guest console and this log.
_urls="https://example.com https://en.wikipedia.org/wiki/Linux https://www.gnu.org https://webglsamples.org/aquarium/aquarium.html"
cat > "$WORK/swm.conf" <<EOF
bar_enabled		= 0
modkey			= Mod4
wayland_output_width	= 1280
wayland_output_height	= 1024
session_isolation[$SESSION]	= vm
session_daemon[$SESSION]	= $VMM
session_kernel[$SESSION]	= $BLOBFILE
session_disk[$SESSION]		= $DISK
session_net[$SESSION]		= nat
session_uid[$SESSION]		= $VM_UID
workspace_session[1]	= $SESSION
session_default		= $SESSION
program[cr]		= sh -c 'mkdir -p /tmp/cr /tmp/crh; export HOME=/tmp/crh; exec $CHROMIUM --ozone-platform=x11 --user-data-dir=/tmp/cr --no-first-run --no-default-browser-check $_urls 2>&1'
bind[cr]		= MOD+p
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

# Chromium forks a zygote, a GPU process and one renderer per page, then
# each fetches and paints; a renderer that dies under real content dies
# in this window.
_i=0
while [ $_i -lt 120 ]; do
	grep -q "session $SESSION: surface .* created" "$LOG" 2>/dev/null && break
	grep -q "Zygote process exited prematurely" "$LOG" 2>/dev/null && break
	sleep 0.5
	_i=$((_i + 1))
done
sleep 40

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
	tail -6 "$LOG" | sed 's/^/    /'
	fail "chromium mapped no window in the VM"
fi

# 3. No renderer or GPU process died hard.  The signatures a crash
#    leaves in chromium's own stderr: a hard signal, a failed CHECK, a
#    GPU process gone, the "Aw, Snap" page.  The benign noise a guest
#    without a system bus always prints (dbus, GCM, the OOM-score adjust
#    that needs a capability the sandbox drops) is excluded by name so
#    it can never mask or fake a real crash.
_crash=$(grep -aE "Received signal [0-9]|SIGSEGV|SIGABRT|SIGTRAP|SIGBUS|:FATAL:|Check failed|GPU process exited unexpectedly|GpuProcessHost|renderer process.*(crash|kill)|Aw, ?Snap|RENDER_PROCESS_GONE|exited prematurely" "$LOG" 2>/dev/null | \
    grep -avE "dbus|gcm|GCM|UPower|NameHasOwner|OOM score|README" | head -8)
if [ -z "$_crash" ]; then
	pass "no renderer or GPU process died under several real tabs"
else
	printf '%s\n' "$_crash" | sed 's/^/    /'
	fail "a renderer or GPU process died -- see the captured stderr above"
fi

tally_done
