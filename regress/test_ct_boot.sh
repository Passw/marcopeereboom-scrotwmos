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
#   relink     enabled, its link stale, a start: no down file left
#   kill       an init that takes no TERM: ct stop's wait runs out, the
#	       run killed, the cgroup's kill ends pid 1; "down, killed",
#	       pid 1 and the cgroup gone
#   create     ct create c1 from an image of 0-up ids (CT_IMAGES): its
#	       root its new range's, the range's subuid and subgid
#	       lines, its YAML the size's, its password root's alone
#   seed       ct start c1: its rc.local, before runsvdir, read the seed
#	       (hostname, user, the user's own key), its service link one
#	       runsvdir saw dangling; its runsv kept; ct stop leaves no
#	       cgroup
#   clone      ct clone c1 c2: a range of its own, its seed's hostname c2
#   rm         ct rm: the root, the YAML, the password and the range's
#	       lines gone; rm -k keeps the root and its range, a second
#	       rm -k refused, a later rm of the name frees both
#   cut        a cut create's .new.<name> and range: create of the name
#	       refused, rm takes both
#
# usage: make check-root, which runs it in runbox (sh test_ct_boot.sh
# <builddir>/regress): never bare, the host's cgroups are not its own

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
# The builddir's swmtool: B is its regress/.
SWMTOOL="$(dirname "$B")/installer/swmtool"
CTUID=64124
RANGE=1073741824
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
	ln -s lib "$_r/usr/lib64"
	for _p in runsvdir runsv sv sh dash sleep cat id hostname ls touch \
	    mount unshare tty; do
		_f=$(command -v "$_p") || return 1
		case $_f in /*) ;; *) return 1 ;; esac
		cp -L "$_f" "$_r/usr/bin/$_p"
		ldd "$_f" 2>/dev/null | awk '/\// { print $(NF - 1) }' |
		    while read -r _l; do
			[ -e "$_r/usr/lib/${_l##*/}" ] ||
			    cp -L "$_l" "$_r/usr/lib/"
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
	chown -hR "${2:-$RANGE}:${2:-$RANGE}" "$_r"
}

# ct create's image: t1's programs, ids 0 up, an rc.local that writes
# what the seed told it where the test reads it.
image_make() {
	root_make "$1" 0 || return 1
	mkdir -p "$1/var"
	_s='"$SWMSEED_DIR"'
	printf '#!/bin/sh\ncat %s/hostname %s/user %s/authorized_keys > %s\n' \
	    "$_s" "$_s" "$_s" /var/seeded > "$1/etc/rc.local"
	chmod 755 "$1/etc/rc.local"
	# Its first boot's: no hello in a created container.
	rm "$1/etc/runit/runsvdir/default/hello"
}

# One result, name='value', its value one line, no quote: res sources it.
res() {
	printf "%s='%s'\n" "$1" "$(printf '%s' "$2" | tr -d "'" | tr '\n' ' ')" \
	    >> "$R"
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
	root_make "$CD/t1" || { res MADE "no"; exit 0; }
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
	res START "$?"
	cp /var/log/ct-t1/current "$W/ctlog1" 2>/dev/null
	P1=$(cat /run/ct/t1/pid 2>/dev/null)
	res P1 "$P1"
	if [ -n "$P1" ]; then
		res P1UID "$(awk '/^Uid:/ { print $2 }' "/proc/$P1/status")"
		res P1SECCOMP "$(awk '/^Seccomp:/ { print $2 }' \
		    "/proc/$P1/status")"
		res P1CG "$(cat "/proc/$P1/cgroup")"
	fi
	"$SWMTOOL" ct list -v > "$W/list1.out" 2>&1

	res ID "$("$SWMTOOL" ct exec t1 id -u 2>&1)"
	res HOST "$("$SWMTOOL" ct exec t1 hostname 2>&1)"
	res NET "$("$SWMTOOL" ct exec t1 ls /sys/class/net 2>&1 |
	    tr '\n' ' ')"
	res MARK "$("$SWMTOOL" ct exec t1 cat /etc/marker 2>&1)"
	res LOFLAGS "$("$SWMTOOL" ct exec t1 cat /sys/class/net/lo/flags 2>&1)"
	res PINGG "$("$SWMTOOL" ct exec t1 cat /proc/sys/net/ipv4/ping_group_range 2>&1 |
	    tr '\t' ' ')"
	res CAPBND "$("$SWMTOOL" ct exec t1 sh -c \
	    'while read k v; do [ "$k" = CapBnd: ] && echo $v; done < /proc/self/status' 2>&1)"
	script -qec "$SWMTOOL ct exec t1 tty" /dev/null > "$W/tty.out" 2>&1
	res EXECTTY "$(tr -d '\r' < "$W/tty.out")"
	res MEM "$(cat $CG/t1/memory.max)"
	res PIDS "$(cat $CG/t1/pids.max)"
	"$SWMTOOL" ct exec t1 sh -c 'i=0; while [ $i -lt 80 ]; do
	    sleep 5 & i=$((i + 1)); done; wait' > "$W/fork.out" 2>&1
	grep -q "fork\|Resource\|again" "$W/fork.out" &&
	    res FORKCAP "yes"
	sleep 2
	"$SWMTOOL" ct exec t1 sv status /etc/runit/runsvdir/default/hello \
	    > "$W/sv.out" 2>&1
	"$SWMTOOL" ct exec t1 mount -t tmpfs tmpfs /tmp > "$W/mount.out" 2>&1
	res MOUNT "$?"
	"$SWMTOOL" ct exec t1 unshare -U true > "$W/unshare.out" 2>&1
	res UNSHARE "$?"

	{ sleep 3; printf '\035'; } | timeout 20 "$SWMTOOL" ct console t1 \
	    > "$W/con.out" 2> "$W/con.err"
	res CON "$?"

	"$SWMTOOL" ct stop t1 > "$W/stop.out" 2>&1
	res STOP "$?"
	[ -e "$W/data/finished" ] && res FINISHED "yes"
	[ -e "$CG/t1" ] || res CTGONE "yes"
	"$SWMTOOL" ct list > "$W/list2.out" 2>&1

	"$SWMTOOL" ct start --temp t1 > "$W/temp.out" 2>&1
	res TEMP "$?"
	"$SWMTOOL" ct exec t1 touch /etc/scratch > "$W/temp2.out" 2>&1
	res TEMPW "$?"
	"$SWMTOOL" ct stop t1 > "$W/temp3.out" 2>&1
	[ -e "$CD/t1/etc/scratch" ] || res TEMPGONE "yes"
	sleep 6
	[ -e /var/service/ct-t1.temp ] || res TEMPSV "gone"

	"$SWMTOOL" ct start bad > "$W/bad.out" 2>&1
	res BAD "$?"
	[ -e /etc/sv/ct-bad ] || res BADNONE "yes"
	"$SWMTOOL" ct start rootown > "$W/rootown.out" 2>&1
	res ROOTOWN "$?"

	"$SWMTOOL" ct enable t1 > "$W/enable.out" 2>&1
	res ENABLE "$?"
	[ -e /etc/sv/ct-t1/down ] || res NODOWN "yes"
	"$SWMTOOL" ct list > "$W/list3.out" 2>&1
	"$SWMTOOL" ct disable t1 > "$W/disable.out" 2>&1
	res DISABLE "$?"
	[ -e /etc/sv/ct-t1/down ] && res DOWN "yes"
	"$SWMTOOL" ct stop t1 > /dev/null 2>&1
	[ -e "$CG/t1" ] || res T1CGEND "gone"

	# An init that takes no TERM: the run's wait runs out and its
	# cgroup.kill ends pid 1; the stop is marked kill.
	cp "$CD/t1.yaml" "$W/t1.yaml"
	cat >> "$CD/t1.yaml" <<-EOF
	init:
	  - /usr/bin/sh
	  - -c
	  - trap '' TERM; while :; do sleep 1; done
	EOF
	"$SWMTOOL" ct start t1 > "$W/kstart.out" 2>&1
	_kp1=$(cat /run/ct/t1/pid 2>/dev/null)
	"$SWMTOOL" ct stop t1 > "$W/kstop.out" 2>&1
	res KSTOP "$?"
	# The run's own deadline kills the cgroup first; list -v says so.
	grep -qx "t1: down" "$W/kstop.out" &&
	    [ "$("$SWMTOOL" ct list -v | awk '$1 == "t1" { print $NF }')" = \
	    kill ] && res KSAID "yes"
	# Gone, or its pid another's, out of t1's cgroup.
	[ -n "$_kp1" ] && { ! kill -0 "$_kp1" 2>/dev/null ||
	    ! grep -q "scrotwmos-ct/t1" "/proc/$_kp1/cgroup" 2>/dev/null; } &&
	    res KP1 "gone"
	[ -e "$CG/t1" ] || res KCG "gone"
	cp "$W/t1.yaml" "$CD/t1.yaml"

	# Enabled, its link made stale (seen dangling by a scan), then a
	# start: the relink leaves no down file, it still starts at boot.
	"$SWMTOOL" ct enable t1 > /dev/null 2>&1
	rm /var/service/ct-t1
	mv /etc/sv/ct-t1 "$W/sv-t1"
	sleep 6
	ln -s /etc/sv/ct-t1 /var/service/ct-t1
	sleep 6
	mv "$W/sv-t1" /etc/sv/ct-t1
	"$SWMTOOL" ct start t1 > "$W/enstart.out" 2>&1
	res ENSTART "$?"
	[ -e /etc/sv/ct-t1/down ] || res ENNODOWN "yes"
	"$SWMTOOL" ct stop t1 > /dev/null 2>&1
	"$SWMTOOL" ct disable t1 > /dev/null 2>&1

	# create, its seed, clone, rm: an image, a size, a user with a key.
	image_make "$CD/images/img-1" || res IMG "no"
	chmod 700 "$CD/images"
	mkdir -p /etc/scrotwmos/ct/recipes/sizes /etc/sv/swm-wl "$W/home/.ssh"
	printf 'memory: 256M\npids: 64\n' > \
	    /etc/scrotwmos/ct/recipes/sizes/tiny.yaml
	printf "SWM_USER='ctuser'\n" > /etc/sv/swm-wl/run
	echo "ctuser:x:64125:64125::$W/home:/bin/sh" >> /etc/passwd
	echo "ssh-ed25519 AAAAtest ctuser@box" > "$W/home/.ssh/id_ed25519.pub"
	chown -R 64125:64125 "$W/home"
	"$SWMTOOL" ct create c1 img-1 tiny > "$W/create.out" 2>&1
	res CREATE "$?"
	res C1OWN "$(stat -c '%u %g' "$CD/c1" 2>&1)"
	res C1SUB "$(grep -c "^ct:$(stat -c %u "$CD/c1" 2>/dev/null):65536$" \
	    /etc/subuid /etc/subgid | tr '\n' ' ')"
	res C1PASS "$(stat -c '%u %a %s' "$CD/c1.pass" 2>&1)"
	res C1YAML "$(grep -c '^memory: 256M$\|^pids: 64$\|^net: none$' \
	    "$CD/c1.yaml" 2>&1)"
	# A link runsvdir saw dangling, a scan past: start takes it again.
	ln -s /etc/sv/ct-c1 /var/service/ct-c1
	sleep 6
	"$SWMTOOL" ct start c1 > "$W/c1start.out" 2>&1
	res C1START "$?"
	_sv1=$(pgrep -fx "runsv ct-c1")
	sleep 6
	[ -n "$_sv1" ] && [ "$(pgrep -fx "runsv ct-c1")" = "$_sv1" ] &&
	    res STALE "taken"
	sleep 1
	res SEEDED "$(cat "$CD/c1/var/seeded" 2>&1)"
	res SEEDOWN "$(stat -c '%u' "$CD/c1/var/seeded" 2>&1)"
	"$SWMTOOL" ct stop c1 > /dev/null 2>&1
	[ -e "$CG/c1" ] || res STOPCG "gone"
	"$SWMTOOL" ct clone c1 c2 > "$W/clone.out" 2>&1
	res CLONE "$?"
	res C2OWN "$(stat -c '%u' "$CD/c2" 2>&1)"
	res C2HOST "$(cat "$CD/c2/etc/swmseed/hostname" 2>&1)"
	_r2=$(stat -c %u "$CD/c2" 2>/dev/null)
	"$SWMTOOL" ct rm c2 > "$W/rm.out" 2>&1
	res RM "$?"
	[ -e "$CD/c2" ] || [ -e "$CD/c2.yaml" ] || [ -e "$CD/c2.pass" ] ||
	    grep -q "^ct:$_r2:" /etc/subuid /etc/subgid || res RMGONE "yes"
	_r1=$(stat -c %u "$CD/c1" 2>/dev/null)
	"$SWMTOOL" ct rm c1 -k > "$W/rmk.out" 2>&1
	res RMK "$?"
	[ -d "$CD/c1" ] && ! [ -e "$CD/c1.yaml" ] &&
	    [ "$(grep -c "^ct:$_r1:65536$" /etc/subuid /etc/subgid |
	    tr '\n' ' ')" = "/etc/subuid:1 /etc/subgid:1 " ] && res RMKKEPT "yes"
	"$SWMTOOL" ct rm -k c1 > "$W/rmk3.out" 2>&1
	res RMKAGAIN "$?"
	[ -d "$CD/c1" ] && grep -q "root already kept" "$W/rmk3.out" &&
	    res RMKAGAINKEPT "yes"
	# A cgroup a crashed finish left; the dir its start made.
	mkdir -p "$CG/c1/ct" "$CG/c1/run" /run/ct/c1
	[ -d "$CG/c1" ] && [ -d /run/ct/c1 ] && res RMRUNWAS "there"
	"$SWMTOOL" ct rm c1 > "$W/rmk2.out" 2>&1
	res RMK2 "$?"
	[ -e "$CG/c1" ] || [ -e /run/ct/c1 ] || res RMRUN "gone"
	# A cut create's: its own directory and range, rm takes both.
	_cut=1074724864
	mkdir -m 700 "$CD/.new.c3" && echo "$_cut" > "$CD/.new.c3/range"
	echo "ct:$_cut:65536" >> /etc/subuid
	echo "ct:$_cut:65536" >> /etc/subgid
	"$SWMTOOL" ct create c3 img-1 tiny > "$W/cut1.out" 2>&1
	res CUTTAKEN "$?"
	"$SWMTOOL" ct rm c3 > "$W/cut2.out" 2>&1
	res CUTRM "$?"
	[ -e "$CD/.new.c3" ] || grep -q "^ct:$_cut:" /etc/subuid /etc/subgid ||
	    res CUTGONE "yes"
	[ -e "$CD/c1" ] || grep -q "^ct:$_r1:" /etc/subuid /etc/subgid ||
	    res RMKGONE "yes"
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=26

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
# runbox's cgroup namespace, its cgroup2 the box's alone; the host's
# scrotwmos-ct, or a live box's, never touched.
if [ "$(readlink /proc/self/ns/cgroup)" = "$(readlink /proc/1/ns/cgroup)" ]; then
	echo "test_ct_boot: not in runbox; run it by make check-root" >&2
	exit 1
fi
for _p in unshare runsvdir runsv sv svlogd newuidmap newgidmap ldd script \
    pgrep; do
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
	cat "$W/start.out" "$W/list1.out" "$W/ctlog1" 2>/dev/null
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
# exec's terminal: a pty of the container's devpts (0 is the console's),
# not the caller's
case ${EXECTTY:-} in /dev/pts/[1-9]*) _ok=1 ;; *) _ok=0 ;; esac
if [ "$_ok" = 1 ]; then
	pass "exec: its own pty, of the container's devpts past the console's"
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
if [ "${FINISHED:-}" = yes ] && [ "${CTGONE:-}" = yes ] &&
    [ "${T1CGEND:-}" = gone ]; then
	pass "stop: runit's own, the service's finish run; its cgroup gone" \
	    "after each stop"
else
	tail -20 "$W/runsvdir.log"
	fail "stop: finish ${FINISHED:-not run}, cgroup ${CTGONE:-left}," \
	    "at the end ${T1CGEND:-left}"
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
# an enabled container's stale link
if [ "${ENSTART:-}" = 0 ] && [ "${ENNODOWN:-}" = yes ]; then
	pass "relink: an enabled container's stale link, started: no down file"
else
	cat "$W/enstart.out"
	fail "relink: start ${ENSTART:-?}, down file ${ENNODOWN:-left}"
fi
# kill
if [ "${KSTOP:-}" = 0 ] && [ "${KSAID:-}" = yes ] && [ "${KP1:-}" = gone ] &&
    [ "${KCG:-}" = gone ]; then
	pass "kill: a TERM-proof init ended by cgroup.kill, marked kill"
else
	cat "$W/kstart.out" "$W/kstop.out"
	fail "kill: ${KSTOP:-?}, said ${KSAID:-no}, pid 1 ${KP1:-left}," \
	    "cgroup ${KCG:-left}"
fi
# create
_s=${C1OWN%% *}
if [ "${CREATE:-}" = 0 ] && [ -n "$_s" ] && [ "$_s" != 0 ] &&
    [ "${C1OWN:-}" = "$_s $_s" ] && [ "$_s" != "$RANGE" ] &&
    [ "${C1SUB:-}" = "/etc/subuid:1 /etc/subgid:1 " ] &&
    [ "${C1PASS:-}" = "0 600 20" ] &&
    [ "${C1YAML:-}" = 3 ]; then
	pass "create: its range's root, lines, YAML, password"
else
	cat "$W/create.out"
	fail "create: ${CREATE:-?}, owner ${C1OWN:-?}, lines ${C1SUB:-?}," \
	    "pass ${C1PASS:-?}, YAML ${C1YAML:-?}"
fi
# seed
if [ "${C1START:-}" = 0 ] && [ "${STOPCG:-}" = gone ] &&
    [ "${STALE:-}" = taken ] &&
    [ "${SEEDED:-}" = "c1ctuserssh-ed25519 AAAAtest ctuser@box" ] &&
    [ "${SEEDOWN:-}" = "$_s" ]; then
	pass "seed: rc.local read it before runsvdir, as the range's root"
else
	cat "$W/c1start.out"
	fail "seed: ${C1START:-?}, stale link ${STALE:-not taken}," \
	    "stop's cgroup ${STOPCG:-left}," \
	    "\"${SEEDED:-}\", owner ${SEEDOWN:-?}"
fi
# clone
if [ "${CLONE:-}" = 0 ] && [ -n "${C2OWN:-}" ] &&
    [ "${C2OWN:-}" != "$_s" ] && [ "${C2HOST:-}" = c2 ]; then
	pass "clone: a range of its own, its seed c2's"
else
	cat "$W/clone.out"
	fail "clone: ${CLONE:-?}, owner ${C2OWN:-?}, hostname ${C2HOST:-?}"
fi
# rm
if [ "${RM:-}" = 0 ] && [ "${RMGONE:-}" = yes ]; then
	pass "rm: root, YAML, password, range's lines gone"
else
	cat "$W/rm.out"
	fail "rm: ${RM:-?}, ${RMGONE:-kept}"
fi
# rm -k, then rm of its root alone
if [ "${RMK:-}" = 0 ] && [ "${RMKKEPT:-}" = yes ] &&
    [ "${RMKAGAIN:-}" = 1 ] && [ "${RMKAGAINKEPT:-}" = yes ] &&
    [ "${RMK2:-}" = 0 ] && [ "${RMKGONE:-}" = yes ] &&
    [ "${RMRUNWAS:-}" = there ] && [ "${RMRUN:-}" = gone ]; then
	pass "rm -k: root and range kept, kept again refused; rm: both, its" \
	    "cgroup and /run/ct dir gone"
else
	cat "$W/rmk.out" "$W/rmk3.out" "$W/rmk2.out"
	fail "rm -k: ${RMK:-?} ${RMKKEPT:-not kept}, rm: ${RMK2:-?}" \
	    "${RMKGONE:-kept}, run ${RMRUNWAS:-not there} ${RMRUN:-left}"
fi
# a cut create
if [ "${CUTTAKEN:-}" = 1 ] && grep -q "a cut create" "$W/cut1.out" &&
    [ "${CUTRM:-}" = 0 ] && [ "${CUTGONE:-}" = yes ]; then
	pass "cut create: its name refused; rm takes its files and range"
else
	cat "$W/cut1.out" "$W/cut2.out"
	fail "cut create: ${CUTTAKEN:-?}, rm ${CUTRM:-?} ${CUTGONE:-kept}"
fi
tally_done
