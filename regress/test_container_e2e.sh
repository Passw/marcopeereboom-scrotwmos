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

# Container e2e: the REAL deployment path.  swm-wl runs under sudo
# (privsep monitor + unprivileged compositor), the session daemon
# runs inside a container (namespaces, pivot_root, read-only /home),
# and real applications — gvim, foot, firefox, chromium — are spawned
# through keybind → bus → scrotwmd fork, then verified by capturing
# the rendered output with grim.
#
# Requires: passwordless sudo, a rootfs (ROOTFS env, default
# $HOME/scrotwmos-root), grim, wtype, and the applications in
# the rootfs.  Skips cleanly when anything is missing — but when it
# runs, it exercises what `make check` cannot: the privsep launch,
# the container mount/env policy, and GPU-node renderer selection.
#
# Usage: sh test_container_e2e.sh <swm-wl> <scrotwmd> <wl_test_client>
#

set -u

SWM_WL="${1:?usage: $0 <swm-wl> <scrotwmd> <wl_test_client>}"
SCROTWMD="${2:?usage: $0 <swm-wl> <scrotwmd> <wl_test_client>}"
TEST_CLIENT="${3:?usage: $0 <swm-wl> <scrotwmd> <wl_test_client>}"
ROOTFS="${ROOTFS:-${HOME}/scrotwmos-root}"

PLAN=83
# foot's background for the tile moves: the other foot in this suite is
# pure black, and black is what ppm_region reads as an empty region, so
# the one whose position must be measured gets a color of its own.
CT_TILE_COLOR=001122
. "$(cd "$(dirname "$0")" && pwd)/tally.sh"
WM_PID=""

SHOTS="$(cd "$(dirname "$0")" && pwd)/screenshots"
WORKDIR=$(mktemp -d /tmp/swmct.XXXXXX)
LOG="$WORKDIR/wm.log"

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	kill_bounded "$WM_PID" 50 sudo -n
	# Keep the compositor log for postmortem next to the shots.
	cp "$LOG" "$SHOTS/ct_last.log" 2>/dev/null || true
	# On the skip path nothing ran as root; never prompt for a
	# password from a trap handler.
	rm -rf "$WORKDIR" 2>/dev/null || sudo -n rm -rf "$WORKDIR" || true
	# Remove the cgroup root the run created; a leftover root-owned
	# dir would turn later unprivileged rmdir probes into EACCES.
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# Every failure carries the compositor's tail: it is the only witness.
fail() {
	tally_fail "$@"
	printf "  --- compositor log (last 30 lines) ---\n"
	tail -30 "$LOG" 2>/dev/null || true
	printf "  --- end log ---\n"
}

# ── Prerequisites — skip cleanly, this is a privileged test ────────

sudo -n true 2>/dev/null || skip "no passwordless sudo"
cgroup_guard
[ -d "$ROOTFS/usr/bin" ] || skip "no rootfs at $ROOTFS"
GRIM="$(command -v grim 2>/dev/null || true)"
WTYPE="$(command -v wtype 2>/dev/null || true)"
PPM_REGION="$(dirname "$TEST_CLIENT")/ppm_region"
# Absolute: this path is exec'd INSIDE the container, where the
# suite's cwd means nothing.
TESTAPP_BIN="$(cd "$(dirname "$TEST_CLIENT")" && pwd)/wl_testapp"
NETPROBE_BIN="$(cd "$(dirname "$TEST_CLIENT")" && pwd)/netprobe"
X11_BIN="$(cd "$(dirname "$TEST_CLIENT")" && pwd)/x11_test_client"
[ -n "$GRIM" ] || skip "grim not installed"
[ -n "$WTYPE" ] || skip "wtype not installed"
[ -x "$PPM_REGION" ] || skip "ppm_region not built"
[ -x "$TESTAPP_BIN" ] || skip "wl_testapp not built"
[ -x "$NETPROBE_BIN" ] || skip "netprobe not built"
[ -x "$X11_BIN" ] || skip "x11_test_client not built"
[ -x "$ROOTFS/usr/bin/gvim" ] || skip "gvim not in rootfs"
[ -x "$ROOTFS/usr/bin/foot" ] || skip "foot not in rootfs"

SWM_WL="$(cd "$(dirname "$SWM_WL")" && pwd)/$(basename "$SWM_WL")"
SCROTWMD="$(cd "$(dirname "$SCROTWMD")" && pwd)/$(basename "$SCROTWMD")"
# The daemon must be reachable INSIDE each container; shape sessions
# bind only its directory, not all of /home.
SCROTWMD_DIR="$(dirname "$SCROTWMD")"

mkdir -p "$SHOTS"
rm -f "$SHOTS"/ct_*.png

# ── Session shape fixtures ──────────────────────────────────────────
#
# The shape sessions run as their own session_uid (500001+); the probe
# and data dirs must be traversable and (where the shape says so)
# writable by them.
mkdir -p "$WORKDIR/probe" "$WORKDIR/vaultdata" \
    "$WORKDIR/shared_ro" "$WORKDIR/shared_rw"
cp "$NETPROBE_BIN" "$WORKDIR/probe/netprobe"
cp "$(dirname "$NETPROBE_BIN")/secprobe" "$WORKDIR/probe/secprobe"
# wl_testapp is a host binary under $HOME (0700, the session uid
# cannot traverse it); stage it where /probe reaches it, like netprobe.
cp "$TESTAPP_BIN" "$WORKDIR/probe/wl_testapp"
cp "$X11_BIN" "$WORKDIR/probe/x11_test_client"
chmod 755 "$WORKDIR/probe/x11_test_client"
chmod 755 "$WORKDIR/probe/secprobe" "$WORKDIR/probe/wl_testapp"
chmod 755 "$WORKDIR" "$WORKDIR/probe" "$WORKDIR/probe/netprobe" \
    "$WORKDIR/shared_ro"
chmod 777 "$WORKDIR/vaultdata" "$WORKDIR/shared_rw"
echo seed > "$WORKDIR/shared_ro/seed"
chmod 644 "$WORKDIR/shared_ro/seed"

# The one shared dir the /share mechanism binds.  Provisioned the way
# the monitor demands it: owned by root, group == share_gid (500500,
# numeric -- no named group needed), setgid so members' new files
# inherit the group.  The sessions run as their own uid and share
# through this group.
SHARE_DIR="$WORKDIR/share"
mkdir -p "$SHARE_DIR"
sudo chown 0:500500 "$SHARE_DIR"
sudo chmod 2775 "$SHARE_DIR"

# Each container runs as its own session_uid, so it needs a home it
# owns -- not $HOME, which is the host's and is 0700 anyway.
# Provision one per session, owned by the uid, the way a VM's volume
# is provisioned owned.
mkdir -p "$WORKDIR/home"
_i=1
for _s in test vault lo sha shb agentc; do
	mkdir -p "$WORKDIR/home/$_s"
	sudo chown "$((500000 + _i)):$((500000 + _i))" "$WORKDIR/home/$_s"
	_i=$((_i + 1))
done

# Network target for the host-net truth tests: LAN service, no
# internet dependency.  Gate on the host itself reaching it — when
# the host cannot, in-session success is unprovable and those two
# asserts skip honestly.  FAIL-expected probes keep a documentation
# address (TEST-NET-1) when resolution fails.
# Foreign-root smoke: gated on prebuilt ubuntu and fedora flavor
# rootfs trees.  BYOL is the host itself; these prove an app from
# another distro's tree runs under the same session machinery.
UBU_ROOT="${ROOTFS_UBUNTU:-${HOME}/scrotwmos-root-ubuntu}"
UBU_GATE=0
if [ -d "$UBU_ROOT/usr/bin" ] && [ -x "$UBU_ROOT/usr/bin/foot" ]; then
	UBU_GATE=1
fi
FED_ROOT="${ROOTFS_FEDORA:-${HOME}/scrotwmos-root-fedora}"
FED_GATE=0
if [ -d "$FED_ROOT/usr/bin" ] && [ -x "$FED_ROOT/usr/bin/foot" ]; then
	FED_GATE=1
fi

# The roots' store: a container's rootfs is /srv/<label>, root's, and the
# launcher makes nothing in it.  swm-wl runs with ROOTFS bound at /srv/e2e in
# a mount namespace of its own (see its start below); the tree's mount points
# are made here once, root's, and said.  /srv itself is made on the host once
# if absent, empty, and never removed.
E2E_ROOT=/srv/e2e
SCROTWMD_IN=/opt/scrotwmd/$(basename "$SCROTWMD")
sudo -n mkdir -p -m 0755 /srv
root_mkdirs() {
	_tree=$1
	shift
	for _d in "$@"; do
		[ -d "$_tree/$_d" ] && continue
		echo "setup: making $_tree/$_d (a mount point the launcher" \
		    "no longer makes)"
		sudo -n sh -c 'umask 022 && mkdir -p -m 0755 "$1"' _ "$_tree/$_d"
	done
}
root_mkdirs "$ROOTFS" .old_root share opt/scrotwmd home/test home/vault \
    home/lo home/sha home/shb home/agentc ro probe data shro shrw
[ "$UBU_GATE" -eq 1 ] && root_mkdirs "$UBU_ROOT" .old_root
[ "$FED_GATE" -eq 1 ] && root_mkdirs "$FED_ROOT" .old_root

NETPROBE_TARGET="${NETPROBE_TARGET:-example.com:443}"
NT_HOST="${NETPROBE_TARGET%:*}"
NT_PORT="${NETPROBE_TARGET#*:}"
NT_IP=$(getent ahostsv4 "$NT_HOST" 2>/dev/null | awk '{print $1; exit}')
NET_GATE=1
[ -n "$NT_IP" ] || { NET_GATE=0; NT_IP="192.0.2.1"; }
if [ "$NET_GATE" = 1 ]; then
	"$NETPROBE_BIN" gate tcp "$NT_IP" "$NT_PORT" 2>/dev/null \
	    | grep -q 'TCP-OK' || NET_GATE=0
fi

# ── Config mirroring the real deployment ────────────────────────────
#
# Read-only /home is the deployment's isolation policy; browsers get
# ephemeral profiles in the container tmpfs (a read-only \$HOME means
# host profile locks and unwritable config dirs otherwise).  chromium
# runs WITH its own sandbox — the app seccomp filter allows the
# namespace syscalls it needs (unshare(CLONE_NEWUSER)/setns/chroot; see
# lib/libsession/seccomp_app.c), so --no-sandbox is neither
# used nor wanted (the app's own sandbox is defense-in-depth inside the
# container boundary and must actually come up).  This test selects the
# wayland ozone backend explicitly; a bare chromium would fall back to
# the session's Xwayland instead.

cat > "$WORKDIR/swm.conf" <<EOF
bar_font		= Terminus (TTF):pixelsize=22:antialias=false
wayland_output_width	= 2560
wayland_output_height	= 1600
# The one shared dir and its group.  The monitor opens share_dir,
# checks it is root-owned, setgid, group == share_gid, then binds it
# at /share for each session_share session (see the provisioning above).
share_dir		= $WORKDIR/share
share_gid		= 500500
session_isolation[test]	= container
session_uid[test]	= 500001
session_rootfs[test]	= $E2E_ROOT
session_daemon[test]	= $SCROTWMD_IN
session_net[test]	= full
# The session daemon lives under the user's home (0700); reach it through
# a mount at /opt/scrotwmd, the tree's own mount point (made above),
# not through the user's home, which the session uid cannot traverse.
session_mount[test]	= $SCROTWMD_DIR /opt/scrotwmd ro
# A home the session owns (see the provisioning above), not the host's.
session_mount[test]	= $WORKDIR/home/test /home/test rw
# A read-only mount for the mount-policy probe below.
session_mount[test]	= $WORKDIR/shared_ro /ro ro
# The host test binaries (wl_testapp, netprobe) staged where the uid
# can reach them, not by their home's path.
session_mount[test]	= $WORKDIR/probe /probe ro
session_env[test]	= HOME=/home/test
session_env[test]	= USER=test
session_env[test]	= SHELL=/bin/loksh
session_env[test]	= TERM=xterm-256color
session_env[test]	= LANG=en_US.UTF-8
session_env[test]	= XKB_DEFAULT_LAYOUT=us
session_env[test]	= MOZ_ENABLE_WAYLAND=1
# ws 1-5 carry no workspace_session of their own; the default routes
# their spawns into this container, the way an operator who runs one
# session names it once instead of per workspace.  Without it, an
# unnamed workspace would spawn nothing (fail closed).
session_default		= test
program[term]		= foot -o colors-dark.background=000000 loksh -c 'uname -a; id; echo scrotwmos-render-check; exec loksh'
program[gvspawn]	= gvim -f --clean
bind[gvspawn]		= MOD+Shift+g
program[ffspawn]	= sh -c 'p=\$(mktemp -d); exec firefox --no-remote --profile "\$p" about:blank'
bind[ffspawn]		= MOD+Shift+b
program[crspawn]	= env XDG_CONFIG_HOME=/tmp/cfg XDG_CACHE_HOME=/tmp/cache chromium --ozone-platform=wayland --disable-gpu
bind[crspawn]		= MOD+Shift+c
program[rotest]		= sh -c 'touch /ro/.swmct-ro-canary 2>/dev/null && echo MOUNT-POLICY-RW || echo MOUNT-POLICY-RO; touch /tmp/.swmct-tmp-canary && echo TMP-RW; touch /var/tmp/c && echo VARTMP-RW; [ "\$PWD" = "\$HOME" ] && echo SPAWN-IN-HOME || echo SPAWN-IN-\$PWD'
bind[rotest]		= MOD+Shift+m
program[tapp]		= /probe/wl_testapp -t tapp -c 336699 -e 'transient 300x200 stripes'
bind[tapp]		= MOD+Shift+a
program[gcalc]		= galculator
bind[gcalc]		= MOD+Shift+k
program[mpad]		= mousepad
bind[mpad]		= MOD+Shift+n
# The clipboard across X11 (xwayland-satellite) and wayland, test 5e.
program[xa]		= /probe/x11_test_client -t xa -d 60000 -e 'focus;copy xs-clip'
bind[xa]		= MOD+Shift+F1
program[wa]		= /probe/wl_testapp -t wa -e 'focus;sync;paste;ppaste'
bind[wa]		= MOD+Shift+F2
program[wb]		= /probe/wl_testapp -t wb -e 'focus;copy ws-clip'
bind[wb]		= MOD+Shift+F3
program[xb]		= /probe/x11_test_client -t xb -d 60000 -e 'focus;paste;ppaste'
bind[xb]		= MOD+Shift+F4
program[xr]		= /probe/x11_test_client -t xr -d 60000 -e 'focus;copy xr-clip;pcopy xr-prim'
bind[xr]		= MOD+Shift+F5
program[xq]		= /probe/x11_test_client -t xq -d 60000 -e 'focus;paste;ppaste'
bind[xq]		= MOD+Shift+F6
# MOD+v in a session window: the middle click over the bus.
program[wm]		= /probe/wl_testapp -t wm -e 'focus'
bind[wm]		= MOD+Shift+F7
bind[ws_3]		= MOD+3
bind[ws_4]		= MOD+4
program[ftile]		= foot -o colors-dark.background=$CT_TILE_COLOR loksh
bind[ftile]		= MOD+Shift+t
bind[swap_main]		= MOD+Return
bind[mvws_4]		= MOD+Shift+4
bind[mvws_6]		= MOD+Shift+6
bind[ws_5]		= MOD+5
#
# Two workspaces past every session's, one per foreign-root flavor, so
# each flavor smoke gets a screen nothing else has drawn on and needs
# nothing from the other.  Workspaces 6 to 10 belong to other sessions
# and 1 to 5 have all been used by the time these run: ws 11 is
# ubuntu's, ws 12 is fedora's.
#
workspace_limit		= 12
bind[ws_11]		= MOD+Shift+u
bind[ws_12]		= MOD+Shift+i
session_isolation[vault]	= container
session_uid[vault]	= 500002
session_rootfs[vault]	= $E2E_ROOT
session_daemon[vault]	= $SCROTWMD_IN
session_net[vault]	= none
session_mount[vault]	= $SCROTWMD_DIR /opt/scrotwmd ro
session_mount[vault]	= $WORKDIR/probe /probe ro
session_mount[vault]	= $WORKDIR/vaultdata /data rw
session_mount[vault]	= $WORKDIR/home/vault /home/vault rw
session_env[vault]	= HOME=/home/vault
session_isolation[lo]	= container
session_uid[lo]		= 500003
session_rootfs[lo]	= $E2E_ROOT
session_daemon[lo]	= $SCROTWMD_IN
session_net[lo]		= none
session_mount[lo]	= $SCROTWMD_DIR /opt/scrotwmd ro
session_mount[lo]	= $WORKDIR/probe /probe ro
session_mount[lo]	= $WORKDIR/home/lo /home/lo rw
session_env[lo]		= HOME=/home/lo
session_isolation[sha]	= container
session_uid[sha]	= 500004
session_rootfs[sha]	= $E2E_ROOT
session_daemon[sha]	= $SCROTWMD_IN
session_net[sha]	= none
session_mount[sha]	= $SCROTWMD_DIR /opt/scrotwmd ro
session_mount[sha]	= $WORKDIR/shared_ro /shro ro
session_mount[sha]	= $WORKDIR/shared_rw /shrw rw
session_mount[sha]	= $WORKDIR/home/sha /home/sha rw
session_env[sha]	= HOME=/home/sha
session_share[sha]	= 1
session_isolation[shb]	= container
session_uid[shb]	= 500005
session_rootfs[shb]	= $E2E_ROOT
session_daemon[shb]	= $SCROTWMD_IN
session_net[shb]	= none
session_mount[shb]	= $SCROTWMD_DIR /opt/scrotwmd ro
session_mount[shb]	= $WORKDIR/shared_ro /shro ro
session_mount[shb]	= $WORKDIR/shared_rw /shrw rw
session_mount[shb]	= $WORKDIR/home/shb /home/shb rw
session_env[shb]	= HOME=/home/shb
session_share[shb]	= 1
session_isolation[agentc]	= container
session_uid[agentc]	= 500006
session_rootfs[agentc]	= $E2E_ROOT
session_daemon[agentc]	= $SCROTWMD_IN
session_net[agentc]	= none
session_mount[agentc]	= $SCROTWMD_DIR /opt/scrotwmd ro
session_mount[agentc]	= $WORKDIR/home/agentc /home/agentc rw
session_env[agentc]	= HOME=/home/agentc
session_pids_max[agentc]	= 64
session_mem_max[agentc]	= 256M
workspace_session[6]	= vault
workspace_session[7]	= lo
workspace_session[8]	= sha
workspace_session[9]	= shb
workspace_session[10]	= agentc
bind[ws_6]		= MOD+6
bind[ws_7]		= MOD+7
bind[ws_8]		= MOD+8
bind[ws_9]		= MOD+9
bind[ws_10]		= MOD+0
program[vdns]		= /probe/netprobe vault dns $NT_HOST
bind[vdns]		= MOD+F1
program[vtcp]		= /probe/netprobe vaulttcp tcp $NT_IP $NT_PORT
bind[vtcp]		= MOD+F2
program[vwrite]		= sh -c 'echo s3cret > /data/canary && echo VAULT-WRITE-OK || echo VAULT-WRITE-FAIL'
bind[vwrite]		= MOD+F3
program[vread]		= sh -c 'cat /data/canary >/dev/null 2>&1 && echo VAULT-READ-OK || echo VAULT-READ-FAIL'
bind[vread]		= MOD+F4
program[vsec]		= /probe/secprobe
bind[vsec]		= MOD+Shift+p
program[lself]		= /probe/netprobe lo self
bind[lself]		= MOD+F5
program[ltcp]		= /probe/netprobe lotcp tcp $NT_IP $NT_PORT
bind[ltcp]		= MOD+F6
program[sharw]		= sh -c 'echo ping > /shrw/from_a && echo SHA-RW-OK || echo SHA-RW-FAIL'
bind[sharw]		= MOD+F7
program[sharo]		= sh -c 'cat /shro/seed >/dev/null && echo SHA-RO-READ-OK; touch /shro/x 2>/dev/null && echo SHA-RO-WRITE-ALLOWED || echo SHA-RO-WRITE-DENIED'
bind[sharo]		= MOD+F8
program[shbr]		= sh -c 'cat /shrw/from_a >/dev/null 2>&1 && echo SHB-SEES-A || echo SHB-BLIND'
bind[shbr]		= MOD+F9
# The /share mechanism (setgid group), distinct from the /shrw bind above.
program[shawr]		= sh -c 'echo hi > /share/from_sha && echo SHARE-A-WROTE || echo SHARE-A-FAIL'
bind[shawr]		= MOD+Shift+d
program[shbrd]		= sh -c 'cat /share/from_sha >/dev/null 2>&1 && echo SHARE-B-READ || echo SHARE-B-NOREAD'
bind[shbrd]		= MOD+Shift+e
program[shoff]		= sh -c '[ -w /share ] && echo SHARE-OFF-BAD || echo SHARE-OFF-OK'
bind[shoff]		= MOD+Shift+f
program[shflags]	= sh -c 'l=\$(grep " /share " /proc/self/mountinfo); echo "\$l" | grep -q nosuid && echo "\$l" | grep -q nodev && echo SHARE-FLAGS-OK || echo SHARE-FLAGS-BAD'
bind[shflags]		= MOD+Shift+h
program[ndns]		= /probe/netprobe hostnet dns $NT_HOST
bind[ndns]		= MOD+F10
program[ntcp]		= /probe/netprobe hosttcp tcp $NT_IP $NT_PORT
bind[ntcp]		= MOD+F11
program[emnt]		= /probe/netprobe eph mounts
bind[emnt]		= MOD+F12
program[hres]		= sh -c 'grep -q " /etc/resolv.conf ro," /proc/self/mountinfo && grep -qx "nameserver 100.94.132.133" /etc/resolv.conf && echo GWRES-OK || echo GWRES-BAD'
bind[hres]		= MOD+Shift+r
EOF

unset LD_PRELOAD

echo "=== Container E2E Tests ==="
echo ""
echo "compositor: $SWM_WL"
echo "scrotwmd:   $SCROTWMD"
echo "rootfs:     $ROOTFS"
echo "shots:      $SHOTS"
echo ""

# The store in swm-wl's own mount namespace: a tmpfs at /srv, ROOTFS
# bound at $E2E_ROOT; the host's /srv is not touched.
sudo unshare -m --propagation private sh -c '
    mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs /srv &&
    mkdir /srv/e2e && mount --rbind "$1" /srv/e2e || exit 2
    exec env WLR_BACKENDS=headless WLR_RENDERER=pixman \
	XDG_RUNTIME_DIR="$2" "$3" -f "$4"' _ "$ROOTFS" "$WORKDIR" \
    "$SWM_WL" "$WORKDIR/swm.conf" > "$LOG" 2>&1 &

_i=0
while [ $_i -lt 150 ]; do
	WM_PID=$(pgrep -f "swm-wl -f $WORKDIR/swm.conf" | head -1)
	[ -n "$WM_PID" ] && \
	    [ "$(grep -c ': launched' "$LOG" 2>/dev/null)" -ge 6 ] && break
	sleep 0.1
	_i=$((_i + 1))
done

if [ -z "$WM_PID" ] || \
    [ "$(grep -c ': launched' "$LOG" 2>/dev/null)" -lt 6 ]; then
	echo "FATAL: sessions did not come up" >&2
	tail -20 "$LOG" 2>/dev/null | sed 's/^/    /'
	exit 1
fi

WL_SOCKET=$(sed -n 's/.*Running on Wayland display \(.*\)$/\1/p' "$LOG" | head -1)

# key <keysym> [modifier...]: a chord, through the virtual keyboard.
key() {
	chord_args "$@"
	# shellcheck disable=SC2086 — deliberate word splitting.
	# A dropped key is a setup failure, not an assert: fail() counts
	# against a plan that has no slot for it, and an unbudgeted
	# count cancels against a deficit elsewhere and destroys the
	# reconciliation in both directions.  Say it and let the assert
	# that depended on the key fail on its own.
	sudo env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$WL_SOCKET" \
	    "$WTYPE" $_press -P "$_k" -p "$_k" $_release ||
	    echo "    wtype dropped key $_k" >&2
}

capture_ppm() {
	sudo env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$WL_SOCKET" \
	    "$GRIM" -t ppm "$WORKDIR/shot.ppm" 2>>"$LOG" || true
	sudo chmod 644 "$WORKDIR/shot.ppm" 2>/dev/null || true
}

capture_png() {
	sudo env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$WL_SOCKET" \
	    "$GRIM" -t png "$SHOTS/$1.png" 2>>"$LOG" || true
	sudo chown "$(id -un)" "$SHOTS/$1.png" 2>/dev/null || true
}

# Poll the log for a marker; spawns land asynchronously.
wait_marker() {
	_re="$1"
	_name="$2"
	_lim="${3:-100}"
	_j=0
	while [ $_j -lt "$_lim" ]; do
		if grep -q "$_re" "$LOG" 2>/dev/null; then
			pass "$_name"
			return 0
		fi
		sleep 0.1
		_j=$((_j + 1))
	done
	fail "$_name (no '$_re' in log)"
	return 1
}

#
# How many surfaces have ever mapped.  Pooled over the whole log and
# never decreasing: every session writes here, both surface kinds
# count, and a closed window's line stays.  So it is only usable as a
# baseline to compare against — "one more than before this key" — and
# never as "the Nth application has appeared", which it was.  Even
# then a dialog of the application before can satisfy it, which is
# why the two that could not be told apart on the glass each got a
# workspace of their own below.
#
nmapped() {
	_c=$(grep -cE 'surface [0-9]+ mapped [0-9]+x' "$LOG" 2>/dev/null || true)
	[ -n "$_c" ] || _c=0
	echo "$_c"
}

# How many times a pattern has appeared so far.
nmark() {
	_c=$(grep -cE "$1" "$LOG" 2>/dev/null || true)
	[ -n "$_c" ] || _c=0
	echo "$_c"
}

# wait_mark_after <re> <what> <timeout-tenths> <baseline>: like
# wait_marker, but satisfied only by a line written after the
# baseline was taken.  A workspace reused by a second application
# already has the first one's line in the log.
wait_mark_after() {
	_i=0
	while [ $_i -lt "$3" ]; do
		if [ "$(nmark "$1")" -gt "$4" ]; then
			pass "$2"
			return 0
		fi
		sleep 0.1
		_i=$((_i + 1))
	done
	fail "$2 (no new '$1' in log)"
	return 1
}

# wait_new_surface <baseline> <timeout-tenths>
wait_new_surface() {
	_i=0
	while [ $_i -lt "$2" ]; do
		[ "$(nmapped)" -gt "$1" ] && return 0
		sleep 0.1
		_i=$((_i + 1))
	done
	return 1
}

# ── Test 1: privsep + container session launches ────────────────────

echo "--- test 1: container session launches (privsep) ---"

if grep -q 'session test: launched' "$LOG"; then
	pass "container session launched"
else
	fail "container session did not launch"
	tally_done
fi

if grep -q 'driver=privsep' "$LOG"; then
	pass "privsep driver used"
else
	fail "expected privsep driver"
fi

# ── Test 2: gvim in the container renders ───────────────────────────

echo ""
echo "--- test 2: gvim renders in container ---"

_base=$(nmapped)
key g alt shift
if wait_new_surface "$_base" 300; then
	pass "gvim mapped"
	# Fullscreen tile below the bar; gvim's edit area is white.
	shot ct_01_gvim 200 200 2300 1400
else
	fail "gvim did not map"
fi

# ── Test 3: foot spawns and renders, then closes ────────────────────

echo ""
echo "--- test 3: foot renders in container ---"

_base=$(nmapped)
key Return alt shift
if wait_new_surface "$_base" 300; then
	pass "foot mapped"
	# gvim master left, foot right half.  Prompt in foot's top
	# rows, 1-30% band (text on black; region was gvim-white
	# before foot mapped, black before foot drew).
	shot ct_02_foot 1290 35 1950 85 1 30
else
	fail "foot did not map"
fi

key x alt
sleep 2

# ── Test 4: firefox with an ephemeral profile ───────────────────────

echo ""
echo "--- test 4: firefox renders in container ---"

if ! { [ -x "$ROOTFS/usr/bin/firefox" ] || [ -L "$ROOTFS/usr/bin/firefox" ]; }; then
	skip_note "firefox not in rootfs" 3
else
	# A workspace of its own, so what is measured is one
	# application's whole tile and not a corner of somebody else's.
	# Workspaces 6 to 10 belong to other sessions, so 5 is the one
	# free workspace and both of these take it in turn — which is
	# why the wait is for a line written after the key, not for one
	# anywhere in the log.
	key 5 alt
	wait_marker "workspace 5 shown" \
	    "the compositor shows ws 5 for firefox" 100 || true
	_base=$(nmark "session test: surface .* on ws 5\$")
	key b alt shift
	# Firefox cold start in a container takes tens of seconds.
	if wait_mark_after "session test: surface .* on ws 5\$" \
	    "firefox reaches the host on ws 5" 600 "$_base"; then
		shot ct_03_firefox 200 200 2300 1400
	else
		fail "firefox renders (it never reached the host)"
	fi
	key x alt
	sleep 2
fi

# ── Test 5: chromium with wayland ozone + writable profile ─────────

echo ""
echo "--- test 5: chromium renders in container ---"

if [ ! -x "$ROOTFS/usr/bin/chromium" ]; then
	skip_note "chromium not in rootfs" 3
else
	key 5 alt
	wait_marker "workspace 5 shown" \
	    "the compositor shows ws 5 for chromium" 100 || true
	_base=$(nmark "session test: surface .* on ws 5\$")
	key c alt shift
	if wait_mark_after "session test: surface .* on ws 5\$" \
	    "chromium reaches the host on ws 5" 600 "$_base"; then
		shot ct_04_chromium 200 200 2300 1400
	else
		fail "chromium renders (it never reached the host)"
	fi
	key x alt
	sleep 2
fi

# ── Test 5c: two more toolkit applications, each on its own workspace ─
#
# gvim, firefox and chromium share the first workspace and are
# measured where the tiling puts them.  These two get a workspace each
# so the layout above is left alone, and so each is judged on a tile
# that is the whole of one: a window that maps and paints nothing
# passes every mapped assert and fails the region.

echo ""
echo "--- test 5c: galculator and mousepad render in container ---"

for _spec in galculator:3:k mousepad:4:n; do
	_bin=$(echo "$_spec" | cut -d: -f1)
	_ws=$(echo "$_spec" | cut -d: -f2)
	_key=$(echo "$_spec" | cut -d: -f3)
	if [ ! -x "$ROOTFS/usr/bin/$_bin" ]; then
		skip_note "$_bin not in rootfs" 3
		continue
	fi
	# wait_marker records its own result, so the switch is an assert
	# like the rest: a spawn goes wherever the focused workspace is,
	# and a switch that did not happen sends it somewhere else.
	key "$_ws" alt
	wait_marker "workspace $_ws shown" \
	    "the compositor shows ws $_ws for $_bin" 100 || true
	key "$_key" alt shift
	if wait_marker "session test: surface .* on ws $_ws\$" \
	    "$_bin reaches the host on ws $_ws" 600; then
		shot "ct_05_$_bin" 200 200 2300 1400
	else
		fail "$_bin renders (it never reached the host)"
	fi
done

# ── Test 5d: the host moves the container's tiles ───────────────────
#
# A container's window is the host's to lay out, and where it may go
# is the host's rule, not the container's.  Two windows that can be
# told apart on sight share a workspace — gvim's white against a
# foot given a color of its own — so the master swap and the move
# are read off the pixels rather than inferred from the screen having
# changed somehow.  Workspaces 2 and 3 are both the default session's,
# so a window moves freely between them; workspace 6 belongs to
# another session, and the same key must be refused there.

echo ""
echo "--- test 5d: tiles move between workspaces, and only where allowed ---"

# <name> <color> <x1> <x2> <minpct>: is that color that much of the
# half?  Answers ppm_region's own exit status, which is 0 inside the
# band and 1 outside, so absence is the 1 and an error is neither.
ct_half() {
	capture_ppm
	"$PPM_REGION" -c "$2" "$WORKDIR/shot.ppm" "$3" 60 "$4" 1500 \
	    "$5" "${6:-100}" > "$WORKDIR/shot.txt" 2>&1
}

# The destination needs a window already on it for the arrival to be
# tiled against, which is the one test 5c left on workspace 3.
if [ ! -x "$ROOTFS/usr/bin/galculator" ]; then
	skip_note "galculator not in rootfs; nothing for the moved tile to join" 8
else

# The window that moves is the focused one, and focus follows whatever
# mapped last — so the window to move is alone on its workspace, where
# focus cannot be anywhere else.  Spawning a pair and moving one of
# them races the toolkits: gvim can finish mapping after foot and take
# the focus with it, and the move then takes the wrong window.
key 2 alt
wait_marker "workspace 2 shown" "the compositor shows ws 2 for the tile moves" 100 || true
key t alt shift
_up=0
_i=0
while [ $_i -lt 60 ]; do
	if ct_half all "$CT_TILE_COLOR" 60 2500 40; then
		_up=1
		break
	fi
	sleep 1
	_i=$((_i + 1))
done
capture_png ct_06_alone
if [ "$_up" -eq 1 ]; then
	pass "a window of its own on the workspace it will be moved from"
else
	sed 's/^/    /' "$WORKDIR/shot.txt" 2>/dev/null
	fail "the window to move never appeared"
fi

# Workspace 3 is the same session's, so this one is allowed, and the
# window it joins there gives it something to be tiled against.
key 3 alt shift
wait_marker "window moved from workspace 2 to workspace 3" \
    "a window moves between two workspaces of one session" 200 || true

# It left: nothing of its color remains where it was.  The threshold
# separates a tile from a few stray pixels, not from nothing at all.
_left=0
_i=0
while [ $_i -lt 30 ]; do
	ct_half gone "$CT_TILE_COLOR" 60 2500 10
	if [ $? -eq 1 ]; then
		_left=1
		break
	fi
	sleep 1
	_i=$((_i + 1))
done
capture_png ct_07_after_move
if [ "$_left" -eq 1 ]; then
	pass "the window left the workspace it was moved from"
else
	sed 's/^/    /' "$WORKDIR/shot.txt" 2>/dev/null
	fail "the window is still on the workspace it left"
fi

# It arrived, tiled beside the window already there: its color is a
# share of the workspace it was sent to, and not the whole of it —
# about half, which is what a tile beside one other window is.
key 3 alt
wait_marker "workspace 3 shown" "the compositor shows the workspace it was sent to" 100 || true
_arrived=0
_i=0
while [ $_i -lt 30 ]; do
	if ct_half there "$CT_TILE_COLOR" 60 2500 20 80; then
		_arrived=1
		break
	fi
	sleep 1
	_i=$((_i + 1))
done
capture_png ct_08_arrived
if [ "$_arrived" -eq 1 ]; then
	pass "the window arrived, tiled beside the one already there"
else
	sed 's/^/    /' "$WORKDIR/shot.txt" 2>/dev/null
	fail "the window did not arrive where it was sent"
fi

# Which half it landed in is the tiling's business; that the swap puts
# it in the other one is the key's promise.  So read the half it is in
# first, then require the other after.
_wasleft=0
ct_half where "$CT_TILE_COLOR" 60 1200 40 && _wasleft=1
key Return alt
_swapped=0
_i=0
while [ $_i -lt 30 ]; do
	if [ "$_wasleft" -eq 1 ]; then
		ct_half after "$CT_TILE_COLOR" 1400 2500 40 && _swapped=1
	else
		ct_half after "$CT_TILE_COLOR" 60 1200 40 && _swapped=1
	fi
	[ "$_swapped" -eq 1 ] && break
	sleep 1
	_i=$((_i + 1))
done
capture_png ct_09_swapped
if [ "$_swapped" -eq 1 ]; then
	pass "swapping the master moves the tile to the other half"
else
	echo "    it was on the $([ "$_wasleft" -eq 1 ] && echo left || echo right)"
	sed 's/^/    /' "$WORKDIR/shot.txt" 2>/dev/null
	fail "the master swap did not move the tile"
fi

# And the move it may not make: workspace 6 is another session's.
key 6 alt shift
sleep 2
if grep -q 'mvws: cannot move across sessions' "$LOG" &&
    ! grep -q 'window moved from workspace 3 to workspace 6' "$LOG"; then
	pass "a window may not be moved to another session's workspace"
else
	grep -i 'mvws\|moved from' "$LOG" | tail -3 | sed 's/^/    /'
	fail "a window escaped to another session's workspace"
fi

fi

# ── Test 5b: wl_testapp inside the container ────────────────────────
#
# The scriptable instrument, host-built, executed from the read-only
# /home mount inside the container.  Its corner markers must survive
# the whole session pixel path (render → scrotwmd frame readback →
# bus SHM → host scene), its keystroke echo proves host wtype →
# compositor → bus KEY → session forwarding end to end, and the -e
# startup command maps a transient through the bus with no command
# channel into the container.  Runs on an empty workspace so the
# geometry is the full region.

echo ""
echo "--- test 5b: wl_testapp in container session ---"

key 5 alt
sleep 1
key a alt shift
_i=0
while [ $_i -lt 300 ]; do
	grep -q 'TRANSIENT_MAPPED 300x200' "$LOG" 2>/dev/null && break
	sleep 0.1
	_i=$((_i + 1))
done
if grep -q 'TRANSIENT_MAPPED 300x200' "$LOG"; then
	pass "testapp + startup transient mapped in container"
else
	fail "testapp/transient did not map"
	cp "$LOG" "$SHOTS/ct_testapp_fail.log" 2>/dev/null || true
fi

# Keystroke echo through the bus: plain key, no bind collision.
key z
sleep 1
if grep -q 'KEY press z' "$LOG"; then
	pass "keystroke forwarded through bus to container app"
else
	fail "keystroke did not reach container app"
fi

# Corner markers through the frame path.  Full-region tile below the
# bar: window near (1, 30) size ~2558x1569; probe boxes are generous
# to absorb font-derived bar height.  The dialog (300x200, centered)
# puts its own red TL marker near the region center.
sleep 1
capture_ppm
capture_png ct_05_testapp
_m=ok
"$PPM_REGION" -c ff0000 "$WORKDIR/shot.ppm" 2 28 30 62 25 \
    > "$WORKDIR/m1.txt" 2>&1 || _m=bad
"$PPM_REGION" -c ffffff "$WORKDIR/shot.ppm" 2528 1556 2558 1598 25 \
    > "$WORKDIR/m2.txt" 2>&1 || _m=bad
if [ "$_m" = ok ]; then
	pass "corner markers survive the session frame path"
else
	cat "$WORKDIR"/m?.txt 2>/dev/null | sed 's/^/    /'
	fail "markers wrong through frame path"
fi

_d=ok
"$PPM_REGION" -c ff0000 "$WORKDIR/shot.ppm" 1000 600 1600 1000 0.1 5 \
    > "$WORKDIR/m3.txt" 2>&1 || _d=bad
if [ "$_d" = ok ]; then
	pass "container transient rendered centered"
else
	cat "$WORKDIR/m3.txt" 2>/dev/null | sed 's/^/    /'
	fail "container transient marker not found"
fi

# ── Test 5e: the clipboard across X11 and wayland, in a session ─────────
#
# The session's own compositor holds its clipboard, and its X11 apps
# reach it through xwayland-satellite.  An X11 copy pastes in a wayland
# window and the reverse; with the selections one (the default) the
# primary follows.  An X11 client that copies and at once selects set
# both itself: landed within the settle, the sync follows neither
# (CLIP_HOLD_MS); landed apart, the satellite bridges the second late
# and the first's copy has taken its place.  Held here: the clipboard
# pastes the client's, the primary answers, the session's clipboard
# works after it, and nothing ran out of descriptors.

echo ""
echo "--- test 5e: the clipboard across X11 and wayland ---"

# clip_says <title> <pattern> <what>: the app of that title said it.
clip_says() {
	_cs=0
	while [ $_cs -lt 100 ]; do
		grep -aq "'-t' '$1' .*\] $2" "$LOG" 2>/dev/null && break
		sleep 0.1
		_cs=$((_cs + 1))
	done
	if grep -aq "'-t' '$1' .*\] $2" "$LOG"; then
		pass "$3"
	else
		grep -a "'-t' '$1'" "$LOG" | tail -5 | sed 's/^/    /'
		fail "$3"
	fi
}
clip_said() {
	_cs=0
	while [ $_cs -lt 100 ]; do
		grep -aq "'-t' '$1' .*\] $2" "$LOG" 2>/dev/null && return 0
		sleep 0.1
		_cs=$((_cs + 1))
	done
	return 1
}

key 5 alt
sleep 1
key F1 alt shift
clip_said xa 'OK copy$' || true
key F2 alt shift
clip_says wa 'PASTE xs-clip$' "an X11 copy pastes in a wayland window"
clip_says wa 'PPASTE xs-clip$' "and as its primary (one)"
key F3 alt shift
clip_said wb 'OK copy$' || true
key F4 alt shift
clip_says xb 'PASTE ws-clip$' "a wayland copy pastes in an X11 window"
clip_says xb 'PPASTE ws-clip$' "and as its primary (one)"
key F5 alt shift
clip_said xr 'OK pcopy$' || true
key F6 alt shift
clip_says xq 'PASTE xr-clip$' "an X11 copy and select at once: the clipboard pastes, the client's"
clip_says xq 'PPASTE ' "and its primary answers"
key F3 alt shift
_cs=0
while [ $_cs -lt 100 ] && [ "$(grep -ac "'-t' 'wb' .*\] OK copy$" \
    "$LOG")" -lt 2 ]; do
	sleep 0.1
	_cs=$((_cs + 1))
done
key F4 alt shift
_cs=0
while [ $_cs -lt 100 ] && [ "$(grep -ac "'-t' 'xb' .*\] PASTE ws-clip$" \
    "$LOG")" -lt 2 ]; do
	sleep 0.1
	_cs=$((_cs + 1))
done
if [ "$(grep -ac "'-t' 'xb' .*\] PASTE ws-clip$" "$LOG")" -ge 2 ]; then
	pass "and after it a wayland copy still pastes in an X11 window"
else
	grep -a "'-t' 'x[bq]'" "$LOG" | tail -6 | sed 's/^/    /'
	fail "and after it a wayland copy still pastes in an X11 window"
fi
if ! grep -aqE 'Too many open files|EMFILE' "$LOG"; then
	pass "and nothing ran out of descriptors"
else
	grep -aE 'Too many open files|EMFILE' "$LOG" | head -3 | sed 's/^/    /'
	fail "and nothing ran out of descriptors"
fi
# MOD+v is the compositor's button2: a middle click into the focused
# window, which pastes the primary.  A session's window is the guest's;
# the click crosses the bus, the modifier lifted around it, and the
# window sees a plain middle click.
key F7 alt shift
clip_said wm 'OK focus$' || true
key v alt
clip_says wm 'BUTTON 274 press$' "MOD+v: a plain middle click reaches the session's focused window"


# ── Test 6: mount policy — ro means ro ──────────────────────────────
#
# The config mounts a dir read-only at /ro.  A session-spawned write
# there must FAIL, and /tmp (container tmpfs) must be writable.  The
# SWM_MOUNT_*/SESSION_MOUNT_* constants have swapped values; copying
# the flag untranslated silently inverted every mount's policy.

echo ""
echo "--- test 6: mount policy (ro is ro, tmp is rw) ---"

key m alt shift
_i=0
while [ $_i -lt 50 ]; do
	# The probe's last line: the ones before it are in too.
	grep -q '] SPAWN-IN-' "$LOG" 2>/dev/null && break
	sleep 0.1
	_i=$((_i + 1))
done

if grep -q '] MOUNT-POLICY-RO$' "$LOG"; then
	pass "read-only mount enforced"
elif grep -q '] MOUNT-POLICY-RW$' "$LOG"; then
	fail "ro mount is WRITABLE (mount policy inverted)"
else
	fail "mount policy probe did not run"
fi

if grep -q '] TMP-RW$' "$LOG"; then
	pass "container /tmp writable"
else
	fail "container /tmp not writable"
fi

if grep -q '] VARTMP-RW$' "$LOG"; then
	pass "container /var/tmp writable"
else
	fail "container /var/tmp not writable"
fi

# A program starts in its HOME, not the agent's /.
if grep -q '] SPAWN-IN-HOME$' "$LOG"; then
	pass "a program starts in its HOME"
else
	fail "a program does not start in its HOME"
fi

# ── Test 7: frame path alive end to end ─────────────────────────────

echo ""
echo "--- test 7: frame path ---"

if grep -q 'first frame' "$LOG"; then
	pass "first frame logged (readback path alive)"
else
	fail "no first-frame log — frame path silent"
fi

# The session's headless output must be resized to the compositor's
# real screen size by OUTPUT_SIZE at session launch — before any
# surface exists — so clients never see the built-in default screen.
if grep -q 'headless output resized to 2560x1600' "$LOG"; then
	pass "session output matches compositor screen (2560x1600)"
else
	grep 'headless output' "$LOG" | head -3 | sed 's/^/    /'
	fail "session output never took the compositor's screen size"
fi

# ── Test 7b: session shape truth — network, storage, caps ──────────────────
#
# Every doc claim about session shapes gets a marker: probes run
# INSIDE each session (spawned through its own daemon via the
# workspace's session routing) and print greppable verdicts into the
# compositor log.

echo ""
echo "--- test 7b: session shape truth ---"


# Park focus on a known workspace: the default-route probes must not
# inherit whatever workspace the previous block ended on.
key 5 alt

# net=full with no net VM, off PID 1 (byol): the host's NAT on a veth,
# said; name resolution and TCP work from inside the session.
if grep -q 'session test: net veth swmt500001 up, guest 100.94.132.134 routed' \
    "$LOG" && [ -e /sys/class/net/swmt500001 ]; then
	pass "full, no net VM: on a veth, said, swmt500001 up"
else
	grep 'session test' "$LOG" | tail -5 | sed 's/^/    /'
	fail "full, no net VM: the veth not said"
fi
if [ "$NET_GATE" = 1 ]; then
	key F10 alt
	wait_marker "] NETPROBE hostnet DNS-OK$" "nat: DNS resolves in-session"
	key F11 alt
	wait_marker "] NETPROBE hosttcp TCP-OK$" "nat: TCP connects in-session"
else
	skip_note "$NETPROBE_TARGET unreachable from host; nat asserts skipped" 2
fi
# Its resolver its gateway, bound read-only.
key r alt shift
wait_marker "] GWRES-OK$" "nat: /etc/resolv.conf names its gateway, read-only"

# Ephemerality by construction: /tmp is a tmpfs.
key F12 alt
wait_marker "] NETPROBE eph MOUNT: tmpfs /tmp tmpfs" "ephemeral: /tmp is tmpfs"

# vault: no network at all, but its bind persists.
key 6 alt
key F1 alt
wait_marker "] NETPROBE vault DNS-FAIL$" "vault: DNS dead (net none)"
key F2 alt
wait_marker "] NETPROBE vaulttcp TCP-FAIL$" "vault: TCP dead (net none)"
key F3 alt
wait_marker "] VAULT-WRITE-OK$" "vault: rw bind writable"
key F4 alt
wait_marker "] VAULT-READ-OK$" "vault: bind persists across spawns"
if [ -s "$WORKDIR/vaultdata/canary" ]; then
	pass "vault: canary visible on host side"
else
	fail "vault: canary missing on host side"
fi
# The flip's whole point: a file the container writes is owned by the
# session_uid on the host, not the compositor's uid.
_owner=$(stat -c '%u:%g' "$WORKDIR/vaultdata/canary" 2>/dev/null)
if [ "$_owner" = "500002:500002" ]; then
	pass "run_uid flip: the container owns the file it wrote (500002:500002)"
else
	echo "    canary owner is '$_owner', want 500002:500002"
	fail "run_uid flip: the file the container wrote is not owned by it"
fi
# The seccomp filter is installed, not just claimed: a syscall off
# the allowlist must come back EPERM inside the session.
key p alt shift
wait_marker "] SECPROBE-DENIED$" "seccomp: off-allowlist syscall EPERM in-session"
if grep -q "] SECPROBE-OPEN" "$LOG"; then
	fail "seccomp: filter not installed (probe ran open)"
fi
# The run_uid flip took effect: vault (session_uid 500002) runs as
# 500002, its own identity, not the compositor's.  This is the proof
# the container owns what it creates; without the flip it read the
# operator's uid here.
wait_marker "] SECPROBE-UID 500002 500002$" \
    "run_uid flip: the container runs as its session_uid"
# The runtime dir is the session's own: owned by it, private 0700.
wait_marker "] SECPROBE-XDG 500002 500002 700$" \
    "run_uid flip: XDG_RUNTIME_DIR is owned by the session, mode 0700"

# none: lo round-trips, external is dead.
key 7 alt
key F5 alt
wait_marker "] NETPROBE lo SELF-OK$" "loopback: lo round-trip works"
key F6 alt
wait_marker "] NETPROBE lotcp TCP-FAIL$" "loopback: external TCP dead"

# shared storage: ro readable-not-writable, rw crosses sessions.
key 8 alt
key F7 alt
wait_marker "] SHA-RW-OK$" "shared rw: session A writes"
key F8 alt
wait_marker "] SHA-RO-READ-OK$" "shared ro: readable"
wait_marker "] SHA-RO-WRITE-DENIED$" "shared ro: write denied"
if grep -q "] SHA-RO-WRITE-ALLOWED$" "$LOG"; then
	fail "shared ro: write went through"
fi
key 9 alt
key F9 alt
wait_marker "] SHB-SEES-A$" "shared rw: session B sees A's write"

# ── The /share mechanism: one setgid group, two distinct uids ───────
# sha (500004) and shb (500005) run as their own uids but share the
# 500500 group.  A file sha writes into /share is owned by sha's uid
# and the share group, group-writable, so shb reads (and could write)
# it.  A session without session_share has no writable /share.
key 8 alt
key d alt shift
wait_marker "] SHARE-A-WROTE$" "share: session A writes to /share"
key h alt shift
wait_marker "] SHARE-FLAGS-OK$" "share: /share is mounted nosuid,nodev"
_owner=$(stat -c '%u:%g' "$SHARE_DIR/from_sha" 2>/dev/null)
if [ "$_owner" = "500004:500500" ]; then
	pass "share: A's file is owned by its uid and the share gid"
else
	echo "    owner is '$_owner', want 500004:500500"
	fail "share: A's file has the wrong owner or group"
fi
_mode=$(stat -c '%a' "$SHARE_DIR/from_sha" 2>/dev/null)
case "$_mode" in
	?[67]?)	pass "share: A's file is group-writable (mode $_mode)" ;;
	*)	echo "    mode is '$_mode'"
		fail "share: A's file is not group-writable" ;;
esac
key 9 alt
key e alt shift
wait_marker "] SHARE-B-READ$" "share: session B reads A's file through /share"
key 6 alt
key f alt shift
wait_marker "] SHARE-OFF-OK$" "share: a session without session_share has no writable /share"
if grep -q "] SHARE-OFF-BAD$" "$LOG"; then
	fail "share: a share-off session could write /share"
fi

# agent caps: cgroup files carry the configured limits.
_pm=$(sudo -n cat /sys/fs/cgroup/scrotwm/agentc/pids.max 2>/dev/null)
if [ "$_pm" = "64" ]; then
	pass "agent caps: pids.max = 64"
else
	fail "agent caps: pids.max is '$_pm', want 64"
fi
_mm=$(sudo -n cat /sys/fs/cgroup/scrotwm/agentc/memory.max 2>/dev/null)
if [ "$_mm" = "268435456" ]; then
	pass "agent caps: memory.max = 256M"
else
	fail "agent caps: memory.max is '$_mm', want 268435456"
fi

# ── Test 7c: foreign-root flavor smoke (gated) ──────────────────────────────
#
# Same-install across distros (BYOL): an app from another distro's
# tree runs under the session machinery on the host kernel, on this
# compositor.  test_launch_app builds the namespace jail directly —
# scrotwmd itself cannot run inside a foreign root yet (it needs its
# wlroots library closure; the self-contained daemon is later work).
#
# Each flavor gets its own workspace (arg 3: the MOD+Shift+<key> that
# selects it), self-sufficient cradle to grave -- it never depends on
# another flavor's teardown to hand it an empty screen.  A direct
# client writes no bus-surface line, so the only proof it mapped is the
# region ceasing to be black.  That says nothing unless it was black
# first.  So each run waits for black, then for non-black.

flavor_smoke() {
	_fname=$1
	_froot=$2
	_fkey=$3

	echo ""
	echo "--- test 7c: $_fname root smoke ---"
	LAUNCH_APP="$(dirname "$TEST_CLIENT")/test_launch_app"
	if [ ! -x "$LAUNCH_APP" ]; then
		skip_note "test_launch_app not built" 1
		return
	fi

	key "$_fkey" alt shift		# this flavor's own workspace
	_ready=0
	_j=0
	while [ $_j -lt 6 ]; do
		capture_ppm
		if "$PPM_REGION" -c 000000 "$WORKDIR/shot.ppm" \
		    200 200 2300 1400 99 > /dev/null 2>&1; then
			_ready=1
			break
		fi
		key x alt
		sleep 1
		_j=$((_j + 1))
	done

	sudo -n env XDG_RUNTIME_DIR="$WORKDIR" \
	    WAYLAND_DISPLAY="$WL_SOCKET" \
	    "$LAUNCH_APP" --rootfs "$_froot" /usr/bin/foot \
	    > "$WORKDIR/$_fname.log" 2>&1 &
	_fpid=$!
	_j=0
	_ok=0
	while [ $_j -lt 15 ]; do
		capture_ppm
		# Exactly 1: ppm_region answers 0 inside the band, 1
		# outside it and 2 for any error, and a capture that
		# failed must not read as a screen with something on it.
		"$PPM_REGION" -c 000000 "$WORKDIR/shot.ppm" \
		    200 200 2300 1400 99 > /dev/null 2>&1
		if [ $? -eq 1 ]; then
			_ok=1
			break
		fi
		sleep 1
		_j=$((_j + 1))
	done
	[ "$_ready" -eq 1 ] || _ok=0
	if [ "$_ok" = 1 ]; then
		pass "$_fname root: foot renders via session machinery"
	else
		echo "    workspace was empty first: $_ready"
		sed 's/^/    /' "$WORKDIR/$_fname.log" | tail -6
		fail "$_fname root: foot never rendered, or the workspace was not empty to begin with"
	fi
	shot "ct_06_${_fname}_foot"
	sudo -n kill "$_fpid" 2>/dev/null || true
	wait "$_fpid" 2>/dev/null || true
}

if [ "$UBU_GATE" = 1 ]; then
	flavor_smoke ubuntu "$UBU_ROOT" u
else
	echo ""
	skip_note "no ubuntu rootfs at $UBU_ROOT (build: make rootfs ROOTFS=$UBU_ROOT ROOTFS_FLAVOR=ubuntu ROOTFS_EXTRA=foot)" 1
fi

if [ "$FED_GATE" = 1 ]; then
	flavor_smoke fedora "$FED_ROOT" i
else
	echo ""
	skip_note "no fedora rootfs at $FED_ROOT (build: make rootfs ROOTFS=$FED_ROOT ROOTFS_FLAVOR=fedora ROOTFS_EXTRA=foot)" 1
fi

# ── Test 7d: a session's death is contained ────────────────────────────────
#
# kill -9 one session's pid, the way a crash would.  The compositor
# logs the hangup, drops the session, and keeps running; the other
# sessions are untouched.  A forked crash never takes the machine down.

echo ""
echo "--- test 7d: session death is contained ---"

LO_PID=$(sed -n 's/^.*session lo: launched (pid \([0-9][0-9]*\), bus fd.*$/\1/p' "$LOG" | head -1)
TEST_PID=$(sed -n 's/^.*session test: launched (pid \([0-9][0-9]*\), bus fd.*$/\1/p' "$LOG" | head -1)
if [ -z "$LO_PID" ] || [ -z "$TEST_PID" ]; then
	fail "session pids not found in the compositor log"
else
	# The relay's own seccomp filter (KILL_PROCESS mode): the only
	# outside observer a filter on an exec-less process can have.
	if sudo -n grep -q '^Seccomp:[[:space:]]*2' "/proc/$LO_PID/status"; then
		pass "relay runs under its seccomp filter (Seccomp: 2)"
	else
		fail "relay has no seccomp filter installed"
	fi
	sudo -n kill -9 "$LO_PID" 2>/dev/null
	# The destroy is idle-scheduled after the hangup: wait for BOTH
	# lines, or a loaded box fails here spuriously.
	_i=0
	while [ $_i -lt 100 ]; do
		grep -q 'session lo: bus hangup/error, session gone' "$LOG" && \
		    grep -q 'session lo: destroying' "$LOG" && break
		sleep 0.1
		_i=$((_i + 1))
	done
	if grep -q 'session lo: bus hangup/error, session gone' "$LOG" && \
	    grep -q 'session lo: destroying' "$LOG"; then
		pass "killed session logged as gone and destroyed"
	else
		grep 'session lo' "$LOG" | tail -5 | sed 's/^/    /'
		fail "compositor did not log the killed session"
	fi
	# kill -0 is the oracle; grepping the log for FATAL is not —
	# apps inside sessions print their own (chromium's sandbox
	# says FATAL when the seccomp policy denies it, correctly).
	if sudo -n kill -0 "$WM_PID" 2>/dev/null; then
		pass "compositor survives a session's death"
	else
		fail "compositor died with the session"
	fi
	if sudo -n kill -0 "$TEST_PID" 2>/dev/null; then
		pass "the other session is untouched"
	else
		fail "another session died with the killed one"
	fi
	# The unconditional cgroup is the death backstop, and destroy
	# must leave nothing of it: this poll is the only observer the
	# cgroup.kill + bounded-rmdir path has.  Without it, reverting
	# that code passes every suite.
	_i=0
	while sudo -n test -d /sys/fs/cgroup/scrotwm/lo 2>/dev/null && \
	    [ $_i -lt 30 ]; do
		sleep 0.1
		_i=$((_i + 1))
	done
	if sudo -n test -d /sys/fs/cgroup/scrotwm/lo 2>/dev/null; then
		fail "killed session's cgroup was not removed"
	else
		pass "killed session's cgroup killed and removed"
	fi
fi

# ── Test 8: shutdown ────────────────────────────────────────────────────────

echo ""
echo "--- test 8: shutdown ---"

sudo kill "$WM_PID" 2>/dev/null || true
_i=0
_exited=0
while [ $_i -lt 80 ]; do
	if ! sudo -n kill -0 "$WM_PID" 2>/dev/null; then
		_exited=1
		break
	fi
	sleep 0.1
	_i=$((_i + 1))
done
WM_PID=""

if [ "$_exited" -eq 1 ]; then
	pass "compositor exited cleanly"
else
	fail "compositor did not exit"
fi

# Nothing of this run may survive shutdown — monitors, compositors,
# session daemons, spawned apps, all of it.  The cgroups are the
# honest registry: pgrep -f only sees argv, and most session
# processes carry no workdir there, so on its own it passes vacuously.
# TERM'd app trees may take a moment to die; poll bounded.
_i=0
_left=$(pgrep -f "$WORKDIR" 2>/dev/null || true)
_cgleft=$(sudo -n sh -c \
    'cat /sys/fs/cgroup/scrotwm/*/cgroup.procs 2>/dev/null' || true)
while { [ -n "$_left" ] || [ -n "$_cgleft" ]; } && [ $_i -lt 50 ]; do
	sleep 0.1
	_i=$((_i + 1))
	_left=$(pgrep -f "$WORKDIR" 2>/dev/null || true)
	_cgleft=$(sudo -n sh -c \
	    'cat /sys/fs/cgroup/scrotwm/*/cgroup.procs 2>/dev/null' || true)
done
if [ -z "$_left" ] && [ -z "$_cgleft" ]; then
	pass "no leftover processes (cgroups empty)"
else
	fail "leftover processes: argv [$(echo "$_left" | tr '\n' ' ')] cgroup [$(echo "$_cgleft" | tr '\n' ' ')]"
	# shellcheck disable=SC2086
	ps -o pid,user,args -p $(echo "$_left" "$_cgleft" | tr ' \n' ',,') \
	    2>/dev/null | sed 's/^/    /'
fi

# The test session's veth went with it (monitor_session_release): no fd
# held it, as a tap's is held.
if [ ! -e /sys/class/net/swmt500001 ] &&
    [ ! -e /sys/class/net/swmv500001 ]; then
	pass "its end: the test session's veth gone"
else
	fail "its end: swmt500001 or swmv500001 left"
fi

echo ""
echo "screenshots (review these):"
ls "$SHOTS"/ct_*.png 2>/dev/null | sed 's/^/  /'
tally_done
