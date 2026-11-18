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

# test_dom0_noexec.sh -- nothing the dom0 can write can run, and a
# container still runs its world's programs (doc/appliance-os.md, "Three
# programs, and nothing else").
#
# The dom0 as PID 1: the fully-static musl dom0 swm-wl is started as PID 1
# of a new pid namespace, in a user and mount namespace of its own, so its
# PID-1 bringup runs and mounts over nothing of the host's.  It stops at
# privsep (no _swm user here), after the mounts.  The mounts it added --
# the lines of the mount table that were not there before it ran -- are
# /tmp and /dev/shm nosuid,nodev,noexec, /run and /dev/pts nosuid,noexec
# (/run keeps its devices: the monitor mounts swmdata through a node there).
# devtmpfs cannot be mounted in a user namespace: /dev is test_host_boot.sh's,
# which reads the line PID 1 says when it mounts it.
#
# A world's disk (root only): the dom0 mounts it noexec
# (lib/libsession/dom0_fstab.c; test_dom0_paths mounts a line through it
# and reads the flags).  A container rooted on such a mount runs its
# programs all the same: the launcher remounts its binds with its own
# flags (session.c), and the forced noexec leans on that.  The static
# agent is the rootfs's one program, on a noexec bind -- the control: it
# cannot be exec'd there -- and test_session_ns launches it as a
# container session and talks to it over the bus.  Its cgroup is removed
# on every exit, and a live session's tree is never touched.
#
# usage: test_dom0_noexec.sh <path/to/test_session_ns>
#   Unprivileged, the first half runs and the second is skipped; as root
#   (check-root, FAIL_ON_SKIP=1) both run.

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
. "$ROOT/regress/musl_dom0.sh"

PLAN=6
NSTEST=${1:?usage: test_dom0_noexec.sh <test_session_ns>}
AGENT="$ROOT/build/agent/scrotwmd"

WORK=$(mktemp -d /tmp/d0noexec.XXXXXX)
[ -n "$WORK" ] && [ -d "$WORK" ] || exit 1
chmod 711 "$WORK"
NSCG=/sys/fs/cgroup/scrotwm/nstest
cleanup() {
	trap : INT TERM HUP
	# test_session_ns ends its session on every exit it makes; a kill
	# from outside (the timeout) leaves it, and its cgroup, here.
	if [ "$(id -u)" -eq 0 ] && [ -d "$NSCG" ]; then
		echo 1 > "$NSCG/cgroup.kill" 2> /dev/null
		rmdir "$NSCG" 2> /dev/null
	fi
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# --- the dom0 as PID 1 ---------------------------------------------------

# mount_opts <mountinfo> <mount point>: the per-mount options and the
# fstype of the one line at that mount point, or nothing.
mount_opts() {
	awk -v mp="$2" '$5 == mp {
		for (i = 7; $i != "-"; i++) ;
		print $6, $(i + 1)
	}' "$1"
}

# Never as root: a real root's bringup would reach the host's /dev/kvm
# and hostname.  Root (check-root) runs it as the user who ran sudo.
A=$WORK/pid1
mkdir -m 0700 "$A"
AS=""
if [ "$(id -u)" -eq 0 ]; then
	AS="setpriv --reuid=${SUDO_UID:-65534} --regid=${SUDO_GID:-65534}"
	AS="$AS --clear-groups"
	chown "${SUDO_UID:-65534}:${SUDO_GID:-65534}" "$A"
fi
_why=$(musl_dom0_why)
if [ -z "$_why" ] && ! $AS unshare -Urm true 2> /dev/null; then
	_why="no user namespaces here (unshare -Urm)"
fi
if [ -n "$_why" ]; then
	skip_note "$_why" 4
else
	# The table before, then swm-wl as PID 1 in the same mount
	# namespace, then the table after: its /proc, of a pid namespace
	# gone, comes off first.  Its /tmp covers this directory, so the
	# files are open before it runs.
	$AS sh -c 'cp "$2" "$1/swm-wl"' _ "$A" "$MUSL_DOM0_WL"
	$AS unshare -Urm sh -c '
	    exec 3> "$1/after" 4> "$1/wm.log"
	    cat /proc/self/mountinfo > "$1/before"
	    env -i WLR_BACKENDS=headless timeout 20 unshare -pf \
		"$1/swm-wl" -f /nonexistent >&4 2>&1
	    umount /proc
	    cat /proc/self/mountinfo >&3' _ "$A"
	# Only its own mounts: the lines whose mount id is new.
	awk 'NR == FNR { seen[$1] = 1; next } !($1 in seen)' \
	    "$A/before" "$A/after" > "$A/added" 2> /dev/null
	if ! grep -q 'no _swm user' "$A/wm.log"; then
		sed 's/^/    /' "$A/wm.log" | tail -10
	fi
	for _m in /run /tmp /dev/shm /dev/pts; do
		case $_m in
		/dev/pts)	_want="nosuid noexec"; _fs=devpts ;;
		/run)		_want="nosuid noexec"; _fs=tmpfs ;;
		*)		_want="nosuid nodev noexec"; _fs=tmpfs ;;
		esac
		set -- $(mount_opts "$A/added" "$_m")
		_ok=1
		[ $# -eq 2 ] && [ "$2" = "$_fs" ] || _ok=0
		for _o in $_want; do
			case ",${1:-}," in
			*",$_o,"*) ;;
			*) _ok=0 ;;
			esac
		done
		if [ "$_ok" -eq 1 ]; then
			pass "PID 1 mounts $_m $_fs $(echo "$_want" | tr ' ' ,)"
		else
			echo "    mounted it as: ${1:-nothing} ${2:-}"
			fail "PID 1 mounts $_m $_fs $(echo "$_want" | tr ' ' ,)"
		fi
	done
fi

# --- a world's disk ------------------------------------------------------

_guard=""
[ "$(id -u)" -ne 0 ] || _guard=$(cgroup_guard)
if [ "$(id -u)" -ne 0 ]; then
	skip_note "a world's disk needs root (check-root)" 2
elif [ -n "$_guard" ]; then
	skip_note "$_guard" 2
elif [ ! -x "$AGENT" ] || readelf -l "$AGENT" | grep -q INTERP; then
	skip_note "no static agent at $AGENT (make agent)" 2
elif [ ! -x "$NSTEST" ]; then
	skip_note "no $NSTEST" 2
else
	R=$WORK/world
	# The fixed names a root in the store carries, .old_root among them:
	# the launcher makes none (session_rootfs_ok).
	mkdir -p "$R/bin" "$R/proc" "$R/dev" "$R/tmp" "$R/var/tmp" "$R/etc" \
	    "$R/run" "$R/sys" "$R/.old_root"
	cp "$AGENT" "$R/bin/scrotwmd"
	chmod 0755 "$R" "$R/bin/scrotwmd"
	# The dom0's view of the disk: the rootfs on a noexec mount.  The
	# namespace's own, so the host sees none of it.
	unshare -m sh -c '
	    mount --make-rprivate / &&
	    mount --bind "$1" "$1" &&
	    mount -o remount,bind,noexec "$1" || exit 2
	    "$1/bin/scrotwmd" -V > /dev/null 2>&1
	    echo "direct=$?"
	    timeout 30 "$2" "$1"' _ "$R" "$NSTEST" > "$WORK/ns.log" 2>&1
	if grep -qx 'direct=126' "$WORK/ns.log"; then
		pass "control: the rootfs's own mount refuses a direct exec"
	else
		grep '^direct=' "$WORK/ns.log" | sed 's/^/    /'
		fail "control: the rootfs's own mount refuses a direct exec"
	fi
	if grep -q '^=== PASS ===$' "$WORK/ns.log" &&
	    grep -q '^PING -> PONG ok$' "$WORK/ns.log"; then
		pass "a container rooted on that disk runs its program"
	else
		grep -v -e xkbcommon -e '\[INFO\]' "$WORK/ns.log" | tail -10 |
		    sed 's/^/    /'
		fail "a container rooted on that disk runs its program"
	fi
fi

tally_done
