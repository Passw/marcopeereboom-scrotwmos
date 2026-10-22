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
# A browser's own sandbox comes up inside a VM guest, and the guest has
# the net.
#
# Chromium's zygote builds its sandbox by unsharing a user namespace and
# then pivot_root'ing into an empty directory.  pivot_root refuses to
# run while "/" is the shared mount PID 1 inherited, so the guest init
# has to make the tree private first; without that the zygote aborts
# ("Zygote process exited prematurely") and nothing renders.  User
# namespaces need CONFIG_USER_NS in the guest kernel, and the page it
# loads needs DNS over the session's NAT.
#
# Rather than a proxy, this boots one real VM (net=nat) and launches the
# actual chromium from the rootfs, then reads the guest's own output:
# the zygote must not abort, chromium must map a window, and a name must
# resolve.  unshare(1) is a poor proxy here -- it tries to change the
# propagation of a mount owned by the ancestor user namespace, which
# stays refused even when pivot_root works -- so the browser is the test.
#
# usage: sh test_vm_sandbox.sh <swm-wl>

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWM_WL="${1:-$ROOT/build/bin/swm-wl/swm-wl}"
case "$SWM_WL" in /*) ;; *) SWM_WL="$PWD/$SWM_WL" ;; esac
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"
VMM="$ROOT/build/vmm/swm-vmm"
VM_UID=500001
CHROMIUM=/usr/lib/chromium/chromium

. "$ROOT/regress/tally.sh"
PLAN=4

[ -x "$SWM_WL" ] || skip "no swm-wl at $SWM_WL"
[ -x "$VMM" ] || skip "no swm-vmm (make vmm)"
[ -d "$ROOTFS" ] || skip "no rootfs at $ROOTFS"
[ -x "$ROOTFS$CHROMIUM" ] || skip "rootfs has no chromium to test the sandbox with"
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

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmsbx.XXXXXX")
HOMEDIR="$WORK/home"
mkdir -p "$HOMEDIR"
sudo -n chown "$VM_UID:$VM_UID" "$HOMEDIR" 2>/dev/null || chmod 777 "$HOMEDIR"
mkdir -p "$ROOT/build/regress"
rm -rf "$ROOT"/build/regress/vmsbx.*
VOLDIR=$(mktemp -d "$ROOT/build/regress/vmsbx.XXXXXX")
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
	# Only this suite's own session cgroup -- never the /scrotwm/* glob,
	# which is what reaches a live session (cgroup_guard has proven none
	# is here, but the scoped teardown is the discipline the sibling
	# suites keep).
	sudo -n rmdir /sys/fs/cgroup/scrotwm/vm 2>/dev/null || true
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
	skip_note "the volume tool failed" 4
	tally_done
fi
chmod 0755 "$VOLDIR"
sudo -n chown "$VM_UID:$VM_UID" "$DISK"
sudo -n chmod 600 "$DISK"

cat > "$WORK/swm.conf" <<EOF
bar_enabled		= 0
modkey			= Mod4
wayland_output_width	= 1280
wayland_output_height	= 1024
session_isolation[vm]	= vm
session_daemon[vm]	= $VMM
session_kernel[vm]	= $BLOBFILE
session_disk[vm]		= $DISK
session_net[vm]		= guest
session_uid[vm]		= $VM_UID
workspace_session[1]	= vm
session_default		= vm
program[cr]		= sh -c 'getent ahosts one.one.one.one>/dev/null;echo SBX_DNS=\$?;HOME=/tmp exec /usr/lib/chromium/chromium --ozone-platform=wayland --user-data-dir=/tmp/cr about:blank'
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
	skip_note "the compositor did not start" 4
	tally_done
fi
_i=0
while [ $_i -lt 200 ]; do
	grep -qE "session vm: (handshake ok|first frame)" "$LOG" 2>/dev/null && break
	grep -q "session vm: launch failed" "$LOG" 2>/dev/null && break
	sleep 0.2
	_i=$((_i + 1))
done
if grep -q "session vm: launch failed" "$LOG" 2>/dev/null; then
	grep "session vm" "$LOG" | tail -3 | sed 's/^/    /'
	skip_note "the VM did not launch" 4
	tally_done
fi

# 0. A run off PID 1 keeps a nat VM's NIC: its host owns the network, and
#    only the appliance under dom0_net = none gives nat none.  A nat
#    VM's ip= has no dns0 -- dom0 sends no DNS on -- so its PID 1 binds
#    no resolver: the volume's own stays.
if grep -q "session vm: net tap .* up, guest" "$LOG" 2>/dev/null &&
    ! grep -q "takes no lease; no NIC" "$LOG" 2>/dev/null &&
    grep -a "cmdline: " "$LOG" | grep -q "ip=[0-9.]*::[0-9.]*:[0-9.]*:::off\( \|\$\)" &&
    ! grep -aq "resolv: " "$LOG" 2>/dev/null; then
	pass "a dev run's nat VM keeps its tap, and its volume's resolver"
else
	grep -a "session vm: net\|no NIC\|resolv: \|cmdline: " "$LOG" |
	    tail -4 | sed 's/^/    /'
	fail "a dev run's nat VM lost its tap, or got a gateway resolver"
fi
sleep 6
env -u DISPLAY XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="$SOCK" \
    "$WTYPE" -M logo -k p -m logo 2>>"$LOG" || true

# Chromium needs a while to fork its zygote, render, and fetch a page.
_i=0
while [ $_i -lt 90 ]; do
	grep -q "session vm: surface .* created" "$LOG" 2>/dev/null && break
	grep -q "Zygote process exited prematurely" "$LOG" 2>/dev/null && break
	sleep 0.5
	_i=$((_i + 1))
done
sleep 3

# 1. The zygote must not abort — this is the make-private regression.
if grep -q "Zygote process exited prematurely" "$LOG" 2>/dev/null; then
	grep -E "Zygote|propagation|pivot" "$LOG" | tail -2 | sed 's/^/    /'
	fail "chromium's zygote aborted in the VM (guest / not private?)"
else
	pass "chromium's zygote survives in the VM"
fi

# 2. Chromium maps a window.
if grep -q "session vm: surface .* created" "$LOG" 2>/dev/null; then
	pass "chromium maps a window in the VM"
else
	tail -4 "$LOG" | sed 's/^/    /'
	fail "chromium mapped no window in the VM"
fi

# 3. The page over NAT: chromium logs a net error string when DNS/route
#    is dead; its absence with a mapped window is the signal it reached.
# Match only the result (SBX_DNS=<digits>), never the command echo where
# the literal "SBX_DNS=$?" appears before the shell expands it.
_dns=$(grep -aoE "SBX_DNS=[0-9]+" "$LOG" | tail -1 | cut -d= -f2)
if [ "$_dns" = "0" ]; then
	pass "the guest resolves DNS over the session NAT"
else
	fail "the guest could not resolve DNS over NAT (got '$_dns')"
fi

tally_done
