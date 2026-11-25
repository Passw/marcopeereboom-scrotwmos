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
#   top        ct top: the header, t1's row up with its cgroup's cpu%,
#	       memory and disk rates, "-" for no link; not root, t1 up as
#	       root reads it (its supervise 0755), no "states unread"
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
#   getty      c1 from an image with Void's agetty-console and no link:
#	       create links it; ct console, an Enter: a login prompt
#   run ids    t1 and c1 up at once: each run step its own uid and gid
#	       (-ct-<name> in subuid and subgid), not the ct user's, its
#	       /run/ct dir's owner, 0700; t1, a root from before them, takes
#	       them at its first start; c1's ids read neither t1's pid nor its
#	       dir, their own pid they do; t1 started with newuidmap and
#	       newgidmap a stub: unused, pid 1's maps exactly its range at 0
#   old run    t1's range lines the ct user's, its /run/ct dir the ct
#	       user's with a stale pid: its first start makes the lines -ct's,
#	       said, and empties the dir, its own ids' after
#   mover      ct_pid1_open (test_ct pid1) on a child in a user namespace
#	       in another cgroup, then zz/ct with another uid, another
#	       parent: refused, no map written; all its own: opened
#   clone      ct clone c1 c2: a range of its own, its seed's hostname c2
#   rm         ct rm: the root, the YAML, the password and the range's
#	       lines gone, its run's ids spent (a -spent line over them in
#	       each file); rm -k keeps the root and
#	       its range, a second rm -k refused, a later rm of the name
#	       frees both
#   cut        a cut create's .new.<name> and range: create of the name
#	       refused, rm takes both; one cut past its rename, the wrapper at
#	       its name too: up, rm refused, root and range kept, a create
#	       after it a new range; down, rm takes all of it; one cut before
#	       its rename, its wrapper empty: rm takes it, .new.<name> and
#	       the range, the name made again
#   lock       shadow's lock on /etc/subuid a live pid's: create waits it
#	       out; held past the wait, refused; its pid dead, removed
#   nics       lan0 and vmfull0 bridges of the test's own net: create -n
#	       both -a, its vmfull0 address the one past a VM's (one pool),
#	       lan0's words and resolver in its YAML and root, no DHCP
#	       client; start: eth0 and eth1 the YAML's MACs, the host ends
#	       ports of lan0 and vmfull0, both NICs' addresses, routes and
#	       IPv6 set before init; init and exec without CAP_NET_ADMIN and
#	       CAP_NET_RAW, ip addr add and tc refused; a listener on :80
#	       inside reached from the host on both, its mDNS multicast
#	       heard on lan0, ct top reading its links' rates; stop: the
#	       host ends gone; a run's pairs left whole deleted by the
#	       finish and replaced by a start; clone: refused on lan0, on
#	       vmfull0 new MACs and the next address; a VM made after, named
#	       as a container, skips their MACs and addresses
#   disk       CT_DIR on an XFS of a loop file in $W: without prjquota,
#	       create says quota is off and goes on, the root its id; the
#	       same file system with it, that root's start lays its limit;
#	       a new root's block and inode limits, a write past it refused
#	       (ENOSPC), list -v, clone keeps it, rm and a cut create's rm
#	       clear it, one cut past its rename, up: rm refused, its
#	       limit kept (no mkfs.xfs or loop: skipped)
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

# root_make, image_make, prog_put: the roots and images made here.
. "$(dirname "$0")/ct_root.sh"

# The NICs' image: img-1's, with ip and tc (each refused: no container
# keeps CAP_NET_ADMIN), a listener and netprobe; no DHCP client, no
# rc.local of the NICs': the host sets them before init.
nic_image_make() {
	image_make "$1" || return 1
	# Each a file's path: command -v of a builtin (true, mkdir in some
	# shells) is its name alone, and prog_put copies a file.
	for _p in ip tc cut "$B/bulk_serve" "$B/netprobe"; do
		case $_p in /*) ;; *) _p=$(command -v "$_p") ;; esac
		case $_p in /*) ;; *) return 1 ;; esac
		prog_put "$1" "$_p" || return 1
	done
}

# The console's getty in an image, as Void's runit-void ships it: the
# service agetty-console, its run Void's (the tty its name's tail), and
# no link in the runsvdir: an image older than ct image build's link,
# which create lays.  0, or 1 with no agetty here.
getty_put() {
	_g=$(command -v agetty) || return 1
	prog_put "$1" "$_g" || return 1
	mkdir -p "$1/etc/sv/agetty-console" || return 1
	printf '#!/bin/sh\ntty=${PWD##*-}\nexec agetty -L "$tty" 38400 %s\n' \
	    xterm-256color > "$1/etc/sv/agetty-console/run"
	chmod 755 "$1/etc/sv/agetty-console/run"
	ln -s /run/runit/supervise.agetty-console \
	    "$1/etc/sv/agetty-console/supervise"
}

# -P's image: the NICs' with xbps-install and xbps-query, and a repo of
# its own, /repo, offline: a package, hellop, its runit service
# /etc/sv/hellop (xbps-create, xbps-rindex here), its INSTALL script
# writing its own net namespace to /var/pnet: pid 1's, which ct exec
# joins (pid 1's own link is not to be read: it is not dumpable); and
# the resolver it sees to /var/pres.
pkg_image_make() {
	nic_image_make "$1" || return 1
	for _p in xbps-install xbps-query sed ln readlink; do
		_f=$(command -v "$_p")
		case $_f in /*) ;; *) return 1 ;; esac
		prog_put "$1" "$_f" || return 1
	done
	mkdir -p "$1/repo" "$1/etc/xbps.d" "$1/var/db/xbps" \
	    "$1/var/cache/xbps" "$W/pkg/etc/sv/hellop" || return 1
	printf '#!/bin/sh\nexec sleep 100000\n' > "$W/pkg/etc/sv/hellop/run"
	printf '#!/bin/sh\n[ "$1" = post ] && { %s; %s; }\nexit 0\n' \
	    'readlink /proc/self/ns/net > /var/pnet' \
	    'sed -n p /etc/resolv.conf > /var/pres' > "$W/pkg/INSTALL"
	chmod 755 "$W/pkg/etc/sv/hellop/run" "$W/pkg/INSTALL"
	( cd "$1/repo" && xbps-create -q -A "$(uname -m)" -n hellop-1.0_1 \
	    -s "the -P test's" "$W/pkg" && xbps-rindex -a "$1/repo"/*.xbps ) \
	    > "$W/pkgmake.out" 2>&1 || return 1
	echo "repository=/repo" > "$1/etc/xbps.d/00-repo.conf"
}

# The tools -P's rows need, here and in its image: 0, or 1.
have_xbps() {
	for _p in xbps-create xbps-rindex xbps-install xbps-query readlink; do
		command -v "$_p" > /dev/null 2>&1 || return 1
	done
}

# n1's NICs the host's words: eth0 lan0's, eth1 vmfull0's.  0, or 1.
n1_addr() {
	"$SWMTOOL" ct exec n1 ip -4 -o addr show 2> /dev/null > "$W/n1addr" &&
	    grep -q "eth0 *inet 192\.0\.2\.10/24 " "$W/n1addr" &&
	    grep -q "eth1 *inet 10\.83\.87\.3/24 " "$W/n1addr"
}

# A status file's five cap sets, each with CAP_NET_ADMIN or CAP_NET_RAW
# (bits 12, 13): "clean" when none of them has either, else the sets.
capsets() {
	_n=0 _bad=
	[ -r "$1" ] || { echo 0; return; }
	while read -r _k _v; do
		case $_k in
		CapInh:|CapPrm:|CapEff:|CapBnd:|CapAmb:)
			_n=$((_n + 1))
			[ $((0x$_v & 0x3000)) = 0 ] || _bad="$_bad $_k$_v"
			;;
		esac
	done < "$1"
	[ "$_n" = 5 ] && [ -z "$_bad" ] && echo clean || echo "$_n$_bad"
}

# $2 ... true, tried each 0.2 s, $1 s at most: its last status.
until_ok() {
	_n=$(($1 * 5))
	shift
	while ! "$@"; do
		[ $_n -gt 0 ] || return 1
		_n=$((_n - 1))
		sleep 0.2
	done
}

# No container's veth here.
no_swmc() {
	[ -z "$(ip -o link show | grep ' swmc')" ]
}

# Both ends of each NIC's pair here, as a run gone before its move
# leaves them, named from the MACs in $1 (ct_run.c's names); a port of
# vmfull0 each.  Says the host ends.
stale_pairs() {
	_i=0
	for _m in $1; do
		_x=$(echo "$_m" | cut -d: -f4-6 | tr -d :)
		ip link add "swmc$_x$_i" type veth peer name "swmc${_x}p$_i" &&
		    ip link set "swmc$_x$_i" master vmfull0 &&
		    echo "swmc$_x$_i"
		_i=$((_i + 1))
	done
}

# netprobe's TCP verdict on $1:80, a listener a moment from up: tried
# each 0.2 s, 5 s at most.
probe() {
	_i=0
	while :; do
		_v=$("$B/netprobe" n tcp "$1" 80 2>&1)
		[ "$_v" = "NETPROBE n TCP-OK" ] || [ $_i -ge 25 ] && break
		_i=$((_i + 1))
		sleep 0.2
	done
	printf '%s' "$_v"
}

# ct top on a terminal, its frames as text into $2, each escape gone;
# again, five times at most, till $1's row has its cpu% read (the second
# tick's).  Its exit, its last run's.
E=$(printf '\033')
top_txt() {
	_t=0
	while :; do
		{ sleep 2.5; printf q; sleep 0.5; } |
		    timeout 30 script -qec "$SWMTOOL ct top" /dev/null \
		    > "$2.raw" 2>&1
		_rc=$?
		sed "s/$E\[[0-9;?]*[A-Za-z]/\n/g" "$2.raw" | tr -d '\r' > "$2"
		awk -v n="$1" '$1 == n && $3 ~ /^[0-9]+(\.[0-9])?$/ { ok = 1 }
		    END { exit !ok }' "$2" && break
		_t=$((_t + 1))
		[ $_t -lt 5 ] || break
	done
	return $_rc
}

# The seed's values, one word each and a blank after: a seed file holds
# its value with no newline.
seedv() {
	_d=$1
	shift
	for _f; do
		printf '%s ' "$(cat "$_d/$_f" 2>&1)"
	done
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
	# The test's own subordinate ids, the host's not read: a box's
	# lines (a retired range of a real deny's) would meet the test's.
	: > /etc/subuid
	: > /etc/subgid
	echo "ct:$RANGE:65536" >> /etc/subuid
	echo "ct:$RANGE:65536" >> /etc/subgid
	root_make "$CD/t1" || { res MADE "no"; exit 0; }
	mkdir -p "$W/data"
	chown "$RANGE:$RANGE" "$W/data"
	cat > "$CD/t1.yaml" <<-EOF
	memory: 256M
	pids: 64
	net: none
	bind:
	  - $W/data:/data
	  - /dev/null:/dev/swmtest
	EOF
	printf 'init: /sbin/init\n' > "$CD/bad.yaml"
	mkdir -p "$CD/bad" "$CD/rootown/root" "$CD/grp"
	chown "$RANGE:$RANGE" "$CD/bad"
	chown "$RANGE:100" "$CD/grp"
	printf 'net: none\n' > "$CD/grp.yaml"
	printf 'net: none\n' > "$CD/rootown.yaml"
	PATH=/usr/bin:/usr/sbin:/bin:/sbin runsvdir -P /var/service \
	    > "$W/runsvdir.log" 2>&1 &

	# A run dir of the ct user's from before the run's own ids, a stale
	# pid and file in it: t1's first start empties it, its ids' after.
	mkdir -p /run/ct/t1 && echo 99999 > /run/ct/t1/pid &&
	    : > /run/ct/t1/stale && chown -R "$CTUID:$CTUID" /run/ct/t1 &&
	    chmod 700 /run/ct/t1
	"$SWMTOOL" ct start t1 > "$W/start.out" 2>&1
	res START "$?"
	res T1RUNNEW "$(stat -c %u /run/ct/t1 2>&1) $(cat /run/ct/t1/pid \
	    2>&1) $([ -e /run/ct/t1/stale ] && echo stale || echo gone)"
	# Its range's lines the ct user's from before: now no account's.
	res T1LINES "$(grep -c "^-ct:$RANGE:65536$" /etc/subuid /etc/subgid |
	    tr '\n' ' ')$(grep -c "^ct:$RANGE:" /etc/subuid /etc/subgid |
	    tr '\n' ' ')"
	grep -q "^t1: range $RANGE no account's$" "$W/start.out" &&
	    res T1MOVED "said"
	# t1 laid as the old layout's, its range's at CT_DIR/t1: the start
	# moved it into its wrapper, root's, the range's group, 0710.
	res T1WRAP "$(stat -c '%u %g %a' "$CD/t1" 2>&1) $(stat -c %u \
	    "$CD/t1/root" 2>&1)"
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
	res DEVBIND "$("$SWMTOOL" ct exec t1 sh -c 'test -c /dev/swmtest &&
	    cat /dev/swmtest && echo read' 2>&1)"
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
	# /dev/tty from a terminal's session (script's): with the caller's
	# fds a terminal, its own pty's (opens); with none of them one, a
	# session of its own and no terminal (does not).
	_q="sh -c 'if (exec 3< /dev/tty) 2> /dev/null; then echo TTYOPEN;"
	_q="$_q else echo NOTTY; fi'"
	script -qec "$SWMTOOL ct exec t1 $_q" /dev/null > "$W/ttyc.out" 2>&1
	res TTYCTL "$(tr -d '\r' < "$W/ttyc.out")"
	script -qec "$SWMTOOL ct exec t1 $_q < /dev/null > $W/notty.out 2>&1" \
	    /dev/null > /dev/null 2>&1
	res NOTTY "$(cat "$W/notty.out" 2>&1)"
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
	# exec's joiner, in the container's user namespace as its root and
	# waiting on its command: not dumpable, so its ids' own host user
	# (the range's root) cannot read its environ; a dumpable one's it can.
	"$SWMTOOL" ct exec t1 sleep 3 > /dev/null 2>&1 &
	_ep=$!
	sleep 1
	for _p in $(cat "$CG/t1/ct/cgroup.procs"); do
		case $(tr '\0' ' ' < "/proc/$_p/cmdline" 2>/dev/null) in
		"$SWMTOOL ct exec t1 sleep 3 ")
			setpriv --reuid="$RANGE" --regid="$RANGE" \
			    --clear-groups cat "/proc/$_p/environ" \
			    > /dev/null 2>&1 && res JOINER "read" ||
			    res JOINER "refused" ;;
		esac
	done
	wait "$_ep"

	{ sleep 3; printf '\035'; } | timeout 20 "$SWMTOOL" ct console t1 \
	    > "$W/con.out" 2> "$W/con.err"
	res CON "$?"

	# top: t1's row, its cgroup's numbers; q leaves.  Not root: up.
	"$SWMTOOL" ct exec t1 sh -c 'cat /etc/* > /dev/null 2>&1;
	    dd if=/dev/zero of=/tmp/w bs=64k count=64 2> /dev/null' \
	    > /dev/null 2>&1
	top_txt t1 "$W/top.txt"
	res TOPRC "$?"
	{ sleep 2.5; printf q; sleep 0.5; } |
	    timeout 30 setpriv --reuid=65534 --regid=65534 --clear-groups \
	    script -qec "$SWMTOOL ct top" /dev/null > "$W/topnr.raw" 2>&1
	sed "s/$E\[[0-9;?]*[A-Za-z]/\n/g" "$W/topnr.raw" | tr -d '\r' \
	    > "$W/topnr.txt"

	"$SWMTOOL" ct stop t1 > "$W/stop.out" 2>&1
	res STOP "$?"
	[ -e "$W/data/finished" ] && res FINISHED "yes"
	[ -e "$CG/t1" ] || res CTGONE "yes"
	"$SWMTOOL" ct list > "$W/list2.out" 2>&1

	# A move a crash cut between its renames: the wrapper, its root
	# in it, not at its name.  The next start finishes it.
	mv "$CD/t1" "$CD/.wrap.t1"
	"$SWMTOOL" ct start --temp t1 > "$W/temp.out" 2>&1
	res TEMP "$?"
	[ -d "$CD/t1/root" ] && [ ! -e "$CD/.wrap.t1" ] &&
	    grep -q "cut move's wrapper at name" "$W/temp.out" &&
	    res CUTMOVE "yes"
	"$SWMTOOL" ct exec t1 touch /etc/scratch > "$W/temp2.out" 2>&1
	res TEMPW "$?"
	"$SWMTOOL" ct stop t1 > "$W/temp3.out" 2>&1
	[ -e "$CD/t1/root/etc/scratch" ] || res TEMPGONE "yes"
	sleep 6
	[ -e /var/service/ct-t1.temp ] || res TEMPSV "gone"

	"$SWMTOOL" ct start bad > "$W/bad.out" 2>&1
	res BAD "$?"
	[ -e /etc/sv/ct-bad ] || res BADNONE "yes"
	"$SWMTOOL" ct start rootown > "$W/rootown.out" 2>&1
	res ROOTOWN "$?"
	# An old root its range's uid, another group: not wrapped, refused.
	"$SWMTOOL" ct start grp > "$W/grp.out" 2>&1
	res GRP "$? $(stat -c '%u %g' "$CD/grp" 2>&1)"
	[ -e "$CD/.wrap.grp" ] || res GRPNOWRAP "yes"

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
	    [ "$("$SWMTOOL" ct list -v | awk 'NR == 1 { for (i = 1; i <= NF;
	    i++) if ($i == "stop") c = i } $1 == "t1" { print $c }')" = kill ] &&
	    res KSAID "yes"
	# Gone, or its pid another's, out of t1's cgroup.
	[ -n "$_kp1" ] && { ! kill -0 "$_kp1" 2>/dev/null ||
	    ! grep -q "scrotwmos-ct/t1" "/proc/$_kp1/cgroup" 2>/dev/null; } &&
	    res KP1 "gone"
	[ -e "$CG/t1" ] || res KCG "gone"
	cp "$W/t1.yaml" "$CD/t1.yaml"

	# A bind under /dev whose host side is a directory: start refused.
	sed "s|/dev/null:/dev/swmtest|$W/data:/dev/swmtest|" "$W/t1.yaml" \
	    > "$CD/t1.yaml"
	"$SWMTOOL" ct start t1 > "$W/dstart.out" 2>&1
	res DSTART "$?"
	grep -q "not character device" /var/log/ct-t1/current \
	    "$W/dstart.out" 2>/dev/null && res DSAID "yes"
	"$SWMTOOL" ct stop t1 > /dev/null 2>&1
	cp "$W/t1.yaml" "$CD/t1.yaml"

	# A bind under /dev whose host side is a block device (loop0's
	# numbers, a node of the proof's own): start refused.
	mknod "$W/blk" b 7 0 && chmod 666 "$W/blk"
	sed "s|/dev/null:/dev/swmtest|$W/blk:/dev/swmtest|" "$W/t1.yaml" \
	    > "$CD/t1.yaml"
	: > /var/log/ct-t1/current 2>/dev/null
	"$SWMTOOL" ct start t1 > "$W/bstart.out" 2>&1
	res BSTART "$?"
	grep -q "not character device" /var/log/ct-t1/current \
	    "$W/bstart.out" 2>/dev/null && res BSAID "yes"
	"$SWMTOOL" ct stop t1 > /dev/null 2>&1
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
	getty_put "$CD/images/img-1" || res NOGETTY "yes"
	"$B/test_ct" seal "$CD/images" img-1 || res SEAL1 "no"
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
	res C1OWN "$(stat -c '%u %g' "$CD/c1/root" 2>&1)"
	res C1WRAP "$(stat -c '%u %g %a' "$CD/c1" 2>&1)"
	setpriv --reuid=65534 --regid=65534 --clear-groups ls "$CD/c1/root" \
	    > /dev/null 2>&1 || res C1NOTRAV "yes"
	_r1=$(stat -c %u "$CD/c1/root" 2>/dev/null)
	res C1SUB "$(grep -c "^-ct:$_r1:65536$" /etc/subuid /etc/subgid |
	    tr '\n' ' ')"
	res C1PASS "$(stat -c '%u %a %s' "$CD/c1.pass" 2>&1)"
	res C1YAML "$(grep -c '^memory: 256M$\|^pids: 64$\|^net: none$\|^version: 1$' \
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
	res SEEDED "$(cat "$CD/c1/root/var/seeded" 2>&1)"
	res SEEDOWN "$(stat -c '%u' "$CD/c1/root/var/seeded" 2>&1)"
	# The console's getty: create linked it; an Enter till its login
	# prompt is there, then Ctrl-].
	[ -L "$CD/c1/root/etc/runit/runsvdir/default/agetty-console" ] &&
	    res C1GETTY "linked"
	con_login() {
		printf '\r'
		grep -q 'login:' "$W/con1.out" 2> /dev/null
	}
	{ until_ok 15 con_login; printf '\035'; } |
	    timeout 20 "$SWMTOOL" ct console c1 > "$W/con1.out" 2> "$W/con1.err"
	res C1CON "$?"
	# Each run step its own ids, both up at once: c1's its create's, t1's
	# taken at its first start (a root from before them); neither the ct
	# user's, each its CT_RUN dir's owner.  c1's ids reach none of t1's
	# CT_RUN (its pid, its console's dir); their own they do.
	# t1 with newuidmap and newgidmap a stub that marks its use: root's
	# run maps pid 1 itself, exactly its range at 0.
	printf '#!/bin/sh\n: > %s/nmap.used\nexit 1\n' "$W" > "$W/nmap"
	chmod 755 "$W/nmap"
	_nu=$(command -v newuidmap)
	_ng=$(command -v newgidmap)
	mount --bind "$W/nmap" "$_nu" && mount --bind "$W/nmap" "$_ng"
	"$SWMTOOL" ct start t1 > "$W/ids.out" 2>&1
	res NMSTART "$?"
	umount "$_nu" "$_ng"
	[ -e "$W/nmap.used" ] && res NMUSED "yes"
	_p=$(cat /run/ct/t1/pid 2> /dev/null)
	res T1MAPS "$(cat "/proc/$_p/uid_map" "/proc/$_p/gid_map" 2>&1 |
	    tr -s ' \t\n' '   ' | sed 's/^ //; s/ $//')"
	run_ids() {
		_p=$(cat "/run/ct/$1/pid" 2> /dev/null)
		_r=$(awk '/^PPid:/ { print $2 }' "/proc/$_p/status" \
		    2> /dev/null)
		awk '/^Uid:/ { u = $2 " " $3 } /^Gid:/ { g = $2 }
		    END { print u, g }' "/proc/$_r/status" 2> /dev/null
	}
	_it=$(awk -F: '$1 == "-ct-t1" { print $2 }' /etc/subuid)
	_ic=$(awk -F: '$1 == "-ct-c1" { print $2 }' /etc/subuid)
	res IDST1 "$_it $(awk -F: '$1 == "-ct-t1" { print $2 }' /etc/subgid)"
	res IDSC1 "$_ic $(awk -F: '$1 == "-ct-c1" { print $2 }' /etc/subgid)"
	res RUNT1 "$(run_ids t1)"
	res RUNC1 "$(run_ids c1)"
	res RUNDIRS "$(stat -c '%u %a' /run/ct/t1 /run/ct/c1 2>&1)"
	grep -q "t1: own ids, $_it" "$W/ctlog1" 2> /dev/null &&
	    res T1TAKE "said"
	as_c1() {
		setpriv --reuid="${_ic:-0}" --regid="${_ic:-0}" --clear-groups \
		    "$@" > /dev/null 2>&1
	}
	if [ -n "$_ic" ]; then
		as_c1 cat /run/ct/t1/pid && res XPID "read" ||
		    res XPID "refused"
		as_c1 ls /run/ct/t1 && res XDIR "read" || res XDIR "refused"
		as_c1 cat /run/ct/c1/pid && res OWNPID "read"
	fi
	"$SWMTOOL" ct stop t1 > /dev/null 2>&1
	"$SWMTOOL" ct stop c1 > /dev/null 2>&1
	[ -e "$CG/c1" ] || res STOPCG "gone"
	# The mover's gate (ct_pid1_open) on a process that is no pid 1: in
	# another cgroup, then in zz/ct with another uid, another parent;
	# each refused, no map written.  All its own: opened, the control.
	mkdir -p "$CG/zz/ct"
	res MOVERNEG "$("$B/test_ct" pid1 zz 2> "$W/mover.err")"
	rmdir "$CG/zz/ct" "$CG/zz" 2> /dev/null
	"$SWMTOOL" ct clone c1 c2 > "$W/clone.out" 2>&1
	res CLONE "$?"
	res C2OWN "$(stat -c '%u' "$CD/c2/root" 2>&1)"
	res C2HOST "$(cat "$CD/c2/root/etc/swmseed/hostname" 2>&1)"
	_r2=$(stat -c %u "$CD/c2/root" 2>/dev/null)
	_c2ids=$(grep -c "^-ct-c2:" /etc/subuid /etc/subgid | tr '\n' ' ')
	_c2s=$(awk -F: '$1 == "-ct-c2" { print $2 }' /etc/subuid)
	"$SWMTOOL" ct rm c2 > "$W/rm.out" 2>&1
	res RM "$?"
	[ -e "$CD/c2" ] || [ -e "$CD/c2.yaml" ] || [ -e "$CD/c2.pass" ] ||
	    grep -q "^-ct:$_r2:" /etc/subuid /etc/subgid || res RMGONE "yes"
	# clone made c2's run ids; rm spent them, never given again.
	res C2IDS "$_c2ids$(grep -c "^-ct-c2:" /etc/subuid /etc/subgid |
	    tr '\n' ' ')"
	# A -spent line over its old start, in each file.
	res C2SPENT "$(for _f in /etc/subuid /etc/subgid; do
	    awk -F: -v s="${_c2s:-0}" '$1 == "-spent" && s + 0 >= $2 + 0 &&
	    s + 0 < $2 + $3 { n++ } END { printf "%d ", n }' "$_f"; done)"
	_r1=$(stat -c %u "$CD/c1/root" 2>/dev/null)
	"$SWMTOOL" ct rm c1 -k > "$W/rmk.out" 2>&1
	res RMK "$?"
	[ -d "$CD/c1" ] && ! [ -e "$CD/c1.yaml" ] &&
	    [ "$(grep -c "^-ct:$_r1:65536$" /etc/subuid /etc/subgid |
	    tr '\n' ' ')" = "/etc/subuid:1 /etc/subgid:1 " ] && res RMKKEPT "yes"
	"$SWMTOOL" ct rm -k c1 > "$W/rmk3.out" 2>&1
	res RMKAGAIN "$?"
	[ -d "$CD/c1" ] && grep -q "root already kept" "$W/rmk3.out" &&
	    res RMKAGAINKEPT "yes"
	# A cgroup a crashed finish left; the dir its start made.
	mkdir -p "$CG/c1/ct" "$CG/c1/run" /run/ct/c1
	[ -d "$CG/c1" ] && [ -d /run/ct/c1 ] && res RMRUNWAS "there"
	# A process in its cgroup still: rm keeps its root and range.
	sleep 60 &
	_sp=$!
	echo "$_sp" > "$CG/c1/ct/cgroup.procs"
	"$SWMTOOL" ct rm c1 > "$W/rmbusy.out" 2>&1
	res RMBUSY "$?"
	[ -d "$CD/c1/root" ] && grep -q "^-ct:$_r1:" /etc/subuid &&
	    res RMBUSYKEPT "yes"
	kill "$_sp"
	wait "$_sp" 2> /dev/null
	"$SWMTOOL" ct rm c1 > "$W/rmk2.out" 2>&1
	res RMK2 "$?"
	[ -e "$CG/c1" ] || [ -e /run/ct/c1 ] || res RMRUN "gone"
	# A cut create's: its own directory and range, rm takes both.
	_cut=1074724864
	mkdir -m 700 "$CD/.new.c3" && echo "$_cut" > "$CD/.new.c3/range"
	echo "-ct:$_cut:65536" >> /etc/subuid
	echo "-ct:$_cut:65536" >> /etc/subgid
	"$SWMTOOL" ct create c3 img-1 tiny > "$W/cut1.out" 2>&1
	res CUTTAKEN "$?"
	"$SWMTOOL" ct rm c3 > "$W/cut2.out" 2>&1
	res CUTRM "$?"
	[ -e "$CD/.new.c3" ] || grep -q "^-ct:$_cut:" /etc/subuid /etc/subgid ||
	    res CUTGONE "yes"
	# One cut past its rename: the wrapper at its name, its .new.c5
	# left.  Up: rm refused, root and range kept, a create after it a
	# range of its own.  Down: rm takes all of it.
	"$SWMTOOL" ct create c5 img-1 tiny > "$W/cut3.out" 2>&1
	_r5=$(stat -c %u "$CD/c5/root" 2>/dev/null)
	mkdir -m 700 "$CD/.new.c5" && echo "${_r5:-0}" > "$CD/.new.c5/range"
	"$SWMTOOL" ct start c5 > "$W/cut4.out" 2>&1
	"$SWMTOOL" ct rm c5 > "$W/cut5.out" 2>&1
	res CUTUPRM "$?"
	[ -d "$CD/c5/root" ] && [ "$(grep -c "^-ct:$_r5:65536$" /etc/subuid \
	    /etc/subgid | tr '\n' ' ')" = "/etc/subuid:1 /etc/subgid:1 " ] &&
	    res CUTUPKEPT "yes"
	"$SWMTOOL" ct create c6 img-1 tiny > "$W/cut6.out" 2>&1
	_r6=$(stat -c %u "$CD/c6/root" 2>/dev/null)
	[ -n "$_r6" ] && [ "$_r6" != "${_r5:-}" ] && res CUTNEWRANGE "yes"
	"$SWMTOOL" ct stop c5 > /dev/null 2>&1
	"$SWMTOOL" ct rm c5 > "$W/cut7.out" 2>&1
	res CUTDOWNRM "$?"
	[ -e "$CD/c5" ] || [ -e "$CD/.new.c5" ] ||
	    grep -q "^-ct:$_r5:" /etc/subuid /etc/subgid || res CUTALL "gone"
	"$SWMTOOL" ct rm c6 > /dev/null 2>&1
	# One cut before its root's rename: its wrapper empty, the root in
	# .new.c7 still.  rm takes the wrapper, .new.c7 and the range; the
	# name made again after.
	"$SWMTOOL" ct create c7 img-1 tiny > "$W/cut8.out" 2>&1
	_r7=$(stat -c %u "$CD/c7/root" 2>/dev/null)
	mkdir -m 700 "$CD/.new.c7" && echo "${_r7:-0}" > "$CD/.new.c7/range" &&
	    mv "$CD/c7/root" "$CD/.new.c7/root" &&
	    find "$CD/c7" -mindepth 1 -delete &&
	    rm -f "$CD/c7.yaml" "$CD/c7.pass"
	"$SWMTOOL" ct rm c7 > "$W/cut9.out" 2>&1
	res CUTEMPTYRM "$?"
	[ -e "$CD/c7" ] || [ -e "$CD/.new.c7" ] ||
	    grep -q "^-ct:$_r7:" /etc/subuid /etc/subgid || res CUTEMPTY "gone"
	"$SWMTOOL" ct create c7 img-1 tiny > "$W/cut10.out" 2>&1
	res CUTEMPTYNEW "$?"
	"$SWMTOOL" ct rm c7 > /dev/null 2>&1
	[ -e "$CD/c1" ] || grep -q "^-ct:$_r1:" /etc/subuid /etc/subgid ||
	    res RMKGONE "yes"
	# shadow's lock on /etc/subuid, a live pid's: create waits it out;
	# held past the wait, refused; its pid dead, the lock removed.
	sleep 60 &
	_lh=$!
	echo "$_lh" > /etc/subuid.lock
	"$SWMTOOL" ct create c4 img-1 tiny > "$W/lk1.out" 2>&1 &
	_lc=$!
	# Polled till the create waits: its pid's file beside the lock.
	until_ok 5 sh -c 'ls /etc/subuid.[0-9]* > /dev/null 2>&1'
	rm -f /etc/subuid.lock
	wait "$_lc"
	res LKWAIT "$?"
	"$SWMTOOL" ct rm c4 > /dev/null 2>&1
	echo "$_lh" > /etc/subuid.lock
	"$SWMTOOL" ct create c4 img-1 tiny > "$W/lk2.out" 2>&1
	res LKHELD "$?"
	[ -e "$CD/c4" ] && res LKMADE "yes"
	kill "$_lh"
	wait "$_lh" 2> /dev/null
	"$SWMTOOL" ct create c4 img-1 tiny > "$W/lk3.out" 2>&1
	res LKSTALE "$?"
	[ -e /etc/subuid.lock ] && res LKLEFT "yes"
	"$SWMTOOL" ct rm c4 > /dev/null 2>&1

	# NICs: lan0 and vmfull0 of this net namespace's own, a VM's address
	# on vmfull0 taken: the container's the next, one pool.
	ip link add lan0 type bridge && ip link set lan0 up &&
	    ip addr add 192.0.2.1/24 dev lan0
	ip link add vmfull0 type bridge && ip link set vmfull0 up &&
	    ip addr add 10.83.87.1/24 dev vmfull0
	mkdir -p /var/lib/scrotwmos/vm
	printf 'nic: vmfull0,mac=52:54:00:ff:00:02,addr=10.83.87.2\n' \
	    > /var/lib/scrotwmos/vm/v1.yaml
	nic_image_make "$CD/images/img-2" || res NICIMG "no"
	"$B/test_ct" seal "$CD/images" img-2 || res SEAL2 "no"
	# create and clone of a guest on vmfull0 send vmnat its HUP (its
	# service's control, 'h'), so it pins the new guest: in a mount
	# namespace of their own, a FIFO there the service's control.
	hupped() {
		unshare --mount sh -c 'mount -t tmpfs t /var/service &&
		    mkdir -p /var/service/vmnat/supervise &&
		    mkfifo /var/service/vmnat/supervise/control &&
		    { timeout 20 head -c 1 \
		    /var/service/vmnat/supervise/control > "$1" & } &&
		    sleep 0.2 && shift && "$@"; _r=$?; wait; exit $_r' sh "$@"
	}
	hupped "$W/hup1" "$SWMTOOL" ct create n1 img-2 tiny -n lan0,vmfull0 \
	    -a "192.0.2.10/24 via 192.0.2.1 dns 192.0.2.53" \
	    > "$W/n1create.out" 2>&1
	res N1CREATE "$?"
	res N1HUP "$(cat "$W/hup1" 2> /dev/null)"
	res N1NAT "$(sed -n 's/^vmfull0: //p' "$CD/n1.yaml" 2>&1)"
	res N1LANKEY "$(sed -n 's/^lan0: "*\([^"]*\)"*$/\1/p' "$CD/n1.yaml" \
	    2>&1)"
	_n1macs=$(sed -n 's/^  - \(52:54:00:.*\)/\1/p' "$CD/n1.yaml" |
	    tr '\n' ' ')
	res N1MACS "$_n1macs"
	res N1RESOLV "$(cat "$CD/n1/root/etc/resolv.conf" 2>&1)"
	# No DHCP client on, no NIC words in its seed: the host's.
	[ -e "$CD/n1/root/etc/runit/runsvdir/default/dhcpcd" ] ||
	    [ -e "$CD/n1/root/etc/swmseed/nat_addr" ] || res N1NODHCP "yes"
	"$SWMTOOL" ct start n1 > "$W/n1start.out" 2>&1
	res N1START "$?"
	# The host's words on both NICs, set before init: no wait for them.
	n1_addr && res N1ADDR "yes"
	# lan0's default route first, vmfull0's after it (metric 2000).
	"$SWMTOOL" ct exec n1 ip -4 route show default > "$W/n1route" 2>&1
	grep -q '^default via 192\.0\.2\.1 dev eth0 *$' "$W/n1route" &&
	    grep -q '^default via 10\.83\.87\.1 dev eth1 metric 2000 *$' \
	    "$W/n1route" && res N1ROUTE "yes"
	res N1V6 "$("$SWMTOOL" ct exec n1 cat \
	    /proc/sys/net/ipv6/conf/eth0/accept_ra \
	    /proc/sys/net/ipv6/conf/eth0/disable_ipv6 \
	    /proc/sys/net/ipv6/conf/eth1/disable_ipv6 2>&1 | tr '\n' ' ')"
	# No CAP_NET_ADMIN, no CAP_NET_RAW (bits 12, 13) in any of the five
	# sets of pid 1's, init's or exec's.
	_p1=$(cat /run/ct/n1/pid 2>/dev/null)
	_in=$(pgrep -P "$_p1" 2>/dev/null | head -1)
	res N1P1CAPS "$(capsets "/proc/$_p1/status")"
	res N1INITCAPS "$(capsets "/proc/$_in/status")"
	"$SWMTOOL" ct exec n1 cat /proc/self/status > "$W/n1exst" 2>&1
	res N1EXECCAPS "$(capsets "$W/n1exst")"
	"$SWMTOOL" ct exec n1 ip addr add 192.0.2.99/24 dev eth0 \
	    > "$W/n1ipadd.out" 2>&1
	res N1IPADD "$? $(grep -c 'Operation not permitted' "$W/n1ipadd.out")"
	"$SWMTOOL" ct exec n1 tc qdisc add dev eth0 root pfifo \
	    > "$W/n1tc.out" 2>&1
	res N1TC "$? $(grep -c 'Operation not permitted' "$W/n1tc.out")"
	# No raw or packet socket, no AF_ALG or AF_VSOCK, no net sysctl.
	res N1SOCKS "$(for _k in raw packet alg vsock; do "$SWMTOOL" ct exec \
	    n1 netprobe "$_k" sock "$_k" 2>&1; done | tr '\n' ' ')"
	"$SWMTOOL" ct exec n1 sh -c 'echo 1 > /proc/sys/net/ipv4/ip_forward' \
	    > "$W/n1sysctl.out" 2>&1
	res N1SYSCTL "$? $(grep -c 'Permission denied\|not permitted' \
	    "$W/n1sysctl.out")"
	# The old tables' write: the filter's EPERM, a high word on its
	# level and name too (and the kernel's, no CAP_NET_ADMIN).
	res N1XT "$("$SWMTOOL" ct exec n1 netprobe n xt 2>&1) $("$SWMTOOL" \
	    ct exec n1 netprobe n xthi 2>&1)"
	res N1ETH "$("$SWMTOOL" ct exec n1 cat /sys/class/net/eth0/address \
	    /sys/class/net/eth1/address 2>&1 | tr '\n' ' ')"
	_pl=$(ip -o link show master lan0 | grep -c ' swmc')
	_pv=$(ip -o link show master vmfull0 | grep -c ' swmc')
	res N1PORTS "$_pl $_pv"
	"$SWMTOOL" ct exec n1 sh -c 'bulk_serve 0.0.0.0 80 5 30 \
	    > /dev/null 2>&1 &' > "$W/n1serve.out" 2>&1
	res N1REACH "$(probe 10.83.87.3)"
	res N1REACHLAN "$(probe 192.0.2.10)"
	# mDNS: the container's multicast to 224.0.0.251:5353 on lan0, a peer
	# here joined on lan0's address.
	"$B/netprobe" m mrecv 224.0.0.251 5353 192.0.2.1 8 \
	    > "$W/mrecv.out" 2>&1 &
	_mr=$!
	until_ok 5 grep -q joined "$W/mrecv.out"
	"$SWMTOOL" ct exec n1 netprobe m msend 224.0.0.251 5353 \
	    > "$W/msend.out" 2>&1
	wait "$_mr"
	res N1MDNS "$(grep -h -o 'M[A-Z]*-[A-Z]*' "$W/msend.out" \
	    "$W/mrecv.out" | tr '\n' ' ')"
	# top: n1's links' rates, traffic on them as it reads
	( _i=0; while [ $_i -lt 40 ]; do "$B/netprobe" n tcp 10.83.87.3 80 \
	    > /dev/null 2>&1; _i=$((_i + 1)); sleep 0.2; done ) &
	_tp=$!
	top_txt n1 "$W/topn1.txt"
	kill "$_tp" 2> /dev/null
	wait "$_tp" 2> /dev/null
	_h=$(ip -o link show master vmfull0 |
	    sed -n 's/^[0-9]*: \(swmc[^@:]*\).*/\1/p')
	"$SWMTOOL" ct stop n1 > "$W/n1stop.out" 2>&1
	res N1STOP "$?"
	until_ok 5 no_swmc
	[ -n "$_h" ] && ! ip link show "$_h" > /dev/null 2>&1 && no_swmc &&
	    res N1GONE "yes"
	# A run gone before its move leaves both ends here: the finish
	# deletes them, and the next start replaces a pair it finds.
	stale_pairs "$_n1macs" > /dev/null
	"$SWMTOOL" ct finish n1 > "$W/n1finish.out" 2>&1
	res N1FINISH "$?"
	until_ok 5 no_swmc && res N1STALE "gone"
	stale_pairs "$_n1macs" > /dev/null
	"$SWMTOOL" ct start n1 > "$W/n1start2.out" 2>&1
	res N1RESTART "$?"
	"$SWMTOOL" ct stop n1 > /dev/null 2>&1
	until_ok 5 no_swmc && res N1RESTOP "gone"
	# n1 on lan0: no clone, its address n1's.  A clone of n4, on vmfull0
	# alone: its NICs its own, new MACs, vmfull0's next address.
	"$SWMTOOL" ct clone n1 n9 > "$W/n9clone.out" 2>&1
	res N9CLONE "$?"
	"$SWMTOOL" ct create n4 img-2 tiny -n vmfull0 > "$W/n4create.out" 2>&1
	res N4CREATE "$?"
	# A new one is born with its mark.  A root made before: no mark,
	# dhcpcd linked on in its runsvdir.  Its first start takes the link
	# away, said, lays the mark, and it comes up; a link laid after that
	# is the container's, kept at the next start.
	[ -f "$CD/n4/hostnics" ] && res N4BORN "marked"
	rm -f "$CD/n4/hostnics"
	ln -s /etc/sv/dhcpcd "$CD/n4/root/etc/runit/runsvdir/default/dhcpcd"
	"$SWMTOOL" ct start n4 > "$W/n4start.out" 2>&1
	res N4START "$?"
	grep -qx "n4: dhcpcd off: host sets NICs" \
	    "$W/n4start.out" &&
	    [ ! -e "$CD/n4/root/etc/runit/runsvdir/default/dhcpcd" ] &&
	    [ ! -L "$CD/n4/root/etc/runit/runsvdir/default/dhcpcd" ] &&
	    [ -f "$CD/n4/hostnics" ] && res N4OLD "off"
	"$SWMTOOL" ct stop n4 > /dev/null 2>&1
	ln -s /etc/sv/dhcpcd "$CD/n4/root/etc/runit/runsvdir/default/dhcpcd"
	"$SWMTOOL" ct start n4 > "$W/n4start2.out" 2>&1
	[ -L "$CD/n4/root/etc/runit/runsvdir/default/dhcpcd" ] &&
	    ! grep -q "dhcpcd off" "$W/n4start2.out" && res N4KEEP "kept"
	"$SWMTOOL" ct stop n4 > /dev/null 2>&1
	rm -f "$CD/n4/root/etc/runit/runsvdir/default/dhcpcd"
	res N4MACS "$(sed -n 's/^\(mac: \|  - \)\(52:54:00:.*\)/\2/p' \
	    "$CD/n4.yaml" | tr '\n' ' ')"
	hupped "$W/hup2" "$SWMTOOL" ct clone n4 n2 > "$W/n2clone.out" 2>&1
	res N2CLONE "$?"
	res N2HUP "$(cat "$W/hup2" 2> /dev/null)"
	res N2NAT "$(sed -n 's/^vmfull0: //p' "$CD/n2.yaml" 2>&1)"
	res N2MACS "$(sed -n 's/^\(mac: \|  - \)\(52:54:00:.*\)/\2/p' \
	    "$CD/n2.yaml" | tr '\n' ' ')"
	# A VM made after, named as a container: the containers' MACs and
	# vmfull0 addresses skipped, one pool.  No vm user: the VM's ids its
	# own.
	mkdir -p /var/lib/scrotwmos/vm/images \
	    /etc/scrotwmos/vm/recipes/sizes
	qemu-img create -q -f qcow2 /var/lib/scrotwmos/vm/images/vimg.qcow2 \
	    16M
	printf 'seed: 2\n' > /var/lib/scrotwmos/vm/images/vimg.yaml
	printf 'smp: 1\nm: 64M\ndisk: 1G\n' > \
	    /etc/scrotwmos/vm/recipes/sizes/tiny.yaml
	"$SWMTOOL" vm create n1 vimg tiny -n vmfull0 > "$W/v2.out" 2>&1
	res V2CREATE "$?"
	res V2NAT "$(sed -n 's/^  - vmfull0,.*,addr=//p' \
	    /var/lib/scrotwmos/vm/n1.yaml)"
	res V2MAC "$(sed -n 's/.*mac=\(52:54:00:[0-9a-f:]*\).*/\1/p' \
	    /var/lib/scrotwmos/vm/n1.yaml)"

	# lan0: dhcp: the host's DHCP client (its keeper, the run's ids' with
	# CAP_NET_ADMIN alone; its engine its own uid) on the container's
	# eth0 in its net namespace, -n lan0,vmfull0: eth1 vmfull0's.  A server on
	# lan0 (dhcp_serve, a 6 s lease, gone after 14 s): the lease's
	# address, route and resolver (bound over the root's, read-only, the
	# root not written), a renewal, then the lease lost: its address
	# gone, the resolver emptied.  The container still no CAP_NET_ADMIN
	# or CAP_NET_RAW.  Stopped: no keeper, no engine.  Again: a lease
	# again.  A hostile server: no address, the keeper whole.  A clone.
	ip addr add 10.9.0.1/24 dev lan0
	"$SWMTOOL" ct create d1 img-2 tiny -n lan0,vmfull0 -a dhcp \
	    > "$W/d1create.out" 2>&1
	res D1CREATE "$?"
	res D1KEY "$(sed -n 's/^lan0: //p' "$CD/d1.yaml" 2>&1)"
	_dres=$(cat "$CD/d1/root/etc/resolv.conf" 2>&1)
	"$B/dhcp_serve" lan0 ok 6 14 > "$W/dserve.out" 2>&1 &
	_ds=$!
	"$SWMTOOL" ct start d1 > "$W/d1start.out" 2>&1
	res D1START "$?"
	# d1's lan0 column in ct list -v, read by its header.
	d1_lan0() {
		"$SWMTOOL" ct list -v | awk 'NR == 1 { for (i = 1; i <= NF;
		    i++) h[$i] = i } $1 == "d1" { print $h["lan0"] }'
	}
	d1_leased() {
		"$SWMTOOL" ct exec d1 ip -4 -o addr show eth0 2>/dev/null |
		    grep -q ' 10\.9\.0\.50/24 '
	}
	until_ok 15 d1_leased && res D1ADDR "yes"
	"$SWMTOOL" ct exec d1 ip -4 route show default > "$W/d1route" 2>&1
	grep -q '^default via 10\.9\.0\.1 dev eth0' "$W/d1route" &&
	    res D1ROUTE "yes"
	"$SWMTOOL" ct exec d1 ip -4 -o addr show eth1 2>/dev/null |
	    grep -q ' 10\.83\.87\.[0-9]*/24 ' && res D1NAT "yes"
	res D1RESOLV "$("$SWMTOOL" ct exec d1 cat /etc/resolv.conf 2>&1 |
	    grep -m1 nameserver)"
	[ "$(cat "$CD/d1/root/etc/resolv.conf" 2>&1)" = "$_dres" ] &&
	    res D1ROOTRES "kept"
	# The container's root writes no resolver of its own over the bind.
	"$SWMTOOL" ct exec d1 sh -c 'echo nameserver 192.0.2.66 > \
	    /etc/resolv.conf' > /dev/null 2>&1 || res D1RESRO "refused"
	grep -q 192.0.2.66 "$CD/d1/resolv.conf" && res D1RESRO "written"
	res D1LIST "$(d1_lan0)"
	# The keeper: the run's child but pid 1, the run's own ids (d1's
	# line, -ct-d1), CapEff and CapBnd CAP_NET_ADMIN alone; its engine its
	# child, neither root nor the run's.
	res D1RUNUID "$(awk -F: '$1 == "-ct-d1" { print $2 }' /etc/subuid)"
	_p1=$(cat /run/ct/d1/pid 2> /dev/null)
	_rn=$(awk '/^PPid:/ { print $2 }' "/proc/$_p1/status" 2> /dev/null)
	_kp=
	for _c in $(pgrep -P "$_rn" 2> /dev/null); do
		[ "$_c" = "$_p1" ] || _kp=$_c
	done
	res D1KEEPER "$(awk '/^Uid:/ { u = $2 } /^CapEff:/ { e = $2 }
	    /^CapBnd:/ { b = $2 } END { print u, e, b }' \
	    "/proc/$_kp/status" 2> /dev/null)"
	_ep=$(pgrep -P "$_kp" 2> /dev/null | head -1)
	res D1ENGINE "$(awk '/^Uid:/ { print $2 }' "/proc/$_ep/status" \
	    2> /dev/null)"
	res D1KCG "$(cat "/proc/$_kp/cgroup" "/proc/$_ep/cgroup" 2> /dev/null |
	    tr '\n' ' ')"
	_ip=$(pgrep -P "$_p1" 2> /dev/null | head -1)
	res D1INITCAPS "$(capsets "/proc/$_ip/status")"
	# A renewal: a REQUEST with the lease's address as ciaddr.
	d1_renewed() {
		grep -q 'REQUEST.*ciaddr 10\.9\.0\.50' "$W/dserve.out"
	}
	until_ok 12 d1_renewed && res D1RENEW "yes"
	# The server gone: the lease runs out, the keeper takes it off.
	d1_lost() {
		! d1_leased && ! "$SWMTOOL" ct exec d1 grep -q nameserver \
		    /etc/resolv.conf 2>/dev/null
	}
	wait "$_ds"
	until_ok 30 d1_lost && res D1LOST "yes"
	res D1LISTLOST "$(d1_lan0)"
	# The engine stopped (SIGSTOP): it reads no hang-up, so only the
	# keeper cgroup's kill ends it.
	kill -STOP "$_ep" 2> /dev/null
	"$SWMTOOL" ct stop d1 > /dev/null 2>&1
	# Stopped: no keeper, no engine, no keeper cgroup, no lease word.
	! kill -0 "$_kp" 2> /dev/null && ! kill -0 "$_ep" 2> /dev/null &&
	    [ -z "$(pgrep -U 499999 2> /dev/null)" ] &&
	    [ ! -e "$CG/d1/keeper" ] && [ ! -e /run/ct/d1/lease ] &&
	    res D1GONE "yes"
	# Again: a second start, a lease again.
	"$B/dhcp_serve" lan0 ok 30 20 > "$W/dserve2.out" 2>&1 &
	_ds=$!
	"$SWMTOOL" ct start d1 > "$W/d1start2.out" 2>&1
	until_ok 15 d1_leased && res D1AGAIN "yes"
	# Its engine killed: the keeper ends (it starts no other), the run
	# reaps it, says so, and list -v says dead.
	_p1=$(cat /run/ct/d1/pid 2> /dev/null)
	_rn=$(awk '/^PPid:/ { print $2 }' "/proc/$_p1/status" 2> /dev/null)
	for _c in $(pgrep -P "$_rn" 2> /dev/null); do
		[ "$_c" = "$_p1" ] || kill -9 $(pgrep -P "$_c") 2> /dev/null
	done
	d1_dead() {
		[ "$(d1_lan0)" = dead ] &&
		    grep -q "keeper ended" /var/log/ct-d1/current
	}
	until_ok 10 d1_dead && res D1DEAD "yes"
	"$SWMTOOL" ct stop d1 > /dev/null 2>&1
	kill "$_ds" 2> /dev/null
	wait "$_ds" 2> /dev/null
	# A hostile server (its router off the subnet): the lease refused,
	# no address, the keeper whole and the list not dead.
	"$B/dhcp_serve" lan0 badrouter 6 20 > "$W/dserve3.out" 2>&1 &
	_ds=$!
	"$SWMTOOL" ct start d1 > "$W/d1start3.out" 2>&1
	d1_refused() {
		grep -q 'refused' /var/log/ct-d1/current 2> /dev/null
	}
	until_ok 15 d1_refused && res D1REFUSED "yes"
	sleep 2
	_p1=$(cat /run/ct/d1/pid 2> /dev/null)
	_rn=$(awk '/^PPid:/ { print $2 }' "/proc/$_p1/status" 2> /dev/null)
	_kp=
	for _c in $(pgrep -P "$_rn" 2> /dev/null); do
		[ "$_c" = "$_p1" ] || _kp=$_c
	done
	[ -n "$_kp" ] && kill -0 "$_kp" 2> /dev/null && ! d1_leased &&
	    [ "$(d1_lan0)" = - ] &&
	    res D1HOSTILE "whole"
	# A lease file that does not parse as addr/bits: list says -.
	echo '10.9.0.99/99 x' > /run/ct/d1/lease
	[ "$(d1_lan0)" = - ] && res D1JUNK "-"
	"$SWMTOOL" ct stop d1 > /dev/null 2>&1
	kill "$_ds" 2> /dev/null
	wait "$_ds" 2> /dev/null
	# A lease in vmfull0's subnet: the keeper's rule refuses it, as
	# lan0's static key's.
	"$B/dhcp_serve" lan0 natnet 6 20 > "$W/dserve4.out" 2>&1 &
	_ds=$!
	"$SWMTOOL" ct start d1 > "$W/d1start4.out" 2>&1
	d1_natnet() {
		grep -q "not the bridges' block" /var/log/ct-d1/current \
		    2> /dev/null
	}
	until_ok 15 d1_natnet && sleep 2 &&
	    "$SWMTOOL" ct exec d1 ip -o link show eth0 > "$W/d1nat" 2>&1 &&
	    "$SWMTOOL" ct exec d1 ip -4 -o addr show eth0 >> "$W/d1nat" \
	    2>&1 && ! grep -q ' 10\.83\.87\.50/' "$W/d1nat" &&
	    res D1NATNET "refused"
	"$SWMTOOL" ct stop d1 > /dev/null 2>&1
	kill "$_ds" 2> /dev/null
	wait "$_ds" 2> /dev/null
	# A clone: lan0: dhcp too, a MAC of its own.
	"$SWMTOOL" ct clone d1 d2 > "$W/d2clone.out" 2>&1
	res D2CLONE "$?"
	res D2KEY "$(sed -n 's/^lan0: //p' "$CD/d2.yaml" 2>&1)"
	_m='s/^  - \(52:54:00:.*\)/\1/p'
	[ "$(sed -n "$_m" "$CD/d1.yaml" | head -1)" != \
	    "$(sed -n "$_m" "$CD/d2.yaml" | head -1)" ] &&
	    res D2MAC "own"
	"$SWMTOOL" ct rm d2 > /dev/null 2>&1
	"$SWMTOOL" ct rm d1 > /dev/null 2>&1
	ip addr del 10.9.0.1/24 dev lan0

	# -P on vmfull0, offline: the package from the image's own repo, its
	# service on; the run -P started stopped (its log's down, its pid
	# gone); no mark left.  Then a start: pid 1 in a net namespace of
	# its own, eth0 there, the gateway its resolver.  A stale mark, a
	# crash's: the next start ignores it, said, and takes it away.
	if ! have_xbps; then
		res PSKIP "yes"
		exit 0
	fi
	pkg_image_make "$CD/images/img-3" || res PKGIMG "no"
	"$B/test_ct" seal "$CD/images" img-3 || res SEAL3 "no"
	# The host's resolver a link to a real file, as systemd-resolved
	# lays it: -P's run follows it (the proof's /etc an overlay).
	mv /etc/resolv.conf "$W/resolv.host" 2> /dev/null
	mkdir -p /run/systemd/resolve
	echo "nameserver 192.0.2.53" > /run/systemd/resolve/stub-resolv.conf
	ln -s ../run/systemd/resolve/stub-resolv.conf /etc/resolv.conf
	"$SWMTOOL" ct create p3 img-3 tiny -n vmfull0 -P hellop \
	    > "$W/p3create.out" 2>&1
	res P3CREATE "$?"
	rm -f /etc/resolv.conf
	[ -e "$W/resolv.host" ] && mv "$W/resolv.host" /etc/resolv.conf
	res P3PRES "$(cat "$CD/p3/root/var/pres" 2>&1)"
	# -P's run on the host's network: its pid 1's net namespace, the
	# INSTALL script's, the proof's; no stale mark said.
	[ "$(cat "$CD/p3/root/var/pnet" 2>&1)" = \
	    "$(readlink /proc/self/ns/net)" ] && res P3HOSTNS "yes"
	grep -q "stale -P mark" /var/log/ct-p3/current 2> /dev/null ||
	    res P3NOSTALE "yes"
	grep -qx "service hellop: on" "$W/p3create.out" && res P3SVC "on"
	_pp=$(sed -n 's/^p3: up, pid \([0-9]*\)$/\1/p' "$W/p3create.out")
	[ -n "$_pp" ] && ! kill -0 "$_pp" 2> /dev/null && res P3RUNGONE "yes"
	grep -q "p3: down" /var/log/ct-p3/current 2> /dev/null &&
	    res P3LOGDOWN "yes"
	[ -e "$CD/p3.pkgnet" ] || res P3MARK "gone"
	[ -L "$CD/p3/root/etc/runit/runsvdir/default/hellop" ] && res P3LINK "yes"
	res P3RESOLV "$(cat "$CD/p3/root/etc/resolv.conf" 2>&1)"
	"$SWMTOOL" ct start p3 > "$W/p3start.out" 2>&1
	res P3START "$?"
	_p1=$(cat /run/ct/p3/pid 2> /dev/null)
	[ -n "$_p1" ] && [ "$(readlink "/proc/$_p1/ns/net")" != \
	    "$(readlink /proc/self/ns/net)" ] && res P3NETNS "own"
	res P3ETH0 "$("$SWMTOOL" ct exec p3 cat /sys/class/net/eth0/address \
	    2>&1)"
	"$SWMTOOL" ct stop p3 > /dev/null 2>&1
	# The stale mark: a pid and start no process has.
	printf '1 1\n' > "$CD/p3.pkgnet" && chmod 600 "$CD/p3.pkgnet"
	_l=$(wc -l < /var/log/ct-p3/current 2> /dev/null || echo 0)
	"$SWMTOOL" ct start p3 > /dev/null 2>&1
	_p1=$(cat /run/ct/p3/pid 2> /dev/null)
	[ -n "$_p1" ] && [ "$(readlink "/proc/$_p1/ns/net")" != \
	    "$(readlink /proc/self/ns/net)" ] && res P3STALENS "own"
	[ -e "$CD/p3.pkgnet" ] || res P3STALEGONE "yes"
	tail -n +$((_l + 1)) /var/log/ct-p3/current 2> /dev/null |
	    grep -q "stale -P mark" && res P3STALESAID "yes"
	"$SWMTOOL" ct stop p3 > /dev/null 2>&1

	# The image's sum, sealed as a build seals it (each image above).
	# img-u, img-1's copy with none: create refused, said how.  img-s,
	# img-1's copy sealed: create takes it, check ok, list yes; a file
	# changed, or an owner: refused, bad; back, ok.
	cp -a "$CD/images/img-1" "$CD/images/img-u"
	"$SWMTOOL" ct create cu img-u tiny > "$W/sum0.out" 2>&1
	res SUMNONE "$? $(grep -c "img-u: no sum" "$W/sum0.out")"
	[ -e "$CD/cu.yaml" ] || [ -e "$CD/cu" ] || res SUMNONEMADE "no"
	cp -a "$CD/images/img-1" "$CD/images/img-s"
	"$B/test_ct" seal "$CD/images" img-s || res SEALS "no"
	"$SWMTOOL" ct image check img-s > "$W/sum1.out" 2>&1
	res SUMOK "$? $(cat "$W/sum1.out")"
	res SUMLIST "$("$SWMTOOL" ct image list | awk 'NR == 1 {
	    for (i = 1; i <= NF; i++) h[$i] = i }
	    $1 == "img-u" || $1 == "img-s" { printf "%s=%s ", $1, $h["sum"] }')"
	"$SWMTOOL" ct create cs1 img-s tiny > "$W/sum2.out" 2>&1
	res SUMCREATE "$?"
	"$SWMTOOL" ct rm cs1 > /dev/null 2>&1
	echo x >> "$CD/images/img-s/etc/rc.local"
	"$SWMTOOL" ct create cs2 img-s tiny > "$W/sum3.out" 2>&1
	res SUMREFUSE "$?"
	grep -q "img-s: tree is not sum's" "$W/sum3.out" &&
	    res SUMREFUSESAID "said"
	[ -e "$CD/cs2.yaml" ] || [ -e "$CD/cs2" ] || [ -e "$CD/.new.cs2" ] ||
	    res SUMNOTMADE "yes"
	"$SWMTOOL" ct image check img-s > "$W/sum4.out" 2>&1
	res SUMBAD "$? $(cat "$W/sum4.out")"
	sed -i '$d' "$CD/images/img-s/etc/rc.local"
	"$SWMTOOL" ct image check img-s > /dev/null 2>&1
	res SUMBACK "$?"
	chown 1:1 "$CD/images/img-s/etc/rc.local"
	"$SWMTOOL" ct image check img-s > "$W/sum5.out" 2>&1
	res SUMOWNER "$? $(cat "$W/sum5.out")"
	"$SWMTOOL" ct image rm img-s > /dev/null 2>&1
	[ -e "$CD/images/img-s.sha256" ] || res SUMRM "gone"

	# disk: CT_DIR on an XFS of the test's own, a loop file in $W, in
	# this mount namespace.  Without prjquota: create says quota is
	# off and goes on, its root its id all the same.  Then the same
	# file system mounted with it (the next boot's): q0 has no limit
	# till its start lays it; a new one's laid at create (blocks and
	# inodes), a write past it refused (XFS says ENOSPC for a
	# project's limit), list -v says it, clone keeps it, rm and a cut
	# create's rm clear it.
	if command -v mkfs.xfs > /dev/null 2>&1 &&
	    truncate -s 1G "$W/q.img" && mkfs.xfs -q -f "$W/q.img" &&
	    mount -o loop "$W/q.img" "$CD"; then
		chmod 755 "$CD" && mkdir -p "$CD/images" &&
		    image_make "$CD/images/img-q" &&
		    "$B/test_ct" seal "$CD/images" img-q &&
		    chmod 700 "$CD/images" || res QIMG "no"
		"$SWMTOOL" ct create q0 img-q tiny -n none -d 256M \
		    > "$W/q0.out" 2>&1
		res QOFF "$? $(grep -cx 'disk quota: off until reboot' \
		    "$W/q0.out")"
		_s=$(stat -c %u "$CD/q0/root" 2>/dev/null)
		_p0=$((${_s:-0} / 65536))
		res QOFFPRJ "$("$B/test_ct" prj "$CD/q0/root") $_p0 \
		    $(cat "$CD/q0/disk" 2>&1)"
		umount "$CD"
		mount -o loop,prjquota "$W/q.img" "$CD" || res QIMG "no"
		res QRELAY0 "$("$B/test_ct" quota "$CD" "$_p0" | cut -d' ' -f2)"
		"$SWMTOOL" ct start q0 > "$W/q0start.out" 2>&1
		res QRELAY "$? $("$B/test_ct" quota "$CD" "$_p0" |
		    cut -d' ' -f2)"
		"$SWMTOOL" ct stop q0 > /dev/null 2>&1
		"$SWMTOOL" ct create q1 img-q tiny -n none -d 256M \
		    > "$W/q1.out" 2>&1
		res QON "$? $(grep -c 'disk quota' "$W/q1.out")"
		_s=$(stat -c %u "$CD/q1/root" 2>/dev/null)
		_p=$((${_s:-0} / 65536))
		res QPRJ "$("$B/test_ct" prj "$CD/q1/root") $_p"
		res QLIM "$("$B/test_ct" quota "$CD" "$_p" | cut -d' ' -f2-3)"
		setpriv --reuid="${_s:-1}" --regid="${_s:-1}" --clear-groups \
		    dd if=/dev/zero of="$CD/q1/root/big" bs=1M count=300 \
		    > "$W/qdd.out" 2>&1
		res QDD "$? $(grep -c 'No space left on device' "$W/qdd.out") \
		    $(stat -c %s "$CD/q1/root/big" 2>&1)"
		rm -f "$CD/q1/root/big"
		res QLIST "$("$SWMTOOL" ct list -v | awk 'NR == 1 {
		    for (i = 1; i <= NF; i++) h[$i] = i }
		    $1 == "q1" { print $h["disk"] }')"
		"$SWMTOOL" ct clone q1 q2 > "$W/q2.out" 2>&1
		_s2=$(stat -c %u "$CD/q2/root" 2>/dev/null)
		_p2=$((${_s2:-0} / 65536))
		res QCLONE "$? $(cat "$CD/q2/disk" 2>&1) \
		    $("$B/test_ct" prj "$CD/q2/root") $_p2 \
		    $("$B/test_ct" quota "$CD" "$_p2" | cut -d' ' -f2)"
		"$SWMTOOL" ct rm q2 > "$W/q2rm.out" 2>&1
		res QRM "$? $("$B/test_ct" quota "$CD" "$_p2")"
		# A cut create: its directory, its range, its id and limit.
		_cq=1076887552
		mkdir -m 700 "$CD/.new.q9" && echo "$_cq" > "$CD/.new.q9/range"
		echo "-ct:$_cq:65536" >> /etc/subuid
		echo "-ct:$_cq:65536" >> /etc/subgid
		"$B/test_ct" quota "$CD/.new.q9" $((_cq / 65536)) 1048576 \
		    > /dev/null
		res QCUT0 "$("$B/test_ct" quota "$CD" $((_cq / 65536)) |
		    cut -d' ' -f2)"
		"$SWMTOOL" ct rm q9 > "$W/q9rm.out" 2>&1
		res QCUT "$? $("$B/test_ct" quota "$CD" $((_cq / 65536)))"
		# q1 cut past its rename, its .new.q1 left, up: rm refused,
		# its limit kept.
		"$SWMTOOL" ct start q1 > /dev/null 2>&1
		mkdir -m 700 "$CD/.new.q1" && echo "${_s:-0}" > "$CD/.new.q1/range"
		"$SWMTOOL" ct rm q1 > "$W/q1rm.out" 2>&1
		res QCUTUP "$? $("$B/test_ct" quota "$CD" "$_p" | cut -d' ' -f2)"
		"$SWMTOOL" ct stop q1 > /dev/null 2>&1
		"$SWMTOOL" ct rm q1 > /dev/null 2>&1
		"$SWMTOOL" ct rm q0 > /dev/null 2>&1
		umount "$CD"
	else
		res QSKIP "no XFS of a loop file here"
	fi
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=82

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
# runbox's cgroup namespace, its cgroup2 the box's alone; the host's
# scrotwmos-ct, or a live box's, never touched.
if [ "$(readlink /proc/self/ns/cgroup)" = "$(readlink /proc/1/ns/cgroup)" ]; then
	echo "test_ct_boot: not in runbox; run it by make check-root" >&2
	exit 1
fi
for _p in unshare runsvdir runsv sv svlogd newuidmap newgidmap ldd script \
    setpriv pgrep ip tc; do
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
    awk 'NR == 1 { for (i = 1; i <= NF; i++) h[$i] = i }
    $1 == "t1" && $2 == "up" && $h["net"] == "none" &&
    $h["range"] == "'"$RANGE"'" { ok = 1 } END { exit !ok }' \
    "$W/list1.out"; then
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
if [ "${JOINER:-}" = refused ]; then
	pass "exec: its joiner not dumpable, its environ not its uid's to read"
else
	fail "exec: joiner's environ ${JOINER:-not found}"
fi
if [ "${TTYCTL:-}" = TTYOPEN ] && [ "${NOTTY:-}" = NOTTY ]; then
	pass "exec: no terminal of the caller's when none of its fds is one"
else
	fail "exec: /dev/tty with a pty ${TTYCTL:-?}, without ${NOTTY:-?}"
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
# top
if [ "${TOPRC:-}" = 0 ] && grep -qx \
    'name  *state  *cpu%  *mem  *read/s  *write/s  *rx/s  *tx/s  *uptime' \
    "$W/top.txt" &&
    awk '$1 == "t1" && $2 == "up" && $3 ~ /^[0-9]+(\.[0-9])?$/ &&
    $4 ~ /^[0-9.]+[BKMG]$/ && $5 ~ /^[0-9.]+[BKMG]$/ &&
    $6 ~ /^[0-9.]+[BKMG]$/ && $7 == "-" && $8 == "-" &&
    $9 ~ /^[0-9]+[smhd]/ { ok = 1 } END { exit !ok }' "$W/top.txt"; then
	pass "top: t1 up, its cgroup's cpu%, memory, disk rates; no link -"
else
	grep -v '^$' "$W/top.txt" | tail -6
	fail "top: ${TOPRC:-?}, no row of t1's numbers"
fi
if awk '$1 == "t1" && $2 == "up" { a = 1 } /states unread/ { b = 1 }
    END { exit !(a && !b) }' "$W/topnr.txt"; then
	pass "top, not root: t1 up, as root reads it"
else
	grep -v '^$' "$W/topnr.txt" | tail -4
	fail "top, not root: t1 not up"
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
if [ "${GRP:-}" = "1 $RANGE 100" ] && [ "${GRPNOWRAP:-}" = yes ] &&
    grep -q "not container's root" "$W/grp.out"; then
	pass "refused: an old root of another group, not wrapped"
else
	cat "$W/grp.out"
	fail "refused: grp ${GRP:-?}, wrapper ${GRPNOWRAP:-made}"
fi
if [ "${CUTMOVE:-}" = yes ]; then
	pass "wrapper: a move a crash cut, finished at the next start"
else
	cat "$W/temp.out"
	fail "wrapper: a cut move ${CUTMOVE:-not finished}"
fi
if [ "${ROOTOWN:-}" = 1 ] && grep -q "not container's root" \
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
# a device bound under /dev
if [ "${DEVBIND:-}" = read ]; then
	pass "bind: the host's /dev/null at /dev/swmtest, a device, read"
else
	fail "bind: /dev/swmtest ${DEVBIND:-?}"
fi
if [ "${DSTART:-}" != 0 ] && [ "${DSAID:-}" = yes ]; then
	pass "bind: a directory under /dev refused at start, said"
else
	cat "$W/dstart.out"
	fail "bind: a directory at /dev/swmtest: start ${DSTART:-?}, said" \
	    "${DSAID:-no}"
fi
if [ "${BSTART:-}" != 0 ] && [ "${BSAID:-}" = yes ]; then
	pass "bind: a block device under /dev refused at start, said"
else
	cat "$W/bstart.out"
	fail "bind: a block device at /dev/swmtest: start ${BSTART:-?}," \
	    "said ${BSAID:-no}"
fi
# create
_s=${C1OWN%% *}
if [ "${CREATE:-}" = 0 ] && [ -n "$_s" ] && [ "$_s" != 0 ] &&
    [ "${C1OWN:-}" = "$_s $_s" ] && [ "$_s" != "$RANGE" ] &&
    [ "${C1SUB:-}" = "/etc/subuid:1 /etc/subgid:1 " ] &&
    [ "${C1PASS:-}" = "0 600 20" ] &&
    [ "${C1YAML:-}" = 4 ]; then
	pass "create: its range's root, lines, YAML (version 1), password"
else
	cat "$W/create.out"
	fail "create: ${CREATE:-?}, owner ${C1OWN:-?}, lines ${C1SUB:-?}," \
	    "pass ${C1PASS:-?}, YAML ${C1YAML:-?}"
fi
if [ "${T1WRAP:-}" = "0 $RANGE 710 $RANGE" ] &&
    [ "${C1WRAP:-}" = "0 $_s 710" ] && [ "${C1NOTRAV:-}" = yes ]; then
	pass "wrapper: a root in root's 0710 wrapper, the range's group; the" \
	    "old layout moved at start; no other host user reaches it"
else
	fail "wrapper: t1 ${T1WRAP:-?}, c1 ${C1WRAP:-?}, traversed" \
	    "${C1NOTRAV:-by a host user}"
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
# the console's getty
if [ "${NOGETTY:-}" = yes ]; then
	skip_note "console getty: no agetty here" 1
elif [ "${C1GETTY:-}" = linked ] && [ "${C1CON:-}" = 0 ] &&
    grep -q "login:" "$W/con1.out"; then
	pass "console getty: an older image's linked at create; a login prompt"
else
	cat "$W/con1.out" "$W/con1.err"
	fail "console getty: link ${C1GETTY:-none}, console ${C1CON:-?}"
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
_l="/etc/subuid:1 /etc/subgid:1"
if [ "${RM:-}" = 0 ] && [ "${RMGONE:-}" = yes ] &&
    [ "${C2IDS:-}" = "$_l /etc/subuid:0 /etc/subgid:0 " ] &&
    [ "${C2SPENT:-}" = "1 1 " ]; then
	pass "rm: root, YAML, password, range's lines gone, its run's ids spent"
else
	cat "$W/rm.out"
	fail "rm: ${RM:-?}, ${RMGONE:-kept}, run ids ${C2IDS:-?}, spent" \
	    "lines over them ${C2SPENT:-?}"
fi
# each run step its own ids
_t=${IDST1%% *}
_c=${IDSC1%% *}
if [ -n "$_t" ] && [ -n "$_c" ] && [ "$_t" != "$_c" ] &&
    [ "${IDST1:-}" = "$_t $_t" ] && [ "${IDSC1:-}" = "$_c $_c" ] &&
    [ "$_t" != "$CTUID" ] && [ "$_c" != "$CTUID" ] &&
    [ "${RUNT1:-}" = "$_t $_t $_t" ] && [ "${RUNC1:-}" = "$_c $_c $_c" ] &&
    [ "${RUNDIRS:-}" = "$_t 700 $_c 700" ] && [ "${T1TAKE:-}" = said ] &&
    [ "${XPID:-}" = refused ] && [ "${XDIR:-}" = refused ] &&
    [ "${OWNPID:-}" = read ] && [ "${NMSTART:-}" = 0 ] &&
    [ -z "${NMUSED:-}" ] &&
    [ "${T1MAPS:-}" = "0 $RANGE 65536 0 $RANGE 65536" ]; then
	pass "run ids: two runs up, each its own uid and gid, not the ct" \
	    "user's; an old root takes them at start; one's ids read none of" \
	    "the other's /run/ct; pid 1 mapped exactly its range with no" \
	    "newuidmap"
else
	cat "$W/ids.out"
	fail "run ids: t1 ${IDST1:-?} run ${RUNT1:-?}, c1 ${IDSC1:-?} run" \
	    "${RUNC1:-?}, dirs ${RUNDIRS:-?}, taken ${T1TAKE:-unsaid}, t1's" \
	    "pid ${XPID:-?}, dir ${XDIR:-?}, own ${OWNPID:-unread}, start" \
	    "${NMSTART:-?}, newuidmap ${NMUSED:-unused}, maps ${T1MAPS:-?}"
fi
# an old run's range and run dir moved at its first start
_ml="/etc/subuid:1 /etc/subgid:1 /etc/subuid:0 /etc/subgid:0 "
if [ "${T1LINES:-}" = "$_ml" ] && [ "${T1MOVED:-}" = said ] &&
    [ -n "$_t" ] && [ "${T1RUNNEW:-}" = "$_t ${P1:-?} gone" ]; then
	pass "old run: its range's ct lines no account's, said; its ct" \
	    "user's run dir emptied, its own ids'"
else
	cat "$W/start.out"
	fail "old run: lines ${T1LINES:-?}, said ${T1MOVED:-no}, run dir" \
	    "${T1RUNNEW:-?}"
fi
# the mover's gate: no map for a process that is no pid 1
_mn="cgroup refused uid refused parent refused right opened maps none"
if [ "${MOVERNEG:-}" = "$_mn" ]; then
	pass "mover: another cgroup, uid or parent refused, no map written;" \
	    "pid 1's own opened"
else
	fail "mover: ${MOVERNEG:-?}"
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
if [ "${RMBUSY:-}" = 1 ] && [ "${RMBUSYKEPT:-}" = yes ]; then
	pass "rm: a process in its cgroup still: root and range kept"
else
	cat "$W/rmbusy.out"
	fail "rm: busy ${RMBUSY:-?}, kept ${RMBUSYKEPT:-no}"
fi
# a cut create
if [ "${CUTTAKEN:-}" = 1 ] && grep -q "cut create" "$W/cut1.out" &&
    [ "${CUTRM:-}" = 0 ] && [ "${CUTGONE:-}" = yes ]; then
	pass "cut create: its name refused; rm takes its files and range"
else
	cat "$W/cut1.out" "$W/cut2.out"
	fail "cut create: ${CUTTAKEN:-?}, rm ${CUTRM:-?} ${CUTGONE:-kept}"
fi
# a cut create past its rename
if [ "${CUTUPRM:-0}" != 0 ] && [ "${CUTUPKEPT:-}" = yes ] &&
    [ "${CUTNEWRANGE:-}" = yes ] && [ "${CUTDOWNRM:-}" = 0 ] &&
    [ "${CUTALL:-}" = gone ]; then
	pass "cut create past its rename: up, rm keeps root and range," \
	    "a create after it a new range; down, rm takes all"
else
	cat "$W/cut3.out" "$W/cut4.out" "$W/cut5.out" "$W/cut6.out" \
	    "$W/cut7.out"
	fail "cut past rename: up rm ${CUTUPRM:-?} ${CUTUPKEPT:-taken}," \
	    "new range ${CUTNEWRANGE:-no}, down rm ${CUTDOWNRM:-?}" \
	    "${CUTALL:-kept}"
fi
# a cut create before its root's rename
if [ "${CUTEMPTYRM:-}" = 0 ] && [ "${CUTEMPTY:-}" = gone ] &&
    [ "${CUTEMPTYNEW:-}" = 0 ]; then
	pass "cut create before its rename: rm takes its empty wrapper," \
	    ".new.<name> and range; the name made again"
else
	cat "$W/cut8.out" "$W/cut9.out" "$W/cut10.out"
	fail "cut before rename: rm ${CUTEMPTYRM:-?} ${CUTEMPTY:-kept}," \
	    "create again ${CUTEMPTYNEW:-?}"
fi
# shadow's lock
if [ "${LKWAIT:-}" = 0 ] && [ "${LKHELD:-0}" != 0 ] &&
    [ -z "${LKMADE:-}" ] && grep -q "held by another" "$W/lk2.out" &&
    [ "${LKSTALE:-}" = 0 ] && [ -z "${LKLEFT:-}" ]; then
	pass "lock: a live holder's waited out; held past the wait," \
	    "refused; a dead pid's removed"
else
	cat "$W/lk1.out" "$W/lk2.out" "$W/lk3.out"
	fail "lock: waited ${LKWAIT:-?}, held ${LKHELD:-?}" \
	    "${LKMADE:-not made}, stale ${LKSTALE:-?} ${LKLEFT:-removed}"
fi
# nics: vmnat told
[ "${N1HUP:-}" = h ] && [ "${N2HUP:-}" = h ] &&
    pass "nics: create and clone on vmfull0 send vmnat its HUP" ||
    fail "nics: HUP create '${N1HUP:-}', clone '${N2HUP:-}'"
# nics: create
set -- ${N1MACS:-}
if [ "${N1CREATE:-}" = 0 ] && [ "${N1NAT:-}" = 10.83.87.3 ] && [ $# = 2 ] &&
    [ "$1" != "$2" ] &&
    [ "${N1LANKEY:-}" = "192.0.2.10/24 via 192.0.2.1 dns 192.0.2.53" ] &&
    [ "${N1RESOLV:-}" = "nameserver 192.0.2.53" ] &&
    [ "${N1NODHCP:-}" = yes ]; then
	pass "nics: create -n lan0,vmfull0 -a, a MAC each, vmfull0's next address" \
	    "past a VM's, lan0's words and resolver, no DHCP client"
else
	cat "$W/n1create.out"
	fail "nics: create ${N1CREATE:-?}, address ${N1NAT:-?}, MACs" \
	    "${N1MACS:-?}, lan0 ${N1LANKEY:-?}, resolv ${N1RESOLV:-?}," \
	    "no dhcp ${N1NODHCP:-no}"
fi
# nics: start
if [ "${N1XT:-}" = "NETPROBE n XT-OK NETPROBE n XTHI-OK" ]; then
	pass "nics: the old tables' writes refused, a high word too"
else
	fail "nics: setsockopt ${N1XT:-?}"
fi
if [ "${NICIMG:-}" != no ] && [ "${N1START:-}" = 0 ] &&
    [ "${N1ETH:-}" = "${N1MACS:-x}" ] &&
    [ "${N1PORTS:-}" = "1 1" ] && [ "${N1ADDR:-}" = yes ] &&
    [ "${N1ROUTE:-}" = yes ] &&
    [ "${N1V6:-}" = "1 0 1 " ]; then
	pass "nics: eth0 and eth1 the YAML's MACs, the host ends ports of" \
	    "lan0 and vmfull0; their addresses, routes and IPv6 the host's"
else
	cat "$W/n1start.out" "$W/n1addr" "$W/n1route" 2> /dev/null
	fail "nics: image ${NICIMG:-made}, start ${N1START:-?}, eth" \
	    "${N1ETH:-?}, ports ${N1PORTS:-?}, addresses ${N1ADDR:-no}," \
	    "routes ${N1ROUTE:-no}, v6 ${N1V6:-?}"
fi
# nics: no CAP_NET_ADMIN or CAP_NET_RAW (bits 12, 13), so no address,
# qdisc, raw or packet socket, or net sysctl of its own; no AF_ALG or
# AF_VSOCK socket
if [ "${N1P1CAPS:-}" = clean ] && [ "${N1INITCAPS:-}" = clean ] &&
    [ "${N1EXECCAPS:-}" = clean ]; then
	pass "nics: pid 1, init and exec without CAP_NET_ADMIN and" \
	    "CAP_NET_RAW in all five cap sets"
else
	fail "nics: caps pid 1 ${N1P1CAPS:-?}, init ${N1INITCAPS:-?}, exec" \
	    "${N1EXECCAPS:-?}"
fi
case ${N1IPADD:-} in 0*) _ia=no ;; *" 1") _ia=yes ;; *) _ia=no ;; esac
case ${N1TC:-} in 0*) _tc=no ;; *" 1") _tc=yes ;; *) _tc=no ;; esac
if [ $_ia = yes ] && [ $_tc = yes ] &&
    [ "${N1SOCKS:-}" = "NETPROBE raw SOCK-OK NETPROBE packet SOCK-OK NETPROBE alg SOCK-OK NETPROBE vsock SOCK-OK " ] &&
    [ "${N1SYSCTL:-}" != "${N1SYSCTL#[1-9]}" ] &&
    [ "${N1SYSCTL##* }" = 1 ]; then
	pass "nics: ip addr add, tc, a raw and a packet socket and a net" \
	    "sysctl not permitted; AF_ALG and AF_VSOCK refused"
else
	cat "$W/n1ipadd.out" "$W/n1tc.out" "$W/n1sysctl.out"
	fail "nics: ip addr add ${N1IPADD:-?}, tc ${N1TC:-?}, sockets" \
	    "${N1SOCKS:-?}, sysctl ${N1SYSCTL:-?}"
fi
# nics: reach, mDNS
if [ "${N1REACH:-}" = "NETPROBE n TCP-OK" ] &&
    [ "${N1REACHLAN:-}" = "NETPROBE n TCP-OK" ]; then
	pass "nics: its root's listener on :80 reached from the host on" \
	    "vmfull0 and lan0"
else
	cat "$W/n1serve.out"
	fail "nics: vmfull0 ${N1REACH:-?}, lan0 ${N1REACHLAN:-?}"
fi
if [ "${N1MDNS:-}" = "MSEND-OK MRECV-OK " ]; then
	pass "nics: mDNS, its multicast to 224.0.0.251:5353 heard on lan0"
else
	cat "$W/msend.out" "$W/mrecv.out"
	fail "nics: mDNS ${N1MDNS:-?}"
fi
# nics: a run's leftovers
if [ "${N1FINISH:-}" = 0 ] &&
    [ "${N1STALE:-}" = gone ] && [ "${N1RESTART:-}" = 0 ] &&
    [ "${N1RESTOP:-}" = gone ]; then
	pass "nics: pairs a run left whole deleted by the finish, replaced" \
	    "by a start"
else
	cat "$W/n1finish.out" "$W/n1start2.out"
	fail "nics: finish ${N1FINISH:-?} ${N1STALE:-left}, start" \
	    "${N1RESTART:-?} ${N1RESTOP:-left}"
fi
# nics: a VM after
set -- ${N1MACS:-} ${N2MACS:-} ${N4MACS:-}
_seen=no
for _m; do [ "$_m" = "${V2MAC:-x}" ] && _seen=yes; done
if [ "${V2CREATE:-}" = 0 ] && [ "${V2NAT:-}" = 10.83.87.6 ] &&
    [ -n "${V2MAC:-}" ] && [ $_seen = no ]; then
	pass "nics: a VM made after skips the containers' MACs and" \
	    "addresses"
else
	cat "$W/v2.out"
	fail "nics: vm create ${V2CREATE:-?}, address ${V2NAT:-?}, MAC" \
	    "${V2MAC:-?} (the containers' ${N1MACS:-} ${N2MACS:-})"
fi
# nics: top
if awk '$1 == "n1" && $2 == "up" && $7 ~ /^[0-9.]+[BKMG]$/ &&
    $8 ~ /^[0-9.]+[BKMG]$/ { ok = 1 } END { exit !ok }' \
    "$W/topn1.txt" 2> /dev/null; then
	pass "nics: top, n1's links' rx/s and tx/s read"
else
	grep -a '^n1 ' "$W/topn1.txt" 2> /dev/null | tail -3
	fail "nics: top, no rx/s and tx/s of n1's"
fi
# lan0: dhcp
if [ "${D1CREATE:-}" = 0 ] && [ "${D1KEY:-}" = dhcp ] &&
    [ "${D1START:-}" = 0 ] && [ "${D1ADDR:-}" = yes ] &&
    [ "${D1ROUTE:-}" = yes ] && [ "${D1NAT:-}" = yes ] &&
    [ "${D1RESOLV:-}" = "nameserver 10.9.0.53" ] &&
    [ "${D1ROOTRES:-}" = kept ] && [ "${D1RESRO:-}" = refused ] &&
    [ "${D1LIST:-}" = 10.9.0.50/24 ]; then
	pass "lan0 dhcp: -n lan0,vmfull0, the host's client leases eth0 its address," \
	    "route and resolver, read-only, the root not written; list -v"
else
	cat "$W/d1create.out" "$W/d1start.out" "$W/d1route" 2> /dev/null
	tail -5 /var/log/ct-d1/current 2> /dev/null
	fail "lan0 dhcp: create ${D1CREATE:-?} ${D1KEY:-?}, start" \
	    "${D1START:-?}, address ${D1ADDR:-no}, route ${D1ROUTE:-no}," \
	    "eth1 ${D1NAT:-no}, ${D1RESOLV:-?}, root ${D1ROOTRES:-written}," \
	    "resolver ${D1RESRO:-?}, list ${D1LIST:-?}"
fi
if [ -n "${D1RUNUID:-}" ] && [ "${D1KEEPER:-}" = "$D1RUNUID $(printf \
    '%016x' $((1 << 12))) $(printf '%016x' $((1 << 12)))" ] &&
    [ -n "${D1ENGINE:-}" ] && [ "${D1ENGINE:-}" != 0 ] &&
    [ "${D1ENGINE:-}" != "$D1RUNUID" ] &&
    [ "${D1KCG:-}" = \
    "0::/scrotwmos-ct/d1/keeper 0::/scrotwmos-ct/d1/keeper " ] &&
    [ "${D1INITCAPS:-}" = clean ]; then
	pass "lan0 dhcp: its keeper the run's ids' with CAP_NET_ADMIN alone," \
	    "its engine its own uid, both in the keeper's cgroup"
else
	fail "lan0 dhcp: keeper ${D1KEEPER:-?}, engine ${D1ENGINE:-?}," \
	    "cgroups ${D1KCG:-?}, init ${D1INITCAPS:-?}"
fi
if [ "${D1RENEW:-}" = yes ] && [ "${D1LOST:-}" = yes ] &&
    [ "${D1LISTLOST:-}" = - ]; then
	pass "lan0 dhcp: the lease renewed; lost, its address and resolver" \
	    "taken off"
else
	cat "$W/dserve.out" 2> /dev/null
	fail "lan0 dhcp: renew ${D1RENEW:-no}, lost ${D1LOST:-no}, list" \
	    "${D1LISTLOST:-?}"
fi
if [ "${D1GONE:-}" = yes ] && [ "${D1AGAIN:-}" = yes ] &&
    [ "${D1DEAD:-}" = yes ]; then
	pass "lan0 dhcp: stopped, no keeper or engine left; started again," \
	    "a lease; its engine killed, its keeper's end said, list dead"
else
	tail -5 /var/log/ct-d1/current 2> /dev/null
	fail "lan0 dhcp: gone ${D1GONE:-no}, again ${D1AGAIN:-no}, dead" \
	    "${D1DEAD:-no}"
fi
if [ "${D1REFUSED:-}" = yes ] && [ "${D1HOSTILE:-}" = whole ] &&
    [ "${D1JUNK:-}" = - ] && [ "${D1NATNET:-}" = refused ]; then
	pass "lan0 dhcp: a hostile server's lease refused, the keeper whole"
else
	cat "$W/dserve3.out" 2> /dev/null
	tail -5 /var/log/ct-d1/current 2> /dev/null
	cat "$W/dserve4.out" 2> /dev/null
	fail "lan0 dhcp: hostile: refused ${D1REFUSED:-no}, keeper" \
	    "${D1HOSTILE:-gone}, junk ${D1JUNK:-shown}, vmfull0's subnet" \
	    "${D1NATNET:-taken}"
fi
if [ "${D2CLONE:-}" = 0 ] && [ "${D2KEY:-}" = dhcp ] &&
    [ "${D2MAC:-}" = own ]; then
	pass "lan0 dhcp: a clone on lan0: dhcp, a MAC of its own"
else
	cat "$W/d2clone.out"
	fail "lan0 dhcp: clone ${D2CLONE:-?}, ${D2KEY:-?}, mac ${D2MAC:-same}"
fi
# nics: an old root's dhcpcd
if [ "${N4START:-}" = 0 ] && [ "${N4OLD:-}" = off ]; then
	pass "nics: an old root's dhcpcd link taken away at its start, said"
else
	cat "$W/n4start.out"
	fail "nics: old dhcpcd: start ${N4START:-?}, ${N4OLD:-left}"
fi
if [ "${N4BORN:-}" = marked ] && [ "${N4KEEP:-}" = kept ]; then
	pass "nics: a new root born marked; a dhcpcd link laid after kept"
else
	cat "$W/n4start2.out"
	fail "nics: dhcpcd once: ${N4BORN:-unmarked}, ${N4KEEP:-taken}"
fi
# nics: clone
if [ "${N9CLONE:-}" = 1 ] && grep -q "on lan0" "$W/n9clone.out" &&
    [ "${N4CREATE:-}" = 0 ] && [ "${N2CLONE:-}" = 0 ] &&
    [ "${N2NAT:-}" = 10.83.87.5 ] && [ -n "${N2MACS:-}" ] &&
    [ "${N2MACS:-}" != "${N4MACS:-}" ]; then
	pass "nics: a clone on lan0 refused; one on vmfull0 its own MAC and" \
	    "address"
else
	cat "$W/n9clone.out" "$W/n4create.out" "$W/n2clone.out"
	fail "nics: clone n1 ${N9CLONE:-?}, n4 ${N4CREATE:-?}, clone" \
	    "${N2CLONE:-?}, address ${N2NAT:-?}, MACs ${N2MACS:-?} vs" \
	    "${N4MACS:-?}"
fi
# -P
if [ "${PSKIP:-}" = yes ]; then
	skip_note "-P: no xbps-create, xbps-rindex, xbps-install, xbps-query" 3
elif [ "${PKGIMG:-}" != no ] && [ "${P3CREATE:-}" = 0 ] &&
    [ "${P3SVC:-}" = on ] &&
    [ "${P3LINK:-}" = yes ] && [ "${P3RUNGONE:-}" = yes ] &&
    [ "${P3LOGDOWN:-}" = yes ] && [ "${P3MARK:-}" = gone ] &&
    [ "${P3HOSTNS:-}" = yes ] && [ "${P3NOSTALE:-}" = yes ] &&
    [ "${P3PRES:-}" = "nameserver 192.0.2.53" ]; then
	pass "-P: the package from the repo, its service on, its run on the" \
	    "host's network and its linked resolver, stopped (down in its" \
	    "log, its pid gone), no mark"
else
	cat "$W/p3create.out" "$W/pkgmake.out" 2> /dev/null
	echo "    link ${P3LINK:-no}, host ns ${P3HOSTNS:-no}, run gone" \
	    "${P3RUNGONE:-no}, log down ${P3LOGDOWN:-no}, mark" \
	    "${P3MARK:-left}, no stale said ${P3NOSTALE:-no}, resolver" \
	    "'${P3PRES:-}'"
	fail "-P: image ${PKGIMG:-made}, create ${P3CREATE:-?}, service" \
	    "${P3SVC:-no}, link" \
	    "${P3LINK:-no}, host ns ${P3HOSTNS:-no}, run gone" \
	    "${P3RUNGONE:-no}, log down ${P3LOGDOWN:-no}, mark" \
	    "${P3MARK:-left}, no stale said ${P3NOSTALE:-no}"
fi
if [ "${PSKIP:-}" = yes ]; then
	:
elif [ "${P3START:-}" = 0 ] && [ "${P3NETNS:-}" = own ] &&
    [ -n "${P3ETH0:-}" ] && [ "${P3ETH0#52:54:00:}" != "${P3ETH0:-}" ] &&
    [ "${P3RESOLV:-}" = "nameserver 10.83.87.1" ]; then
	pass "-P: the next start in a net namespace of its own, eth0 there," \
	    "the gateway its resolver"
else
	cat "$W/p3start.out"
	fail "-P: start ${P3START:-?}, netns ${P3NETNS:-the proof's}, eth0" \
	    "${P3ETH0:-?}, resolver '${P3RESOLV:-}'"
fi
if [ "${PSKIP:-}" = yes ]; then
	:
elif [ "${P3STALENS:-}" = own ] && [ "${P3STALEGONE:-}" = yes ] &&
    [ "${P3STALESAID:-}" = yes ]; then
	pass "-P: a stale mark ignored, said, taken away"
else
	fail "-P: stale: netns ${P3STALENS:-the proof's}, gone" \
	    "${P3STALEGONE:-no}, said ${P3STALESAID:-no}"
fi
# nics: stop
if [ "${N1STOP:-}" = 0 ] && [ "${N1GONE:-}" = yes ]; then
	pass "nics: stop, the host ends gone with its net namespace"
else
	cat "$W/n1stop.out"
	fail "nics: stop ${N1STOP:-?}, host ends ${N1GONE:-left}"
fi
# sum
[ "${SEAL1:-}${SEAL2:-}${SEAL3:-}${SEALS:-}" = "" ] &&
    [ "${SUMNONE:-}" = "1 1" ] && [ "${SUMNONEMADE:-}" = no ] &&
    pass "sum: an image with no sum: create refused, said how, nothing made" ||
    fail "sum: no sum: ${SUMNONE:-?}, made ${SUMNONEMADE:-something}," \
    "seals ${SEAL1:-}${SEAL2:-}${SEAL3:-}${SEALS:-ok}"
[ "${SUMOK:-}" = "0 img-s: ok" ] && [ "${SUMCREATE:-}" = 0 ] &&
    [ "${SUMLIST:-}" = "img-s=yes img-u=- " ] &&
    pass "sum: sealed: check ok, create takes it, list yes and -" ||
    fail "sum: check ${SUMOK:-?}, create ${SUMCREATE:-?}, list ${SUMLIST:-?}"
[ "${SUMREFUSE:-}" = 1 ] && [ "${SUMREFUSESAID:-}" = said ] &&
    [ "${SUMNOTMADE:-}" = yes ] &&
    pass "sum: a file of the image changed: create refused, nothing made" ||
    fail "sum: changed: create ${SUMREFUSE:-?} ${SUMREFUSESAID:-unsaid}," \
    "made ${SUMNOTMADE:-something}"
case "${SUMBAD:-}" in
"1 img-s: bad"*)
	[ "${SUMBACK:-}" = 0 ] &&
	    pass "sum: check says bad; the file back, ok again" ||
	    fail "sum: back ${SUMBACK:-?}" ;;
*)
	fail "sum: check of a changed image: ${SUMBAD:-?}" ;;
esac
case "${SUMOWNER:-}" in
"1 img-s: bad"*)
	[ "${SUMRM:-}" = gone ] &&
	    pass "sum: an owner changed: bad; image rm takes its sum" ||
	    fail "sum: rm ${SUMRM:-kept}" ;;
*)
	fail "sum: an owner changed: ${SUMOWNER:-?}" ;;
esac
# disk (doc/design-byol-containers.md, "Disk")
QL=268435456
if [ -n "${QSKIP:-}" ]; then
	skip_note "disk: $QSKIP" 9
else
	# shellcheck disable=SC2086
	set -- ${QOFFPRJ:-}
	[ "${QOFF:-}" = "0 1" ] && [ $# = 4 ] && [ "$1" = "$3" ] &&
	    [ "$1" -ge 16384 ] && [ "$2" = 1 ] && [ "$4" = $QL ] &&
	    pass "disk: quota off, said, create goes on; the root its id, PROJINHERIT, its disk file" ||
	    { cat "$W/q0.out"; fail "disk: quota off: ${QOFF:-?}, ${QOFFPRJ:-?}"; }
	[ "${QRELAY0:-}" = 0 ] && [ "${QRELAY:-}" = "0 $QL" ] &&
	    pass "disk: made with quota off, mounted with it after: its start lays the limit" ||
	    { cat "$W/q0start.out"; fail "disk: laid again: ${QRELAY0:-?}, ${QRELAY:-?}"; }
	set -- ${QPRJ:-}
	[ "${QON:-}" = "0 0" ] && [ $# = 3 ] && [ "$1" = "$3" ] &&
	    [ "$2" = 1 ] && [ "$(echo ${QLIM:-})" = "$QL $((QL / 4096))" ] &&
	    pass "disk: quota on: unsaid, the root its id, its block and inode limits" ||
	    { cat "$W/q1.out"; fail "disk: quota on: ${QON:-?}, ${QPRJ:-?}, limits ${QLIM:-?}"; }
	set -- ${QDD:-}
	[ $# = 3 ] && [ "$1" != 0 ] && [ "$2" -ge 1 ] && [ "$3" -lt $QL ] &&
	    pass "disk: a write past the limit, the range's, refused (ENOSPC), short of it" ||
	    { cat "$W/qdd.out"; fail "disk: past the limit: ${QDD:-?}"; }
	case "${QLIST:-}" in
	*/256M) pass "disk: list -v, used/limit" ;;
	*) fail "disk: list -v: ${QLIST:-?}" ;;
	esac
	set -- ${QCLONE:-}
	[ $# = 6 ] && [ "$1" = 0 ] && [ "$2" = $QL ] && [ "$3" = "$5" ] &&
	    [ "$4" = 1 ] && [ "$6" = $QL ] &&
	    pass "disk: clone keeps src's limit, on its own id" ||
	    { cat "$W/q2.out"; fail "disk: clone: ${QCLONE:-?}"; }
	[ "$(echo ${QRM:-})" = "0 0 0 0" ] &&
	    pass "disk: rm clears the id's limits" ||
	    { cat "$W/q2rm.out"; fail "disk: rm: ${QRM:-?}"; }
	[ "${QCUT0:-}" = 1048576 ] && [ "$(echo ${QCUT:-})" = "0 0 0 0" ] &&
	    pass "disk: cut create's rm clears its limit" ||
	    { cat "$W/q9rm.out"; fail "disk: cut: ${QCUT0:-?}, ${QCUT:-?}"; }
	# shellcheck disable=SC2086
	set -- ${QCUTUP:-}
	[ $# = 2 ] && [ "$1" != 0 ] && [ "$2" = $QL ] &&
	    pass "disk: cut create past its rename, up: rm refused, its limit kept" ||
	    { cat "$W/q1rm.out"; fail "disk: cut up: ${QCUTUP:-?}"; }
fi

tally_done
