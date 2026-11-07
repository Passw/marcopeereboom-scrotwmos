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

# test_dom0_pid1.sh -- the dom0 runs no program of its own, headless.
#
# The fully-static musl dom0 swm-wl runs as PID 1 of a pid namespace, in a
# user namespace whose root is host uid 100000 (never the host's root), a
# mount, uts and net namespace of its own, with an /etc/passwd that has
# _swm: so the whole appliance start runs -- the bringup, the privsep
# fork, the compositor on the headless backend -- and nothing of the
# host's is within its reach.  Its config asks for a program each way the
# compositor could fork one: an autorun, a bar_action, a session with no
# isolation, and, once it is up, the keys for a terminal on the host
# session and for the search menu.  Each is refused in the dom0's words,
# and none reaches an exec.  The compositor itself runs under its exec
# filter: its own /proc status says so (Seccomp 2, NoNewPrivs 1), not only
# its log.  A config PID 1 cannot run on -- the removed key dhcp, or one
# the compositor refuses -- powers the box off, said.  The power key
# powers it off as PID 1 alone: in a dev run it ends the run, said, and
# the host stays up.  test_host_boot.sh
# is the same on the signed image, in qemu.
#
# usage: test_dom0_pid1.sh   (root: check-root, FAIL_ON_SKIP=1)

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
. "$ROOT/regress/musl_dom0.sh"

PLAN=13
NSUID=100000	# the namespace's uid 0, on the host

[ "$(id -u)" -eq 0 ] || skip "needs root (check-root): a uid range to map"
_why=$(musl_dom0_why)
[ -z "$_why" ] || skip "$_why"
command -v wtype > /dev/null 2>&1 || skip "no wtype"
unshare --help 2> /dev/null | grep -q -- --map-users ||
    skip "unshare cannot map a uid range (util-linux 2.38)"

# Not under /tmp or /run: PID 1 mounts over both.
WORK=$(mktemp -d /var/tmp/d0pid1.XXXXXX)
[ -n "$WORK" ] && [ -d "$WORK" ] || exit 1
NSPID=""
cleanup() {
	trap : INT TERM HUP
	# The unshare that holds PID 1 (--kill-child): it ignores TERM.
	if [ -s "$WORK/wm.pid" ]; then
		kill -KILL "$(cat "$WORK/wm.pid")" 2> /dev/null
	fi
	if [ -n "$NSPID" ]; then
		kill "$NSPID" 2> /dev/null
		wait "$NSPID" 2> /dev/null
	fi
	[ -n "${KEEP:-}" ] || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

cp "$MUSL_DOM0_WL" "$WORK/swm-wl"
printf 'root:x:0:0:root:/root:/bin/false\n_swm:x:989:989::/home/_swm:/bin/false\n' \
    > "$WORK/passwd"
printf 'root:x:0:\n_swm:x:989:\nkvm:x:990:\n_gpu:x:988:_swm\n' > "$WORK/group"
cat > "$WORK/c.conf" <<EOF
modkey			= Mod1
guru_grab		= 0
session_default		= host
autorun			= ws[1]:/usr/local/bin/swm-vmm
bar_action		= /usr/local/bin/swm-vmm
session_isolation[plain] = none
session_daemon[plain]	= /usr/local/bin/swm-vmm
EOF
chmod 0755 "$WORK/swm-wl"
chmod 0644 "$WORK/passwd" "$WORK/group" "$WORK/c.conf"
chmod 0755 "$WORK"
chown "$NSUID:$NSUID" "$WORK"

# In the namespaces: the passwd, then swm-wl as PID 1 (killed with its
# unshare); once its bar has settled, the compositor's status, and the
# two keys.  Its /proc, mounted by it, is the pid namespace's.
unshare --user --map-users="0:$NSUID:65536" --map-groups="0:$NSUID:65536" \
    --setuid 0 --setgid 0 --mount --uts --net --ipc sh -c '
	W=$1
	mount --bind "$W/passwd" /etc/passwd &&
	    mount --bind "$W/group" /etc/group || exit 2
	env -i WLR_BACKENDS=headless unshare --pid --fork --kill-child \
	    "$W/swm-wl" -f "$W/c.conf" > "$W/wm.log" 2>&1 &
	wm=$!
	echo $wm > "$W/wm.pid"
	up() { grep -q "$1" "$W/wm.log" 2> /dev/null; }
	i=0
	while ! up "bar_action: " && [ $i -lt 100 ]; do
		sleep 0.1; i=$((i + 1))
	done
	for d in /proc/[0-9]*; do
		[ "$(awk "/^Uid:/ { print \$2 }" "$d/status" 2> /dev/null)" = 989 ] ||
		    continue
		grep -E "^(Seccomp|NoNewPrivs):" "$d/status" > "$W/status"
		break
	done
	export WAYLAND_DISPLAY=/run/swm/wayland-0
	wtype -M alt -M shift -k Return -m shift -m alt
	wtype -M alt -M shift -k slash -m shift -m alt
	i=0
	while ! { up "spawn_custom: " && up "search: "; } && [ $i -lt 50 ]; do
		sleep 0.1; i=$((i + 1))
	done
	kill -KILL $wm; wait $wm' _ "$WORK" > "$WORK/ns.log" 2>&1 &
NSPID=$!
wait "$NSPID"
NSPID=""
# Reaped with it: cleanup must never KILL that pid, now another's.
rm -f "$WORK/wm.pid"

if ! grep -q 'Running on Wayland display' "$WORK/wm.log" 2> /dev/null; then
	sed 's/^/    /' "$WORK/ns.log" "$WORK/wm.log" 2> /dev/null | tail -15
	fail "the dom0 swm-wl came up as PID 1, past privsep"
else
	pass "the dom0 swm-wl came up as PID 1, past privsep"
fi

NOTHING="the dom0 runs no program of its own; refused"
for _r in "autorun: $NOTHING" "bar_action: $NOTHING" \
    "session plain: a daemon with no isolation: $NOTHING" \
    "spawn_custom: 'term' routes to session host, which has no daemon: $NOTHING" \
    "search: $NOTHING"; do
	if grep -qF "$_r" "$WORK/wm.log" 2> /dev/null; then
		pass "refused: ${_r%%: *}"
	else
		grep -E 'refused|exec' "$WORK/wm.log" | head -8 | sed 's/^/    /'
		fail "refused: ${_r%%: *}"
	fi
done

EXECFAIL="spawn: execvp|: exec '|bar_action: exec|execve failed"
if grep -qE "$EXECFAIL" "$WORK/wm.log" 2> /dev/null; then
	grep -E "$EXECFAIL" "$WORK/wm.log" | head -5 | sed 's/^/    /'
	fail "no fork of a program got as far as an exec"
else
	pass "no fork of a program got as far as an exec"
fi

# Seccomp 2: a filter; NoNewPrivs 1: the filter's precondition, and no
# setuid program could lift it.
if grep -qx 'Seccomp:[[:space:]]*2' "$WORK/status" 2> /dev/null &&
    grep -qx 'NoNewPrivs:[[:space:]]*1' "$WORK/status" 2> /dev/null; then
	pass "the compositor runs filtered (its /proc status: Seccomp 2)"
else
	sed 's/^/    /' "$WORK/status" 2> /dev/null
	fail "the compositor runs filtered (its /proc status: Seccomp 2)"
fi

# A config PID 1 cannot run on: said, and powered off -- never the
# reboot that boots it again and unlocks the disks each time.  reboot(2)
# in a pid namespace of its own ends that namespace's init by a signal,
# which the unshare and the timeout pass up as their status: SIGINT for
# a power-off, 130; SIGHUP for a reboot, 129; the timeout's KILL, 137.
# The config $1, its log $2; bounded at 30 s; the status in RC.
refused() {
	printf '%s\n' "$1" > "$WORK/r.conf"
	chmod 0644 "$WORK/r.conf"
	unshare --user --map-users="0:$NSUID:65536" \
	    --map-groups="0:$NSUID:65536" --setuid 0 --setgid 0 --mount \
	    --uts --net --ipc sh -c '
		W=$1
		mount --bind "$W/passwd" /etc/passwd &&
		    mount --bind "$W/group" /etc/group || exit 2
		env -i WLR_BACKENDS=headless timeout -s KILL 30 unshare --pid \
		    --fork --kill-child "$W/swm-wl" -f "$W/r.conf" \
		    > "$W/$2" 2>&1' _ "$WORK" "$2" > "$WORK/ns-$2" 2>&1
	RC=$?
}
# $1 the config, $2 its log, $3 the line said, $4 the row.
powers_off() {
	refused "$1" "$2"
	if [ "$RC" = 130 ] && grep -qF "$3" "$WORK/$2"; then
		pass "$4"
	else
		echo "    status $RC (130: powered off)"
		sed 's/^/    /' "$WORK/$2" "$WORK/ns-$2" 2> /dev/null | tail -8
		fail "$4"
	fi
}
powers_off "dhcp = 1" r1.log \
    "the key dhcp is gone: write dom0_net = dhcp; powering off" \
    "a stale dhcp key: said, powered off before the fork"
powers_off "bogus_key = 1" r2.log \
    "the compositor refused its config; powering off" \
    "a config the compositor refuses: PID 1 powers off"
powers_off "modkey = Mod1" r3.log \
    "the compositor refused its config; powering off" \
    "no session_default: PID 1 powers off"

# The power key -- the dom0 config's bind, the button's keysym -- sent
# once the compositor is up.  As PID 1 the box powers off (its
# namespace, 130).  A dev run -- sh PID 1 of the namespace, swm-wl its
# child, as a sudo run -- ends and the host stays up: swm-wl 0, and sh
# lives on to say so.  Were the gate missing, reboot(2) from a child
# namespace ends that namespace's init (sh, 130), never the host.
# Bounded at 30 s: a key that never arrives is the timeout's 137.
printf 'modkey = Mod1\nsession_default = host\nbind[poweroff] = XF86PowerOff\n' \
    > "$WORK/p.conf"
cat > "$WORK/power.sh" <<'EOF'
W=$1 how=$2 log=$3
mount --bind "$W/passwd" /etc/passwd &&
    mount --bind "$W/group" /etc/group || exit 2
if [ "$how" = pid1 ]; then
	env -i WLR_BACKENDS=headless timeout -s KILL 30 unshare --pid \
	    --fork --kill-child "$W/swm-wl" -f "$W/p.conf" > "$W/$log" 2>&1 &
	dir=/run/swm
else
	mkdir -m 0700 "$W/run" && chown 989:989 "$W/run" || exit 2
	env -i WLR_BACKENDS=headless SUDO_UID=989 SUDO_GID=989 \
	    XDG_RUNTIME_DIR="$W/run" timeout -s KILL 30 unshare --pid \
	    --fork --kill-child sh -c '"$1" -f "$2"; echo "sh: rc=$?"' _ \
	    "$W/swm-wl" "$W/p.conf" > "$W/$log" 2>&1 &
	dir=$W/run
fi
wm=$!
i=0
while kill -0 $wm 2> /dev/null &&
    ! grep -q 'Running on Wayland display' "$W/$log" 2> /dev/null &&
    [ $i -lt 200 ]; do
	sleep 0.1; i=$((i + 1))
done
d=$(sed -n 's/.*Running on Wayland display //p' "$W/$log" | head -1)
case $d in /*) ;; *) d=$dir/$d ;; esac
WAYLAND_DISPLAY=$d wtype -k XF86PowerOff
wait $wm
EOF
chmod 0644 "$WORK/p.conf" "$WORK/power.sh"
# $1 pid1 or dev, its log $2; the status in RC.
power_key() {
	unshare --user --map-users="0:$NSUID:65536" \
	    --map-groups="0:$NSUID:65536" --setuid 0 --setgid 0 --mount \
	    --uts --net --ipc sh "$WORK/power.sh" "$WORK" "$1" "$2" \
	    > "$WORK/ns-$2" 2>&1
	RC=$?
}
power_key pid1 k1.log
if [ "$RC" = 130 ] &&
    grep -qF "monitor: the compositor asked to power off" "$WORK/k1.log"; then
	pass "the power key as PID 1: said, powered off"
else
	echo "    status $RC (130: powered off)"
	sed 's/^/    /' "$WORK/k1.log" "$WORK/ns-k1.log" 2> /dev/null | tail -8
	fail "the power key as PID 1: said, powered off"
fi
power_key dev k2.log
if [ "$RC" = 0 ] && grep -qx "sh: rc=0" "$WORK/k2.log" &&
    grep -qF "monitor: the compositor asked to power off" "$WORK/k2.log" &&
    grep -qF "monitor: power off refused: not PID 1" "$WORK/k2.log"; then
	pass "the power key in a dev run: refused, the run ends, its sh lives"
else
	echo "    status $RC (0: ended, its sh alive; 130: powered off)"
	sed 's/^/    /' "$WORK/k2.log" "$WORK/ns-k2.log" 2> /dev/null | tail -8
	fail "the power key in a dev run: refused, the run ends, its sh lives"
fi

tally_done
