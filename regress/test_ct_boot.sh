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
# test_ct_boot -- swmtool ct end to end, as root: a small Void root made
# of this host's runit, dash and coreutils, its one service printing
# "hello" each second and, at its finish, writing a file on a bind.  In
# mount, PID and net namespaces of the test's own: a tmpfs over /etc/sv,
# /var/lib, /var/log and /run, an overlay on /etc (a ct user, its range
# in subuid and subgid), the test's own runsvdir on /var/service, this tree's
# swmtool copied as the installed one.  The cgroup is runbox's box's
# scrotwmos-ct/t1, removed after; never the host's or the sessions'.
#
#   start      ct start: up; pid 1 the range's root on the host (Uid),
#	       under seccomp (mode 2), in scrotwmos-ct/t1/ct; list up
#   ns         exec id -u: 0; hostname t1; /sys/class/net lo alone (net:
#	       none); the root's own /etc, not the host's
#   net        lo up; ping_group_range the range's groups
#   caps       exec's bounding set without CAP_NET_ADMIN, CAP_NET_RAW
#   exec       on a terminal (script): a pty of the container's devpts
#   limits     memory.max and pids.max the YAML's; a pid count past
#	       pids.max refused
#   service    the root's service run by its own runsvdir (sv status)
#   seccomp    exec: a mount refused, an unshare of a user namespace
#	       refused
#   console    the console relays the service's lines; Ctrl-] leaves
#   stop       ct stop: down in runit's own way, the service's finish
#	       run (its file on the bind), ct/ removed, list down
#   temp       --temp: a write inside, gone from the root after it stops;
#	       its service gone
#   refused    an init of /sbin/init, a root owned by root: start refused,
#	       nothing laid
#   enable     enable: no down file, boot on; disable: the down file
#
# usage: make check-root, which runs it in runbox (sh test_ct_boot.sh
# <builddir>/regress): never bare, the host's cgroups are not its own

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
# The builddir's swmtool: B is its regress/.
SWMTOOL="$(dirname "$B")/installer/swmtool"
CTUID=64124
RANGE=327680
CD=/var/lib/scrotwmos/ct
CG=/sys/fs/cgroup/scrotwmos-ct

# The root t1: the host's programs and their libraries, a service.
root_make() {
	_r=$1
	mkdir -p "$_r/etc/runit/runsvdir/default" "$_r/etc/sv/hello" \
	    "$_r/usr/bin" "$_r/usr/lib" "$_r/proc" "$_r/sys" "$_r/dev" \
	    "$_r/run" "$_r/tmp" "$_r/data" "$_r/root"
	ln -s usr/bin "$_r/bin"
	ln -s usr/bin "$_r/usr/sbin"
	ln -s usr/lib "$_r/lib"
	ln -s usr/lib "$_r/lib64"
	for _p in runsvdir runsv sv sh dash sleep cat id hostname ls touch \
	    echo mount unshare tty; do
		_f=$(command -v "$_p") || return 1
		cp -L "$_f" "$_r/usr/bin/$_p"
		ldd "$_f" 2>/dev/null | awk '/\// { print $(NF - 1) }' |
		    while read -r _l; do
			cp -nL "$_l" "$_r/usr/lib/"
		done
	done
	echo "root:x:0:0::/root:/bin/sh" > "$_r/etc/passwd"
	echo "root:x:0:" > "$_r/etc/group"
	echo "t1-root" > "$_r/etc/marker"
	printf '#!/bin/sh\nwhile :; do echo hello; sleep 1; done\n' > \
	    "$_r/etc/sv/hello/run"
	printf '#!/bin/sh\ntouch /data/finished\n' > "$_r/etc/sv/hello/finish"
	chmod 755 "$_r/etc/sv/hello/run" "$_r/etc/sv/hello/finish"
	ln -s /run/runit/supervise.hello "$_r/etc/sv/hello/supervise"
	ln -s /etc/sv/hello "$_r/etc/runit/runsvdir/default/hello"
	chown -hR "$RANGE:$RANGE" "$_r"
}

if [ "${2:-}" = inner ]; then
	W=$3
	R=$W/res
	mount --make-rprivate /
	mount -t sysfs sysfs /sys
	mount -t cgroup2 cgroup2 /sys/fs/cgroup
	mkdir -p "$W/etc.up" "$W/etc.work"
	mount -t overlay overlay \
	    -o lowerdir=/etc,upperdir="$W/etc.up",workdir="$W/etc.work" /etc
	mount -t tmpfs tmpfs /run
	mount -t tmpfs tmpfs /etc/sv
	mount -t tmpfs tmpfs /var/lib
	mount -t tmpfs tmpfs /var/log
	mount -t tmpfs -o mode=755 tmpfs /usr/local/bin
	cp "$W/swmtool" /usr/local/bin/swmtool
	SWMTOOL=/usr/local/bin/swmtool
	mkdir -p /run/runit/runsvdir/current "$CD"
	chmod 755 /var/lib /var/lib/scrotwmos "$CD"
	echo "ct:x:$CTUID:$CTUID::$CD:/sbin/nologin" >> /etc/passwd
	echo "ct:x:$CTUID:" >> /etc/group
	echo "ct:$RANGE:65536" >> /etc/subuid
	echo "ct:$RANGE:65536" >> /etc/subgid
	root_make "$CD/t1" || { echo "MADE=no" >> "$R"; exit 0; }
	mkdir -p "$W/data"
	chown "$RANGE:$RANGE" "$W/data"
	cat > "$CD/t1.yaml" <<-EOF
	memory: 256M
	pids: 64
	net: none
	bind: $W/data:/data
	EOF
	printf 'init: /sbin/init\n' > "$CD/bad.yaml"
	mkdir -p "$CD/bad" "$CD/rootown"
	chown "$RANGE:$RANGE" "$CD/bad"
	printf 'net: none\n' > "$CD/rootown.yaml"
	PATH=/usr/bin:/usr/sbin:/bin:/sbin runsvdir -P /var/service \
	    > "$W/runsvdir.log" 2>&1 &

	"$SWMTOOL" ct start t1 > "$W/start.out" 2>&1
	echo "START=$?" >> "$R"
	P1=$(cat /run/ct/t1/pid 2>/dev/null)
	echo "P1=$P1" >> "$R"
	echo "P1UID=$(awk '/^Uid:/ { print $2 }' "/proc/$P1/status")" >> "$R"
	echo "P1SECCOMP=$(awk '/^Seccomp:/ { print $2 }' \
	    "/proc/$P1/status")" >> "$R"
	echo "P1CG=$(cat "/proc/$P1/cgroup")" >> "$R"
	"$SWMTOOL" ct list -v > "$W/list1.out" 2>&1

	echo "ID=$("$SWMTOOL" ct exec t1 id -u 2>&1)" >> "$R"
	echo "HOST=$("$SWMTOOL" ct exec t1 hostname 2>&1)" >> "$R"
	echo "NET=$("$SWMTOOL" ct exec t1 ls /sys/class/net 2>&1 |
	    tr '\n' ' ')" >> "$R"
	echo "MARK=$("$SWMTOOL" ct exec t1 cat /etc/marker 2>&1)" >> "$R"
	echo "LOFLAGS=$("$SWMTOOL" ct exec t1 cat /sys/class/net/lo/flags 2>&1)" >> "$R"
	echo "PINGG=$("$SWMTOOL" ct exec t1 cat /proc/sys/net/ipv4/ping_group_range 2>&1 |
	    tr '\t' ' ')" >> "$R"
	echo "CAPBND=$("$SWMTOOL" ct exec t1 sh -c \
	    'while read k v; do [ "$k" = CapBnd: ] && echo $v; done < /proc/self/status' 2>&1)" >> "$R"
	script -qec "$SWMTOOL ct exec t1 tty" /dev/null > "$W/tty.out" 2>&1
	echo "EXECTTY=$(tr -d '\r' < "$W/tty.out")" >> "$R"
	echo "MEM=$(cat $CG/t1/memory.max)" >> "$R"
	echo "PIDS=$(cat $CG/t1/pids.max)" >> "$R"
	"$SWMTOOL" ct exec t1 sh -c 'i=0; while [ $i -lt 80 ]; do
	    sleep 5 & i=$((i + 1)); done; wait' > "$W/fork.out" 2>&1
	grep -q "fork\|Resource\|again" "$W/fork.out" &&
	    echo "FORKCAP=yes" >> "$R"
	sleep 2
	"$SWMTOOL" ct exec t1 sv status /etc/runit/runsvdir/default/hello \
	    > "$W/sv.out" 2>&1
	"$SWMTOOL" ct exec t1 mount -t tmpfs tmpfs /tmp > "$W/mount.out" 2>&1
	echo "MOUNT=$?" >> "$R"
	"$SWMTOOL" ct exec t1 unshare -U true > "$W/unshare.out" 2>&1
	echo "UNSHARE=$?" >> "$R"

	{ sleep 3; printf '\035'; } | timeout 20 "$SWMTOOL" ct console t1 \
	    > "$W/con.out" 2> "$W/con.err"
	echo "CON=$?" >> "$R"

	"$SWMTOOL" ct stop t1 > "$W/stop.out" 2>&1
	echo "STOP=$?" >> "$R"
	[ -e "$W/data/finished" ] && echo "FINISHED=yes" >> "$R"
	[ -d "$CG/t1/ct" ] || echo "CTGONE=yes" >> "$R"
	"$SWMTOOL" ct list > "$W/list2.out" 2>&1

	"$SWMTOOL" ct start --temp t1 > "$W/temp.out" 2>&1
	echo "TEMP=$?" >> "$R"
	"$SWMTOOL" ct exec t1 touch /etc/scratch > "$W/temp2.out" 2>&1
	echo "TEMPW=$?" >> "$R"
	"$SWMTOOL" ct stop t1 > "$W/temp3.out" 2>&1
	[ -e "$CD/t1/etc/scratch" ] || echo "TEMPGONE=yes" >> "$R"
	sleep 6
	[ -e /var/service/ct-t1.temp ] || echo "TEMPSV=gone" >> "$R"

	"$SWMTOOL" ct start bad > "$W/bad.out" 2>&1
	echo "BAD=$?" >> "$R"
	[ -e /etc/sv/ct-bad ] || echo "BADNONE=yes" >> "$R"
	"$SWMTOOL" ct start rootown > "$W/rootown.out" 2>&1
	echo "ROOTOWN=$?" >> "$R"

	"$SWMTOOL" ct enable t1 > "$W/enable.out" 2>&1
	echo "ENABLE=$?" >> "$R"
	[ -e /etc/sv/ct-t1/down ] || echo "NODOWN=yes" >> "$R"
	"$SWMTOOL" ct list > "$W/list3.out" 2>&1
	"$SWMTOOL" ct disable t1 > "$W/disable.out" 2>&1
	echo "DISABLE=$?" >> "$R"
	[ -e /etc/sv/ct-t1/down ] && echo "DOWN=yes" >> "$R"
	"$SWMTOOL" ct stop t1 > /dev/null 2>&1
	rmdir "$CG/t1/ct" "$CG/t1/run" "$CG/t1" 2>/dev/null
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=18

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
# runbox's cgroup namespace, its cgroup2 the box's alone; the host's
# scrotwmos-ct, or a live box's, never touched.
if [ "$(readlink /proc/self/ns/cgroup)" = "$(readlink /proc/1/ns/cgroup)" ]; then
	echo "test_ct_boot: not in runbox; run it by make check-root" >&2
	exit 1
fi
for _p in unshare runsvdir runsv sv svlogd newuidmap newgidmap ldd script; do
	command -v "$_p" > /dev/null 2>&1 || skip "no $_p"
done
[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
[ -d /sys/fs/cgroup/scrotwmos-ct/t1 ] &&
    skip "a container t1 is there already; refusing to run beside it"

W=$(mktemp -d "${TMPDIR:-/tmp}/ctboot.XXXXXX")
chmod 755 "$W"
cleanup() {
	trap : INT TERM HUP
	rmdir /sys/fs/cgroup/scrotwmos-ct/t1/ct \
	    /sys/fs/cgroup/scrotwmos-ct/t1/run \
	    /sys/fs/cgroup/scrotwmos-ct/t1 2>/dev/null
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

cp "$SWMTOOL" "$W/swmtool" || skip "no copy of swmtool"
timeout 600 unshare --mount --pid --net --fork --mount-proc \
    sh "$0" "$B" inner "$W"
[ -r "$W/res" ] || skip "the namespaces did not run"
. "$W/res"
[ "${MADE:-}" = no ] && skip "no root made of this host's programs"

# start
if [ "${START:-}" = 0 ] && grep -q "^t1: up, pid " "$W/start.out" &&
    [ "${P1UID:-}" = "$RANGE" ] && [ "${P1SECCOMP:-}" = 2 ] &&
    [ "${P1CG:-}" = "0::/scrotwmos-ct/t1/ct" ] &&
    awk '$1 == "t1" && $2 == "up" && $7 == "none" && $8 == "'"$RANGE"'"
    { ok = 1 } END { exit !ok }' "$W/list1.out"; then
	pass "start: up, pid 1 the range's root, seccomp, its cgroup"
else
	cat "$W/start.out" "$W/list1.out"
	fail "start: ${START:-?}, uid ${P1UID:-?}, seccomp ${P1SECCOMP:-?}, ${P1CG:-?}"
fi
# ns
if [ "${ID:-}" = 0 ] && [ "${HOST:-}" = t1 ] && [ "${NET:-}" = "lo " ] &&
    [ "${MARK:-}" = t1-root ]; then
	pass "ns: exec as its root, hostname t1, lo alone, its own /etc"
else
	fail "ns: id ${ID:-?}, host ${HOST:-?}, net ${NET:-?}, ${MARK:-?}"
fi
# lo, ping
if [ $((${LOFLAGS:-0} & 1)) = 1 ] && [ "${PINGG:-}" = "0 65535" ]; then
	pass "net: lo up, ICMP echo sockets open to the range's groups"
else
	fail "net: lo flags ${LOFLAGS:-?}, ping_group_range ${PINGG:-?}"
fi
# caps: CAP_NET_ADMIN (12) and CAP_NET_RAW (13) out of the bounding set
if [ -n "${CAPBND:-}" ] && [ $((0x${CAPBND} & 0x3000)) = 0 ]; then
	pass "caps: no CAP_NET_ADMIN or CAP_NET_RAW in exec's bounding set"
else
	fail "caps: CapBnd ${CAPBND:-?}"
fi
# exec's terminal: a pty of the container's devpts (its first), not the
# caller's
if [ "${EXECTTY:-}" = /dev/pts/0 ]; then
	pass "exec: its own pty, the container's devpts' first"
else
	fail "exec: tty ${EXECTTY:-none}"
fi
# limits
if [ "${MEM:-}" = 268435456 ] && [ "${PIDS:-}" = 64 ]; then
	pass "limits: memory.max and pids.max the YAML's"
else
	fail "limits: memory ${MEM:-?}, pids ${PIDS:-?}"
fi
if [ "${FORKCAP:-}" = yes ]; then
	pass "limits: forks past pids.max refused"
else
	cat "$W/fork.out"
	fail "limits: 80 forks under pids.max 64 not refused"
fi
# service
if grep -q "^run: /etc/runit/runsvdir/default/hello" "$W/sv.out"; then
	pass "service: the root's own runsvdir runs it"
else
	cat "$W/sv.out"
	fail "service: hello not run"
fi
# seccomp
if [ "${MOUNT:-}" != 0 ] && [ "${UNSHARE:-}" != 0 ]; then
	pass "seccomp: a mount and a user namespace refused"
else
	cat "$W/mount.out" "$W/unshare.out"
	fail "seccomp: mount ${MOUNT:-?}, unshare ${UNSHARE:-?}"
fi
# console
if [ "${CON:-}" = 0 ] && grep -q hello "$W/con.out"; then
	pass "console: the service's lines; Ctrl-] leaves"
else
	cat "$W/con.out" "$W/con.err"
	fail "console: ${CON:-?}"
fi
# stop
if [ "${STOP:-}" = 0 ] && grep -qx "t1: down" "$W/stop.out" &&
    awk '$1 == "t1" && $2 == "down" { ok = 1 } END { exit !ok }' \
    "$W/list2.out"; then
	pass "stop: down, list says so"
else
	cat "$W/stop.out" "$W/list2.out"
	fail "stop: ${STOP:-?}"
fi
if [ "${FINISHED:-}" = yes ] && [ "${CTGONE:-}" = yes ]; then
	pass "stop: runit's own, the service's finish run; ct/ removed"
else
	tail -20 "$W/runsvdir.log"
	fail "stop: finish ${FINISHED:-not run}, ct/ ${CTGONE:-left}"
fi
# temp
if [ "${TEMP:-}" = 0 ] && [ "${TEMPW:-}" = 0 ] &&
    [ "${TEMPGONE:-}" = yes ]; then
	pass "temp: a write inside, gone from the root after"
else
	cat "$W/temp.out" "$W/temp2.out" "$W/temp3.out"
	fail "temp: ${TEMP:-?}, write ${TEMPW:-?}, ${TEMPGONE:-kept}"
fi
if [ "${TEMPSV:-}" = gone ]; then
	pass "temp: its service gone after it stops"
else
	fail "temp: ct-t1.temp still linked"
fi
# refused
if [ "${BAD:-}" = 1 ] && grep -q "/sbin/init: a box's init" "$W/bad.out" &&
    [ "${BADNONE:-}" = yes ]; then
	pass "refused: /sbin/init, said, nothing laid"
else
	cat "$W/bad.out"
	fail "refused: ${BAD:-?}"
fi
if [ "${ROOTOWN:-}" = 1 ] && grep -q "not a container's root" \
    "$W/rootown.out"; then
	pass "refused: a root owned by root"
else
	cat "$W/rootown.out"
	fail "refused: rootown ${ROOTOWN:-?}"
fi
# enable, disable
if [ "${ENABLE:-}" = 0 ] && [ "${NODOWN:-}" = yes ] &&
    awk '$1 == "t1" && $5 == "on" { ok = 1 } END { exit !ok }' \
    "$W/list3.out"; then
	pass "enable: no down file, boot on"
else
	cat "$W/enable.out" "$W/list3.out"
	fail "enable: ${ENABLE:-?}"
fi
if [ "${DISABLE:-}" = 0 ] && [ "${DOWN:-}" = yes ]; then
	pass "disable: the down file"
else
	cat "$W/disable.out"
	fail "disable: ${DISABLE:-?}"
fi
tally_done
