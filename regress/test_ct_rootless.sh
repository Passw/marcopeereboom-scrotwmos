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
# test_ct_rootless -- rootless swmtool ct end to end
# (doc/design-byol-containers.md, "Rootless"), as root, in
# mount, PID and net namespaces of the test's own: tmpfs over /etc/sv,
# /var/lib, /var/log, /run and /usr/local/bin, an overlay on /etc (the
# test's users ctu, ctv and ctn, root's ct and its range), the test's
# runsvdir on /var/service.  The cgroups are runbox's box's; never the
# host's, a live session's or a real user's.
#
#   allow      ct allow ctu -m -p: the record (root's, 0644, uid and
#	       limits), the place's modes, runsvdir-ctu and ct-place held;
#	       runsvdir-ctu as ctu, no groups, in scrotwmos-ct-users/<uid>/sv,
#	       its cgroup ctu's with the record's limits; no range yet
#   create     ctu's create -n none and -n host by the place helper: roots/
#	       <name> its new range's (ctu's subuid and subgid lines), the
#	       YAML, password and seed ctu's in ct/; a create failed past
#	       its range leaves it spent, never given again
#   run        ctu's start: through runsvdir-ctu, pid 1 the range's root,
#	       seccomp, in <uid>/<name>/ct; exec id -u 0, lo alone; the seed
#	       copied in, its root's alone, read by rc.local; ct list; net host the
#	       host's net namespace and resolver; stop: down, ct/ gone
#   wire       the helper refuses: bytes past a request, garbage, a short
#	       one, a slow one at its deadline, a flood past the per-uid
#	       connections, the rate, a range uid's flood (no slot taken),
#	       a path for a name or an image, no image, a name taken, a
#	       user with no record
#   apart      ctv cannot read ctu's ct/, join ctu's cgroup, map ctu's
#	       range, start or exec ctu's or root's containers; ctu's list
#	       shows ctu's alone; ctu's bridge asked (no MAC, no address),
#	       one that names its MAC (an edited YAML), device bind,
#	       --temp and rm refused
#   net        vmnat's socket (R3) in this net namespace, lan0 a bridge of
#	       its own: allow -f, -l (dhcp, a static address); a user's n1
#	       on both bridges: root's record (CT_NAT_DIR, its MACs and
#	       addresses), its NICs and addresses, its ports swmu on each
#	       bridge, its pins and its granted forward laid, an ungranted
#	       one refused; the wire: the host's namespace, none, a
#	       stranger, ctv's namespace for ctu's container, a forged
#	       lease refused; lan0: dhcp's keeper (dhcp_serve): the lease
#	       on eth0, its record, the resolver bound; stopped: the keeper
#	       gone; ctu's own list -v shows n1's and n3's addresses
#	       (vmnat's record and lease, ctu's group's to read), ctv
#	       reads neither; ctu writes no file or link in the record's
#	       directory; 0700 at a HUP for a shared primary group, a
#	       group with members, no group of ctu's name
#   deny       refused while up; -f: pid 1, strays of the range, a
#	       respawner, ctu's namespace fd holder killed, a zombie no
#	       matter, ctu's supervise link to a root file not followed;
#	       the ranges retired in both files, useradd's line kept, the
#	       record, place, service and cgroup gone, vmnat's directories
#	       of ctu's at its start; allow again: a new range
#   sum        a tampered image and one with no sum refused for a
#	       user's create, as root's create refuses them
#   hook       fill's 06-vm.sh: ctu's container stopped as ctu, its
#	       supervise link not followed, its cgroup killed; ctplace left
#   disk       the places on an XFS of a loop file in $W, prjquota: allow
#	       -d, kept by an allow without it, the place's id; the cap's
#	       sum and a size with no disk refuse a create; a root its id,
#	       block and inode limits, a write past it refused (ENOSPC); a
#	       clone its own id, src's limit, a pre-quota one's refused;
#	       userboot lays the limits again; the user, root of a
#	       namespace over its range, gets EINVAL changing a root
#	       file's id; rm and deny clear the limits (no mkfs.xfs or
#	       loop: skipped)
#   leftover   after the namespaces: no process of the test's uids or
#	       ranges in the box, no cgroup of the box's left
#
# usage: make check-root, which runs it in runbox (sh test_ct_rootless.sh
# <builddir>/regress): never bare, the host's cgroups are not its own

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
SWMTOOL="$(dirname "$B")/installer/swmtool"
CTUID=64124
U=64200		# ctu, allowed
V=64201		# ctv, allowed
N=64202		# ctn, never allowed
Q=64203		# ctq, the disk leg's, on an XFS of its own
RANGE=1073741824
CD=/var/lib/scrotwmos/ct
CU=/var/lib/scrotwmos/ct-users
CG=/sys/fs/cgroup/scrotwmos-ct-users

# root_make, image_make: the image of this host's programs.
. "$(dirname "$0")/ct_root.sh"

# One result, name='value', its value one line, no quote: res sources it.
res() {
	printf "%s='%s'\n" "$1" "$(printf '%s' "$2" | tr -d "'" | tr '\n' ' ')" \
	    >> "$R"
}

# $2 ... as uid $1, its group the same, no other.
as() {
	_u=$1
	shift
	setpriv --reuid="$_u" --regid="$_u" --clear-groups "$@"
}

# $3, a top, run as $1 (0: root) one frame, on a pty: row $2's state.
top_row() {
	_e=$(printf '\033')
	{ sleep 2.5; printf q; sleep 0.5; } | if [ "$1" = 0 ]; then
		timeout 30 script -qec "$3" /dev/null
	else
		as "$U" timeout 30 script -qec "$3" /dev/null
	fi > "$W/top.raw" 2>&1
	sed "s/$_e\[[0-9;?]*[A-Za-z]/\n/g" "$W/top.raw" | tr -d '\r' |
	    awk -v n="$2" '$1 == n { s = $2 } END { print s }'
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

# Is a short request of uid $1 let in (no slot of its held)?
short_in() {
	[ "$(as "$1" "$W/place_poke" short 2>&1)" = \
	    "-1 a short or slow request" ]
}

# Is $1's runsvdir up, theirs, and its run dir laid?
boot_up() {
	pgrep -u "$2" -x runsvdir > /dev/null && [ -d "/run/ct-users/$1" ]
}

# Of the starts $@, how many a -spent line holds, each file's: the
# files' "name:count " words, as grep -c says them.  A deny's and an
# rm's ranges are spent for good, adjacent ones merged.
spent() {
	for _f in /etc/subuid /etc/subgid; do
		printf '%s:%s ' "$_f" "$(awk -F: -v l="$*" 'BEGIN {
		    n = split(l, s, " ") } $1 == "-spent" { for (i = 1;
		    i <= n; i++) if (s[i] + 0 >= $2 + 0 &&
		    s[i] + 0 < $2 + $3) h[i] = 1 } END { for (i in h) c++;
		    print c + 0 }' "$_f")"
	done
}

# Pids with a real, effective or saved uid in [$1, $1 + ${2:-65536}),
# but 1, the box's alone: runbox shares the host's pids, and a run of
# this test in another box has the same uids and ranges.  A pid out of
# the box's cgroup namespace reads as /.. in its cgroup file.
in_range() {
	for _s in /proc/[0-9]*/status; do
		_p=${_s#/proc/}
		_p=${_p%/status}
		[ "$_p" = 1 ] && continue
		grep -q '^0::/\.\.' "/proc/$_p/cgroup" 2>/dev/null && continue
		awk -v lo="$1" -v n="${2:-65536}" '/^Uid:/ {
		    for (i = 2; i <= 4; i++) if ($i >= lo && $i < lo + n)
		    f = 1 } END { exit !f }' "$_s" 2>/dev/null && echo "$_p"
	done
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
	mkdir -p /run/runit/runsvdir/current "$CD/images" \
	    /etc/scrotwmos/ct/recipes/sizes
	chmod 755 /var/lib /var/lib/scrotwmos "$CD"
	chmod 700 "$CD/images"
	echo "ct:x:$CTUID:$CTUID::$CD:/sbin/nologin" >> /etc/passwd
	echo "ct:x:$CTUID:" >> /etc/group
	for _u in ctu:$U ctv:$V ctn:$N ctq:$Q; do
		_n=${_u%:*}
		_i=${_u#*:}
		echo "$_n:x:$_i:$_i::$W/home/$_n:/bin/sh" >> /etc/passwd
		echo "$_n:x:$_i:" >> /etc/group
		mkdir -p "$W/home/$_n/.ssh"
		echo "ssh-ed25519 AAAA$_n $_n@box" > \
		    "$W/home/$_n/.ssh/id_ed25519.pub"
		chown -R "$_i:$_i" "$W/home/$_n"
	done
	# The test's own subordinate ids, the host's not read: a box's
	# lines (a retired range of a real deny's) would meet the test's.
	: > /etc/subuid
	: > /etc/subgid
	# useradd's own line for ctu, below the window: never deny's.
	echo "ctu:100000:65536" >> /etc/subuid
	echo "ctu:100000:65536" >> /etc/subgid
	# A root file a user's supervise link points at: never written.
	echo canary > "$W/canary"
	echo canary > "$W/canary2"
	# Root's own container, r1, its range the first: never a user's.
	echo "ct:$RANGE:65536" >> /etc/subuid
	echo "ct:$RANGE:65536" >> /etc/subgid
	mkdir -p "$CD/r1"
	chown "$RANGE:$RANGE" "$CD/r1"
	printf 'net: none\n' > "$CD/r1.yaml"
	printf 'memory: 256M\npids: 64\ndisk: 256M\n' > \
	    /etc/scrotwmos/ct/recipes/sizes/tiny.yaml
	echo "nameserver 192.0.2.53" > "$W/resolv"
	rm -f /etc/resolv.conf
	cp "$W/resolv" /etc/resolv.conf
	image_make "$CD/images/img-1" || { res MADE "no"; exit 0; }
	# An image with no etc/: a create past its range fails (resolver).
	mkdir -p "$CD/images/img-bad/usr"
	# Each sealed as a build seals it (test_ct's seal, ct_sum.c's);
	# img-t tampered after its seal; img-n never sealed.
	image_make "$CD/images/img-t" && image_make "$CD/images/img-n" ||
	    { res MADE "no"; exit 0; }
	for _i in img-1 img-bad img-t; do
		"$B/test_ct" seal "$CD/images" "$_i" || res MADE "no"
	done
	echo tampered >> "$CD/images/img-t/etc/marker"
	PATH=/usr/bin:/usr/sbin:/bin:/sbin runsvdir -P /var/service \
	    > "$W/runsvdir.log" 2>&1 &

	# allow
	"$SWMTOOL" ct allow ctu -m 512M -p 300 > "$W/allow.out" 2>&1
	res ALLOW "$?"
	res REC "$(stat -c '%u %a' "$CU/ctu.yaml" 2>&1) $(grep -v '^#' \
	    "$CU/ctu.yaml" 2>&1)"
	res PLACE "$(stat -c '%n %u %a' "$CU/ctu" "$CU/ctu/roots" \
	    "$CU/ctu/ct" "$CU/ctu/ct/sv" 2>&1)"
	res SVRUN "$(sed -n '$s/^exec //p' /etc/sv/runsvdir-ctu/run 2>&1)"
	until_ok 20 boot_up ctu "$U" && res BOOT "up"
	_rp=$(pgrep -u "$U" -x runsvdir)
	if [ -n "$_rp" ]; then
		res RSVUID "$(awk '/^Uid:/ { print $2, $3, $4 } /^Groups:/ {
		    print "groups", $2 }' "/proc/$_rp/status")"
		res RSVCG "$(cat "/proc/$_rp/cgroup")"
	fi
	res CGOWN "$(stat -c '%u' "$CG/$U" "$CG/$U/cgroup.procs" \
	    "$CG/$U/cgroup.subtree_control" 2>&1)"
	res CGLIM "$(cat "$CG/$U/memory.max" "$CG/$U/pids.max" 2>&1)"
	res NORANGE "$(awk -F: '$1 == "ctu" && $2 >= 1073741824' /etc/subuid |
	    wc -l)"
	sv status /var/service/ctplace > "$W/placesv.out" 2>&1
	grep -q '^run: ' "$W/placesv.out" && res PLACESV "run"
	"$SWMTOOL" ct allow ctv > "$W/allowv.out" 2>&1
	res ALLOWV "$?"
	until_ok 20 boot_up ctv "$V" || res BOOTV "no"

	# create, as ctu: net none and host
	as "$U" "$SWMTOOL" ct create u1 img-1 tiny -n none > "$W/u1.out" 2>&1
	res U1CREATE "$?"
	as "$U" "$SWMTOOL" ct create u2 img-1 tiny -n host > "$W/u2.out" 2>&1
	res U2CREATE "$?"
	S1=$(stat -c %u "$CU/ctu/roots/u1/root" 2>/dev/null)
	S2=$(stat -c %u "$CU/ctu/roots/u2/root" 2>/dev/null)
	res S1 "${S1:-}"
	res S2 "${S2:-}"
	res U1SUB "$(grep -c "^ctu:${S1:-x}:65536$" /etc/subuid /etc/subgid |
	    tr '\n' ' ')"
	res U1FILES "$(stat -c '%n %u %a' "$CU/ctu/ct/u1.yaml" \
	    "$CU/ctu/ct/u1.pass" "$CU/ctu/ct/u1.seed" \
	    "$CU/ctu/ct/u1.seed/user" 2>&1 | sed "s|$CU/ctu/ct/||g")"
	res U1RES "$(cat "$CU/ctu/roots/u1/root/etc/resolv.conf" 2>&1)"
	# Its wrapper root's, its group the range's, 0710: no host user, not
	# ctu, not ctv, reaches the root; its root's own mode the image's.
	res U1WRAP "$(stat -c '%u %g %a' "$CU/ctu/roots/u1" 2>&1)"
	as "$V" cat "$CU/ctu/roots/u1/root/etc/resolv.conf" > /dev/null \
	    2>&1 || res U1VREAD "refused"
	as "$U" ls "$CU/ctu/roots/u1/root" > /dev/null 2>&1 ||
	    res U1UREAD "refused"
	# A create that fails after its range is made: the range spent,
	# and the next create gets the one past it.
	as "$U" "$SWMTOOL" ct create f1 img-bad tiny -n none \
	    > "$W/f1.out" 2>&1
	res F1CREATE "$?"
	res F1SUB "$(spent 1073938432)"
	as "$U" "$SWMTOOL" ct create u4 img-1 tiny -n none > "$W/u4.out" 2>&1
	res S4 "$(stat -c %u "$CU/ctu/roots/u4/root" 2>/dev/null)"
	ls -a "$CU/ctu/roots" > "$W/roots.ls" 2>&1
	grep -q '^\.new\.' "$W/roots.ls" || res NONEW "none"

	# run, as ctu
	as "$U" "$SWMTOOL" ct start u1 > "$W/u1start.out" 2>&1
	res U1START "$?"
	P1=$(cat /run/ct-users/ctu/u1/pid 2>/dev/null)
	if [ -n "$P1" ]; then
		res P1UID "$(awk '/^Uid:/ { print $2 }' "/proc/$P1/status")"
		res P1SECCOMP "$(awk '/^Seccomp:/ { print $2 }' \
		    "/proc/$P1/status")"
		res P1CG "$(cat "/proc/$P1/cgroup")"
		_rn=$(awk '/^PPid:/ { print $2 }' "/proc/$P1/status")
		res RUNUID "$(awk '/^Uid:/ { print $2 }' "/proc/$_rn/status")"
	fi
	res ID "$(as "$U" "$SWMTOOL" ct exec u1 id -u 2>&1)"
	res NET "$(as "$U" "$SWMTOOL" ct exec u1 ls /sys/class/net 2>&1 |
	    tr '\n' ' ')"
	# cat, a file: test is a shell's builtin, no program in the root.
	until_ok 10 as "$U" "$SWMTOOL" ct exec u1 cat /var/seeded \
	    > /dev/null 2>&1
	res SEEDED "$(as "$U" "$SWMTOOL" ct exec u1 cat /var/seeded 2>&1)"
	res SEEDMODE "$(as "$U" "$SWMTOOL" ct exec u1 ls -lnd /etc/swmseed \
	    /etc/swmseed/passhash 2>&1 | awk '{ print $1, $3 }')"
	as "$U" "$SWMTOOL" ct list -v > "$W/list1.out" 2>&1
	# ct list -a and ct top -a, root's: ctu's u1 beside root's, its
	# owner and state by its cgroup; -a not ctu's; ctu's own top.
	"$SWMTOOL" ct list -a > "$W/lista.out" 2>&1
	res LISTA "$(awk 'NR == 1 { for (i = 1; i <= NF; i++) h[$i] = i }
	    $1 == "u1" { print $h["owner"], $h["state"] }' "$W/lista.out")"
	as "$U" "$SWMTOOL" ct list -a > "$W/ulista.out" 2>&1
	res ULISTA "$?"
	res UTOP "$(top_row ctu u1 "$SWMTOOL ct top")"
	res ATOP "$(top_row 0 ctu/u1 "$SWMTOOL ct top -a")"
	res LIM "$(cat "$CG/$U/u1/memory.max" "$CG/$U/u1/pids.max" 2>&1)"
	as "$U" "$SWMTOOL" ct start u2 > "$W/u2start.out" 2>&1
	res U2START "$?"
	P2=$(cat /run/ct-users/ctu/u2/pid 2>/dev/null)
	[ -n "$P2" ] && [ "$(readlink "/proc/$P2/ns/net")" = \
	    "$(readlink /proc/self/ns/net)" ] && res U2NET "host"
	res U2RES "$(as "$U" "$SWMTOOL" ct exec u2 cat /etc/resolv.conf 2>&1)"
	as "$U" "$SWMTOOL" ct stop u2 > "$W/u2stop.out" 2>&1
	res U2STOP "$?"
	[ -d "$CG/$U/u2/ct" ] || res U2CGGONE "gone"

	# clone, as ctu: u2 (down) to c2, both started, then c2 removed
	as "$U" "$SWMTOOL" ct clone u2 c2 > "$W/c2.out" 2>&1
	res C2CLONE "$?"
	SC=$(stat -c %u "$CU/ctu/roots/c2/root" 2>/dev/null)
	res SC "${SC:-}"
	res C2SUB "$(grep -c "^ctu:${SC:-x}:65536$" /etc/subuid /etc/subgid |
	    tr '\n' ' ')"
	# Each file of the copy the new range's: none of u2's, the host's.
	res C2OWN "$(find "$CU/ctu/roots/c2/root" -printf '%U %G\n' 2>&1 |
	    awk -v lo="${SC:-0}" '$1 < lo || $1 >= lo + 65536 ||
	    $2 < lo || $2 >= lo + 65536' | wc -l)"
	res C2FWD "$(grep -c '^forward' "$CU/ctu/ct/c2.yaml" 2>&1)"
	as "$U" "$SWMTOOL" ct start u2 > "$W/c2u2.out" 2>&1
	_a=$?
	as "$U" "$SWMTOOL" ct start c2 > "$W/c2start.out" 2>&1
	res C2START "$_a $?"
	_pu=$(cat /run/ct-users/ctu/u2/pid 2>/dev/null)
	_pc=$(cat /run/ct-users/ctu/c2/pid 2>/dev/null)
	[ -n "$_pu" ] && [ -n "$_pc" ] && res C2UIDS "$(awk '/^Uid:/ {
	    print $2 }' "/proc/$_pu/status" "/proc/$_pc/status" | tr '\n' ' ')"
	# A clone of a source that is up: refused, nothing made.
	as "$U" "$SWMTOOL" ct clone u2 c9 > "$W/c9.out" 2>&1
	res C9 "$? $( [ -e "$CU/ctu/roots/c9" ] && echo made)"
	as "$U" "$SWMTOOL" ct stop u2 > /dev/null 2>&1
	as "$U" "$SWMTOOL" ct stop c2 > /dev/null 2>&1
	as "$U" "$SWMTOOL" ct rm c2 > "$W/c2rm.out" 2>&1
	res C2RM "$? $( [ -e "$CU/ctu/roots/c2" ] && echo left)"
	res C2RET "$(spent "${SC:-x}")"
	ls "$CU/ctu/ct" | grep '^c2\.' > "$W/c2left" && res C2LEFT "left"

	# A hostile source and copy, mid-clone: u2's range flips a
	# directory of its root and the copy's own root to links at a
	# root's directory, the host's secret in it.
	mkdir -m 700 "$W/secret"
	echo swmsecret > "$W/secret/word"
	_hp=
	if [ -n "${S2:-}" ]; then
		mkdir -p "$CU/ctu/roots/u2/root/var/sw"
		chown "$S2:$S2" "$CU/ctu/roots/u2/root/var/sw"
		setpriv --reuid="$S2" --regid="$S2" --clear-groups sh -c "
		    cd $CU/ctu/roots || exit
		    while :; do
			mv u2/var/sw u2/var/sw.x 2>/dev/null
			ln -s $W/secret u2/var/sw 2>/dev/null
			ln -sfn $W/secret .new.c3/root 2>/dev/null
			rm -f u2/var/sw
			mv u2/var/sw.x u2/var/sw 2>/dev/null
		    done" > /dev/null 2>&1 &
		_hp=$!
	fi
	as "$U" "$SWMTOOL" ct clone u2 c3 > "$W/c3.out" 2>&1
	_c3=$?
	[ -n "$_hp" ] && kill "$_hp" 2>/dev/null
	[ -n "$_hp" ] && wait "$_hp" 2>/dev/null
	_s3=$(stat -c %u "$CU/ctu/roots/c3/root" 2>/dev/null)
	if [ "$_c3" = 0 ]; then
		res C3 "made $(find "$CU/ctu/roots/c3/root" \
		    -printf '%U %G %y\n' |
		    awk -v lo="${_s3:-0}" '$1 < lo || $1 >= lo + 65536 ||
		    $2 < lo || $2 >= lo + 65536' | wc -l)"
	else
		res C3 "refused $(spent 1074135040)"
	fi
	res C3LEAK "$(grep -rl swmsecret "$CU/ctu/roots/c3/root" 2>/dev/null |
	    wc -l) $(stat -c '%u %a' "$W/secret" "$W/secret/word" |
	    tr '\n' ' ')$(cat "$W/secret/word")"
	ls -a "$CU/ctu/roots" | grep -q '^\.new\.' && res C3NEW "left"
	[ "$_c3" = 0 ] && as "$U" "$SWMTOOL" ct rm c3 > /dev/null 2>&1

	# Another user's names: ctv's rm and clone of ctu's u1 refused by
	# the helper, the client's checks passed by, u1 untouched.
	res VRMU1 "$(as "$V" "$W/place_poke" rm u1 2>&1)"
	res VCLU1 "$(as "$V" "$W/place_poke" clone u1 v9 2>&1)"
	as "$V" "$SWMTOOL" ct rm u1 > "$W/vrm.out" 2>&1
	res VRMCLI "$? $(stat -c %u "$CU/ctu/roots/u1/root" 2>&1)"

	# wire, as ctu: each refusal the helper's own words
	res BIG "$(as "$U" "$W/place_poke" big 2>&1)"
	res GARB "$(as "$U" "$W/place_poke" garbage 2>&1)"
	res SHORT "$(as "$U" "$W/place_poke" short 2>&1)"
	res SLOW "$(as "$U" "$W/place_poke" slow 30 2>&1)"
	res FLOOD "$(as "$U" "$W/place_poke" flood 4 2>&1)"
	# The flood's children reaped (the helper's loop, each second):
	# polled till a request is let in again.
	until_ok 10 short_in "$U"
	# A range's uid has no record: refused before it takes a slot.
	res RFLOOD "$(as "${S1:-1}" "$W/place_poke" flood 8 2>&1)"
	res PNAME "$(as "$U" "$W/place_poke" good ../x img-1 2>&1)"
	res PIMG "$(as "$U" "$W/place_poke" good w1 ../../etc 2>&1)"
	res NOIMG "$(as "$U" "$W/place_poke" good w1 img-9 2>&1)"
	res TAKEN "$(as "$U" "$W/place_poke" good u1 img-1 2>&1)"
	res NOREC "$(as "$N" "$W/place_poke" good n1 img-1 2>&1)"
	res NORECCLI "$(as "$N" "$SWMTOOL" ct create n1 img-1 tiny -n none \
	    2>&1)"
	_i=0
	while [ $_i -lt 31 ]; do
		_r=$(as "$V" "$W/place_poke" short 2>&1)
		_i=$((_i + 1))
	done
	res RATE "$_r"
	sv status /var/service/ctplace > "$W/placesv2.out" 2>&1
	grep -q '^run: ' "$W/placesv2.out" && res PLACEUP "run"

	# apart: ctv against ctu's, and both against root's
	as "$V" ls "$CU/ctu/ct" > /dev/null 2>&1 || res VLS "refused"
	as "$V" cat "$CU/ctu/ct/u1.pass" > /dev/null 2>&1 || res VPASS "refused"
	as "$V" sh -c "echo \$\$ > $CG/$U/cgroup.procs" 2>/dev/null ||
	    res VCG "refused"
	as "$V" sh -c "echo \$\$ > $CG/$U/u1/ct/cgroup.procs" 2>/dev/null ||
	    res VCG1 "refused"
	as "$V" "$SWMTOOL" ct start u1 > "$W/vstart.out" 2>&1
	res VSTART "$?"
	as "$V" "$SWMTOOL" ct exec u1 id > "$W/vexec.out" 2>&1
	res VEXEC "$?"
	as "$V" "$SWMTOOL" ct stop u1 > "$W/vstop.out" 2>&1
	[ "$(cat /run/ct-users/ctu/u1/pid 2>/dev/null)" = "$P1" ] &&
	    kill -0 "$P1" 2>/dev/null && res VSTOPU1 "still up"
	setpriv --reuid="$V" --regid="$V" --clear-groups unshare -U sleep 30 &
	_up=$!
	# Polled till unshare is in its own user namespace.
	until_ok 5 sh -c "[ \"\$(readlink /proc/$_up/ns/user)\" != \
	    \"\$(readlink /proc/self/ns/user)\" ]"
	as "$V" newuidmap "$_up" 0 "${S1:-1}" 65536 \
	    > "$W/vmap.out" 2>&1
	res VMAP "$?"
	kill "$_up" 2>/dev/null
	wait "$_up" 2>/dev/null
	as "$U" "$SWMTOOL" ct start r1 > "$W/ur1.out" 2>&1
	res UR1 "$?"
	as "$U" "$SWMTOOL" ct list > "$W/ulist.out" 2>&1
	grep -q '^r1 ' "$W/ulist.out" && res ULISTR1 "seen"
	# A bridge asks: the YAML's nic line its net alone, no MAC or
	# address; one edited to name its MAC and address refused at the
	# start.
	as "$U" "$SWMTOOL" ct create z1 img-1 tiny -n vmfull0 \
	    > "$W/ubr.out" 2>&1
	res UBRIDGE "$?"
	res ZYAML "$(grep -cE 'mac=|addr=' "$CU/ctu/ct/z1.yaml" 2>&1)"
	res ZLINE "$(grep -cx '  - vmfull0' "$CU/ctu/ct/z1.yaml" 2>&1)"
	as "$U" sh -c "printf 'nic: vmfull0,mac=52:54:00:00:00:09,addr=10.83.87.9\n' \
	    > $CU/ctu/ct/z1.yaml"
	as "$U" "$SWMTOOL" ct start z1 > "$W/zmac.out" 2>&1
	res ZMAC "$?"
	# The YAML is the user's to edit: a device bind there refused at
	# the start, not only at create.
	as "$U" sh -c "printf 'bind:\n  - /dev/null:/dev/swmtest\n' >> \
	    $CU/ctu/ct/u2.yaml"
	as "$U" "$SWMTOOL" ct start u2 > "$W/udev.out" 2>&1
	res UDEV "$?"
	as "$U" "$SWMTOOL" ct start --temp u2 > "$W/utemp.out" 2>&1
	res UTEMP "$?"
	as "$U" "$SWMTOOL" ct rm u2 > "$W/urm.out" 2>&1
	res URM "$? $( [ -e "$CU/ctu/roots/u2" ] && echo left)"
	res URMRET "$(spent "${S2:-x}")"

	# net: vmnat's socket, this namespace's lan0 and vmfull0.
	ip link add lan0 type bridge && ip addr add 192.0.2.1/24 dev lan0 &&
	    ip addr add 10.9.0.1/24 dev lan0 && ip link set lan0 up ||
	    res LAN0 "no"
	"$SWMTOOL" ct allow ctu -m 512M -p 300 -f 18080 -l dhcp \
	    -l '192.0.2.50/24 via 192.0.2.1' > "$W/allown.out" 2>&1
	res ALLOWN "$?"
	res RECN "$(grep -v '^#' "$CU/ctu.yaml" 2>&1)"
	"$SWMTOOL" vmnat > "$W/vmnat.out" 2>&1 &
	_vn=$!
	until_ok 20 test -S /run/ct-nat.sock || res NATSOCK "none"
	as "$U" "$SWMTOOL" ct create n1 img-1 tiny -n lan0,vmfull0 > "$W/n1.out" 2>&1
	res N1CREATE "$?"
	as "$U" "$SWMTOOL" ct port n1 add tcp:18080:80 > "$W/n1p.out" 2>&1
	res N1PORT "$?"
	as "$U" "$SWMTOOL" ct port n1 add tcp:19090:80 > "$W/n1p2.out" 2>&1
	res N1PORT2 "$?"
	as "$U" "$SWMTOOL" ct start n1 > "$W/n1start.out" 2>&1
	res N1START "$?"
	_nr=/var/lib/scrotwmos/ct-users-net
	res N1REC "$(stat -c "%u %a" "$_nr" "$_nr/ctu" "$_nr/ctu/n1.yaml" \
	    2>&1)"
	# ctu's own list -v reads vmnat's record (its own group's); ctv not.
	as "$U" "$SWMTOOL" ct list -v > "$W/n1list.out" 2>&1
	as "$V" cat "$_nr/ctu/n1.yaml" > /dev/null 2>&1 || res N1VREC "no"
	# Its directory ctu's group's to read, never to write: no file, no
	# link planted.  Not ctu's own group alone (a second account's
	# primary group, a group with members, none of ctu's name): 0700,
	# root's, as vmnat's HUP lays it again from the accounts now.
	res N1GID "$(stat -c %g "$_nr/ctu" 2>&1)"
	as "$U" touch "$_nr/ctu/x" 2>/dev/null && res N1UWRITE "wrote"
	as "$U" ln -s /etc/shadow "$_nr/ctu/n9.yaml" 2>/dev/null &&
	    res N1ULINK "planted"
	nat_dir_is() {
		[ "$(stat -c '%g %a' "$_nr/ctu" 2>/dev/null)" = "$1" ]
	}
	nat_dir_after() {
		kill -HUP "$_vn"
		until_ok 10 nat_dir_is "$1"
		stat -c '%g %a' "$_nr/ctu" 2>&1
	}
	cp /etc/passwd "$W/passwd.keep"
	cp /etc/group "$W/group.keep"
	echo "ctw:x:64203:$U::/:/sbin/nologin" >> /etc/passwd
	res N1SHARED "$(nat_dir_after '0 700')"
	cp "$W/passwd.keep" /etc/passwd
	res N1BACK "$(nat_dir_after "$U 750")"
	sed -i "s/^ctu:x:$U:\$/ctu:x:$U:ctv/" /etc/group
	res N1MEMBERS "$(nat_dir_after '0 700')"
	cp "$W/group.keep" /etc/group
	sed -i "s/^ctu:x:$U:\$/ctux:x:$U:/" /etc/group
	res N1NOGROUP "$(nat_dir_after '0 700')"
	cp "$W/group.keep" /etc/group
	res N1BACK2 "$(nat_dir_after "$U 750")"
	res N1KEYS "$(sed -n 's/^  - lan0,mac=[^,]*,//p
	    s/^  - vmfull0,mac=[^,]*,addr=//p; s/^  - tcp/tcp/p' \
	    "$_nr/ctu/n1.yaml" 2>&1 | tr -d '"')"
	res N1NICS "$(as "$U" "$SWMTOOL" ct exec n1 ls /sys/class/net 2>&1)"
	res N1ADDR "$(as "$U" "$SWMTOOL" ct exec n1 cat /proc/net/fib_trie \
	    2>&1 | grep -cE '192\.0\.2\.50|10\.83\.87\.')"
	_lp=$(ip -o link show master lan0 | grep -c ' swmu')
	_np=$(ip -o link show master vmfull0 | grep -c ' swmu')
	res N1PORTS "$_lp $_np"
	sleep 2
	res N1LAID "$(grep -E 'forward|pinned' "$W/vmnat.out" | tail -2)"
	res NHOST "$(as "$U" "$W/place_poke" nat n1 /proc/self/ns/net 2>&1)"
	res NNONE "$(as "$U" "$W/place_poke" nat n1 - 2>&1)"
	res NSTRANGE "$(as "$N" "$W/place_poke" nat n1 - 2>&1)"
	res NOTHERS "$(as "$V" unshare -Un "$W/place_poke" nat n1 \
	    /proc/self/ns/net 2>&1)"
	res NLEASE "$(as "$U" "$W/place_poke" lease ctu n1 2>&1)"
	res NFILE "$(as "$U" "$W/place_poke" nat n1 /etc/hostname 2>&1)"
	setpriv --reuid="$U" --regid="$U" --clear-groups unshare -Un \
	    sleep 30 &
	_un=$!
	until_ok 5 test "$(readlink "/proc/$_un/ns/net" 2>/dev/null)" != \
	    "$(readlink /proc/self/ns/net)"
	res NTWO "$(as "$U" "$W/place_poke" nat2 n1 "/proc/$_un/ns/net" \
	    2>&1)"
	kill "$_un" 2>/dev/null
	wait "$_un" 2>/dev/null
	# A namespace of ctv's, its fd ctu's to send (opened here, held).
	setpriv --reuid="$V" --regid="$V" --clear-groups unshare -Un \
	    sleep 30 &
	_vn2=$!
	until_ok 5 test "$(readlink "/proc/$_vn2/ns/net" 2>/dev/null)" != \
	    "$(readlink /proc/self/ns/net)"
	res NVNS "$(as "$U" "$W/place_poke" natfd n1 5 \
	    5< "/proc/$_vn2/ns/net" 2>&1)"
	kill "$_vn2" 2>/dev/null
	wait "$_vn2" 2>/dev/null

	as "$U" "$SWMTOOL" ct stop n1 > "$W/n1stop.out" 2>&1
	# lan0: dhcp: vmnat's keeper, a lease from dhcp_serve.
	as "$U" "$SWMTOOL" ct create n3 img-1 tiny -n lan0 -a dhcp \
	    > "$W/n3.out" 2>&1
	res N3CREATE "$?"
	"$B/dhcp_serve" lan0 ok 30 40 > "$W/n3serve.out" 2>&1 &
	_ds=$!
	as "$U" "$SWMTOOL" ct start n3 > "$W/n3start.out" 2>&1
	res N3START "$?"
	until_ok 15 test -s /run/ct-users-net/ctu/n3.lease &&
	    res N3LEASE "$(cut -d' ' -f1 /run/ct-users-net/ctu/n3.lease)"
	as "$U" "$SWMTOOL" ct list -v > "$W/n3list.out" 2>&1
	as "$V" cat /run/ct-users-net/ctu/n3.lease > /dev/null 2>&1 ||
	    res N3VLEASE "no"
	res N3ADDR "$(as "$U" "$SWMTOOL" ct exec n3 cat /proc/net/fib_trie \
	    2>&1 | grep -c '10\.9\.0\.50')"
	res N3RESOLV "$(as "$U" "$SWMTOOL" ct exec n3 cat /etc/resolv.conf \
	    2>&1 | grep -m1 nameserver)"
	# A lease told, as a keeper once did: vmnat learns them itself.
	res NHLEASE "$(as "$CTUID" "$W/place_poke" lease ctu n3 2>&1)"
	# The keeper the ct user's, its engine its own uid: neither root.
	res N3KEEPUID "$(for _k in $(cat \
	    /sys/fs/cgroup/scrotwmos-ct-keepers/ctu.n3/cgroup.procs \
	    2>/dev/null); do awk '/^Uid:/ { print $2 }' "/proc/$_k/status"
	    done | sort -u)"
	cp "$CU/ctu/ct/log/ct-n3/current" "$W/n3log" 2>/dev/null
	as "$U" "$SWMTOOL" ct stop n3 > "$W/n3stop.out" 2>&1
	keep_gone() {
		[ ! -s /sys/fs/cgroup/scrotwmos-ct-keepers/ctu.n3/cgroup.procs ]
	}
	until_ok 10 keep_gone && res N3KEEPGONE "gone"
	kill "$_ds" "$_vn" 2>/dev/null
	wait "$_ds" "$_vn" 2>/dev/null

	# deny: refused while up; -f; a stray of u1's range outside its
	# cgroup, which the /proc scan kills
	_stray= _resp= _zp= _nsh= _uresp=
	if [ -n "${S1:-}" ]; then
		setpriv --reuid="$S1" --regid="$S1" --clear-groups sleep 1000 &
		_stray=$!
		# One that starts its child again when it is killed.
		setpriv --reuid="$S1" --regid="$S1" --clear-groups sh -c \
		    'trap "" TERM; while :; do sleep 1000 & wait; done' &
		_resp=$!
		# A zombie of the range's: its parent, root's, never reaps.
		sh -c "setpriv --reuid=$S1 --regid=$S1 --clear-groups true &
		    exec sleep 1000" &
		_zp=$!
	fi
	# ctu's own: a namespace fd of u1's init held, a respawner.
	_ini=$(awk -v p="$P1" '$1 == "PPid:" && $2 == p { print FILENAME }' \
	    /proc/[0-9]*/status 2>/dev/null | head -1 | cut -d/ -f3)
	res INIT "$_ini"
	# setpriv itself in the background, not as(): $! its pid, the
	# holder's, not a subshell's.
	setpriv --reuid="$U" --regid="$U" --clear-groups \
	    sh -c "exec 3< /proc/$_ini/ns/user; exec sleep 1000" \
	    2> "$W/nsh.err" &
	_nsh=$!
	setpriv --reuid="$U" --regid="$U" --clear-groups \
	    sh -c 'while :; do sleep 1000; done' &
	_uresp=$!
	# Polled till the holder has its fd: the user namespace's.
	until_ok 5 sh -c "ls -l /proc/$_nsh/fd/3 2>/dev/null | grep -q user:"
	res NSHELD "$(ls -l "/proc/$_nsh/fd/3" 2>/dev/null | grep -c user:)"
	# ctu points u1's supervise/control at a root file.
	_ctl=$CU/ctu/ct/sv.d/ct-u1/supervise/control
	as "$U" sh -c "rm -f $_ctl && ln -s $W/canary $_ctl"
	"$SWMTOOL" ct deny ctu > "$W/deny1.out" 2>&1
	res DENY1 "$?"
	"$SWMTOOL" ct deny ctu -f > "$W/deny2.out" 2>&1
	res DENY2 "$?"
	res CANARY "$(cat "$W/canary")"
	for _x in "$_stray" "$_resp" "$_nsh" "$_uresp"; do
		[ -n "$_x" ] && kill -0 "$_x" 2>/dev/null && res STRAY "alive $_x"
	done
	[ -z "$_stray" ] && res STRAY "none made"
	res ZOMBIE "$(in_range "${S1:-1}" | wc -l)"
	for _x in "$_stray" "$_resp" "$_zp" "$_nsh" "$_uresp"; do
		[ -n "$_x" ] && kill -9 "$_x" 2>/dev/null
		[ -n "$_x" ] && wait "$_x" 2>/dev/null
	done
	res P1LEFT "$(in_range "${S1:-1}") $(in_range "${S2:-1}")"
	res RETIRED "$(spent "${S1:-x}" "${S2:-x}")"
	res UGONE "$(grep -c '^ctu:' /etc/subuid /etc/subgid | tr '\n' ' ')"
	res UKEEP "$(grep -c '^ctu:100000:65536$' /etc/subuid /etc/subgid |
	    tr '\n' ' ')"
	for _p in "$CU/ctu.yaml" "$CU/ctu" /etc/sv/runsvdir-ctu \
	    /var/service/runsvdir-ctu "$CG/$U" /run/ct-users/ctu; do
		[ -e "$_p" ] && res LEFT "$_p"
	done
	# vmnat's start prunes: ctu's record and lease directories gone
	# with the deny, none left for a gid given again.
	nat_dirs_gone() {
		[ ! -e "$_nr/ctu" ] && [ ! -e /run/ct-users-net/ctu ]
	}
	"$SWMTOOL" vmnat > "$W/vmnat2.out" 2>&1 &
	_vn=$!
	until_ok 10 nat_dirs_gone && res NATGONE "gone"
	kill "$_vn" 2>/dev/null
	wait "$_vn" 2>/dev/null
	pgrep -u "$U" > /dev/null && res UPROCS "left"
	"$SWMTOOL" ct allow ctu > "$W/allow2.out" 2>&1
	res ALLOW2 "$?"
	until_ok 20 boot_up ctu "$U" || res BOOT2 "no"
	as "$U" "$SWMTOOL" ct create u3 img-1 tiny -n none > "$W/u3.out" 2>&1
	res U3CREATE "$?"
	res S3 "$(stat -c %u "$CU/ctu/roots/u3/root" 2>/dev/null)"

	# A create that waited on roots/'s lock behind a deny: the record
	# set aside meanwhile (deny's first step), it goes no further.
	flock -x "$CU/ctu/roots/.lock" sleep 30 &
	_lk=$!
	until_ok 5 sh -c "! flock -n -x $CU/ctu/roots/.lock true"
	as "$U" "$W/place_poke" good w2 img-1 > "$W/w2.out" 2>&1 &
	_w2=$!
	# Polled till the helper's child waits on the lock (/proc/locks'
	# "->": a blocked waiter), its record read before.
	until_ok 10 grep -q -- '->' /proc/locks
	mv "$CU/ctu.yaml" "$CU/ctu.yaml.held"
	kill "$_lk"
	wait "$_lk" 2>/dev/null
	wait "$_w2"
	mv "$CU/ctu.yaml.held" "$CU/ctu.yaml"
	res W2 "$(cat "$W/w2.out") $( [ -e "$CU/ctu/roots/w2" ] && echo made)"

	# A create cut between its rename and its claim: its root there,
	# its range still -'s, its client's files gone.  The name is free
	# again: the next create clears it, the old range spent.
	as "$U" "$SWMTOOL" ct create w3 img-1 tiny -n none > "$W/w3.out" 2>&1
	_s=$(stat -c %u "$CU/ctu/roots/w3/root" 2>/dev/null)
	for _f in /etc/subuid /etc/subgid; do
		sed -i "s/^ctu:$_s:65536$/-:$_s:65536/" "$_f"
	done
	rm -rf "$CU/ctu/ct/w3.yaml" "$CU/ctu/ct/w3.pass" "$CU/ctu/ct/w3.seed"
	as "$U" "$SWMTOOL" ct create w3 img-1 tiny -n none > "$W/w3b.out" 2>&1
	_rc=$?
	_sp=$(awk -F: -v s="$_s" '$1 == "-spent" && s >= $2 &&
	    s < $2 + $3 { n++ } END { print n + 0 }' /etc/subuid)
	res W3 "$_rc $( [ "$(stat -c %u "$CU/ctu/roots/w3/root" 2>/dev/null)" != \
	    "$_s" ] && echo new) $_sp"

	# The image's sum, as root's create checks it: a tampered image
	# and one with no sum refused for a user's create.
	as "$U" "$SWMTOOL" ct create t1 img-t tiny -n none > "$W/t1.out" 2>&1
	res T1 "$? $( [ -e "$CU/ctu/roots/t1" ] && echo made)"
	as "$U" "$SWMTOOL" ct create t2 img-n tiny -n none > "$W/t2.out" 2>&1
	res T2 "$? $( [ -e "$CU/ctu/roots/t2" ] && echo made)"

	# The power off's hook, fill's own: ctu's u3 up, its control a link
	# to a root file; the hook stops it as ctu, then kills the cgroup.
	as "$U" "$SWMTOOL" ct start u3 > "$W/u3start.out" 2>&1
	P3=$(cat /run/ct-users/ctu/u3/pid 2>/dev/null)
	_ctl=$CU/ctu/ct/sv.d/ct-u3/supervise/control
	as "$U" sh -c "rm -f $_ctl && ln -s $W/canary2 $_ctl"
	( . "$W/06-vm.sh" ) > "$W/hook.out" 2>&1
	res CANARY2 "$(cat "$W/canary2")"
	[ -n "$P3" ] && until_ok 10 eval "! kill -0 $P3 2>/dev/null" &&
	    res HOOKDOWN "down"
	sv status /var/service/ctplace 2>&1 | grep -q '^run: ' &&
	    res PLACEHOOK "run"

	# the end: both denied, nothing of theirs left
	# ctu's zombie keeps deny's kill as ctu signalling for its rounds;
	# root kills that child meanwhile (as a ctu process could): the
	# scan goes on.
	sh -c "setpriv --reuid=$U --regid=$U --clear-groups true &
	    exec sleep 1000" &
	_zu=$!
	( while :; do pkill -9 -u "$U" -x swmtool; done ) > /dev/null 2>&1 &
	_pk=$!
	"$SWMTOOL" ct deny ctu -f > "$W/deny3.out" 2>&1
	res DENY3 "$?"
	kill "$_pk" "$_zu" 2>/dev/null
	wait "$_pk" "$_zu" 2>/dev/null
	"$SWMTOOL" ct deny ctv -f > "$W/deny4.out" 2>&1
	res DENYEND "$(cat "$W/deny3.out" "$W/deny4.out" | grep -c denied)"
	res ENDCG "$(find "$CG" -mindepth 1 -type d 2>&1 | tr '\n' ' ')"

	# disk: the users' places on an XFS of the test's own, a loop file
	# in $W mounted prjquota over $CU, after the rest (ctu and ctv
	# denied).  allow -d: the cap, the place's id; a create past the
	# cap, and one of a size with no disk, refused; one in it its own
	# id, block and inode limits (the helper's); a write past it
	# refused (XFS says ENOSPC for a project's limit); past what is
	# left refused; a clone its own id and src's limit; a pre-quota
	# root's clone refused under the cap; the limits taken off and
	# laid again by ctq's next boot (userboot); as root of a namespace
	# over its own range, a project id change EINVAL, on the host the
	# root unreached; rm and deny clear the limits.
	if command -v mkfs.xfs > /dev/null 2>&1 &&
	    truncate -s 1G "$W/q.img" && mkfs.xfs -q -f "$W/q.img" &&
	    mount -o loop,prjquota "$W/q.img" "$CU"; then
		chmod 755 "$CU"
		cp "$B/test_ct" "$W/test_ct" && chmod 755 "$W/test_ct"
		QT="$W/test_ct"
		"$SWMTOOL" ct allow ctq -d 2G > "$W/qallow.out" 2>&1
		res QALLOW "$? $(sed -n 's/^disk: //p' "$CU/ctq.yaml" 2>&1)"
		"$SWMTOOL" ct allow ctq > "$W/qallow2.out" 2>&1
		res QALLOW2 "$? $(sed -n 's/^disk: //p' "$CU/ctq.yaml" 2>&1)"
		_pp=$((65536 + Q))
		res QPLACE "$("$QT" prj "$CU/ctq") $("$QT" prj "$CU/ctq/ct") \
		    $("$QT" prj "$CU/ctq/roots") $_pp \
		    $("$QT" quota "$CU" "$_pp" | cut -d' ' -f2)"
		as "$Q" "$SWMTOOL" ct create q1 img-1 tiny -n none -d 2G \
		    > "$W/q1.out" 2>&1
		res QCAP "$? $(grep -c 'past cap of 2147483648' \
		    "$W/q1.out")"
		printf 'memory: 256M\n' > \
		    /etc/scrotwmos/ct/recipes/sizes/nodisk.yaml
		as "$Q" "$SWMTOOL" ct create q2 img-1 nodisk -n none \
		    > "$W/q2.out" 2>&1
		res QNONE "$? $(grep -c 'no disk limit' "$W/q2.out")"
		as "$Q" "$SWMTOOL" ct create q3 img-1 tiny -n none \
		    > "$W/q3.out" 2>&1
		res Q3 "$? $(grep -c 'disk quota' "$W/q3.out")"
		_qs=$(stat -c %g "$CU/ctq/roots/q3" 2>/dev/null)
		_qp=$((${_qs:-0} / 65536))
		res Q3PRJ "$("$QT" prj "$CU/ctq/roots/q3/root") $_qp \
		    $(cat "$CU/ctq/roots/q3/disk" 2>&1) $("$QT" quota "$CU" \
		    "$_qp" | cut -d' ' -f2-3)"
		setpriv --reuid="${_qs:-1}" --regid="${_qs:-1}" --clear-groups \
		    dd if=/dev/zero of="$CU/ctq/roots/q3/root/big" bs=1M \
		    count=300 > "$W/qdd.out" 2>&1
		res QDD "$? $(grep -c 'No space left on device' "$W/qdd.out") \
		    $(stat -c %s "$CU/ctq/roots/q3/root/big" 2>&1)"
		rm -f "$CU/ctq/roots/q3/root/big"
		# 1G, 256M and 900M: past 2G.
		as "$Q" "$SWMTOOL" ct create q4 img-1 tiny -n none -d 900M \
		    > "$W/q4.out" 2>&1
		res QSUM "$? $(grep -c 'past cap' "$W/q4.out")"
		as "$Q" "$SWMTOOL" ct clone q3 q5 > "$W/q5.out" 2>&1
		_q5=$(stat -c %g "$CU/ctq/roots/q5" 2>/dev/null)
		_q5p=$((${_q5:-0} / 65536))
		res QCLONE "$? $(cat "$CU/ctq/roots/q5/disk" 2>&1) \
		    $("$QT" prj "$CU/ctq/roots/q5/root") $_q5p \
		    $("$QT" quota "$CU" "$_q5p" | cut -d' ' -f2)"
		# q5 as one made before quotas: no disk file, no clone of it.
		rm -f "$CU/ctq/roots/q5/disk"
		as "$Q" "$SWMTOOL" ct clone q5 q6 > "$W/q6.out" 2>&1
		res QOLD "$? $(grep -c 'made before disk limits' "$W/q6.out")"
		# The limits off, then ctq's next boot: laid again.
		"$QT" quota "$CU/ctq/roots/q3/root" "$_qp" 0 > /dev/null
		"$QT" quota "$CU/ctq" "$_pp" 0 > /dev/null
		res QBOOTOFF "$("$QT" quota "$CU" "$_qp" | cut -d' ' -f2) \
		    $("$QT" quota "$CU" "$_pp" | cut -d' ' -f2)"
		sv restart /var/service/runsvdir-ctq > /dev/null 2>&1
		until_ok 20 sh -c "[ \"\$('$QT' quota '$CU' $_qp |
		    cut -d' ' -f2)\" = 268435456 ] &&
		    [ \"\$('$QT' quota '$CU' $_pp | cut -d' ' -f2)\" = \
		    1073741824 ]" && res QBOOT "laid"
		# ctq's own user namespace, its range mapped at 0 (newuidmap,
		# its own lines).
		setpriv --reuid="$Q" --regid="$Q" --clear-groups \
		    unshare -U sleep 30 &
		_un=$!
		until_ok 5 sh -c "[ \"\$(readlink /proc/$_un/ns/user)\" != \
		    \"\$(readlink /proc/self/ns/user)\" ]"
		as "$Q" newuidmap "$_un" 0 "${_qs:-1}" 65536 &&
		    as "$Q" newgidmap "$_un" 0 "${_qs:-1}" 65536 ||
		    res QMAP "no"
		res QPRJNS "$(as "$Q" nsenter --user --target "$_un" \
		    --setuid 0 --setgid 0 "$QT" prj \
		    "$CU/ctq/roots/q3/root/etc" 0 2>&1)"
		kill "$_un" 2>/dev/null
		wait "$_un" 2>/dev/null
		res QPRJHOST "$(as "$Q" "$QT" prj \
		    "$CU/ctq/roots/q3/root/etc" 0 2>&1)"
		res QPRJKEPT "$("$QT" prj "$CU/ctq/roots/q3/root/etc")"
		# XFS frees a removed file's blocks in the background
		# (inodegc): a syncfs runs that first, so the count is whole.
		as "$Q" "$SWMTOOL" ct rm q3 > "$W/q3rm.out" 2>&1
		_rc=$?
		sync -f "$CU"
		res QRM "$_rc $("$QT" quota "$CU" "$_qp")"
		"$SWMTOOL" ct deny ctq -f > "$W/qdeny.out" 2>&1
		_rc=$?
		sync -f "$CU"
		res QDENY "$_rc $("$QT" quota "$CU" "$_pp") $("$QT" quota \
		    "$CU" "$_q5p")"
		umount -l "$CU"
	else
		res QSKIP "no XFS of a loop file here"
	fi
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=62

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
if [ "$(readlink /proc/self/ns/cgroup)" = "$(readlink /proc/1/ns/cgroup)" ]; then
	echo "test_ct_rootless: not in runbox; run it by make check-root" >&2
	exit 1
fi
for _p in unshare runsvdir runsv sv svlogd newuidmap newgidmap ldd \
    setpriv pgrep pkill flock chpst script nsenter; do
	command -v "$_p" > /dev/null 2>&1 || skip "no $_p"
done
[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
[ -x "$B/place_poke" ] || skip "no place_poke"
[ -x "$B/test_ct" ] || skip "no test_ct (its seal)"
[ -d /sys/fs/cgroup/scrotwmos-ct-users ] &&
    skip "a scrotwmos-ct-users is there already; refusing to run beside it"
for _i in $U $V $N $Q; do
	getent passwd "$_i" > /dev/null &&
	    skip "uid $_i is a user here; the test's users must be its own"
done

W=$(mktemp -d "${TMPDIR:-/tmp}/ctrootless.XXXXXX")
chmod 755 "$W"
cleanup() {
	trap : INT TERM HUP
	# The box's cgroups, children first: the namespaces' end killed
	# every process in them.
	find /sys/fs/cgroup/scrotwmos-ct-users -depth -type d \
	    -exec rmdir {} \; 2>/dev/null
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

cp "$SWMTOOL" "$W/swmtool" || skip "no copy of swmtool"
cp "$B/place_poke" "$W/place_poke" || skip "no copy of place_poke"
# The box's power off hook as fill writes it (test_vm_boot's way).
mkdir -p "$W/byol/tree" "$W/byol/root/etc/sv/swm-wl" \
    "$W/byol/root/etc/scrotwmos" "$W/byol/root/usr/lib/scrotwmos"
echo "0.0.2 2026-11-11" > "$W/byol/tree/VERSION"
printf "SWM_USER='alice'\nSWM_KEYBOARD='us'\n" > \
    "$W/byol/root/etc/sv/swm-wl/run"
printf 'modkey = Mod4\n' > "$W/byol/root/etc/scrotwmos/swm-wl.conf"
"$SWMTOOL" fill byol-update "$W/byol/tree" "$W/byol/root" \
    > "$W/byol.out" 2>&1 &&
    cp "$W/byol/root/etc/runit/shutdown.d/06-vm.sh" "$W/06-vm.sh" ||
    skip "no 06-vm.sh from fill byol-update"
timeout 600 unshare --mount --pid --net --fork --mount-proc \
    sh "$0" "$B" inner "$W"
[ -r "$W/res" ] || skip "the namespaces did not run"
. "$W/res"
[ "${MADE:-}" = no ] && skip "no image made of this host's programs"

# allow
if [ "${ALLOW:-}" = 0 ] &&
    [ "${REC:-}" = "0 644 uid: $U memory: 536870912 pids: 300" ] &&
    [ "${PLACE:-}" = "$CU/ctu 0 711 $CU/ctu/roots 0 711 $CU/ctu/ct $U 700 $CU/ctu/ct/sv $U 700" ] &&
    [ "${SVRUN:-}" = "/usr/local/bin/swmtool ct userboot ctu" ] &&
    [ "${PLACESV:-}" = run ] && [ "${ALLOWV:-}" = 0 ] &&
    [ "${NORANGE:-}" = 0 ]; then
	pass "allow: the record root's, the place's modes, the services; no range"
else
	cat "$W/allow.out" "$W/placesv.out" 2>/dev/null
	fail "allow: ${ALLOW:-?}, record '${REC:-}', place '${PLACE:-}'," \
	    "run '${SVRUN:-}', ct-place ${PLACESV:-down}, ranges ${NORANGE:-?}"
fi
if [ "${BOOT:-}" = up ] && [ "${RSVUID:-}" = "$U $U $U groups " ] &&
    [ "${RSVCG:-}" = "0::/scrotwmos-ct-users/$U/sv" ]; then
	pass "allow: runsvdir-ctu as ctu, no groups, in its uid's sv cgroup"
else
	fail "allow: runsvdir-ctu ${BOOT:-not up}, ids '${RSVUID:-}'," \
	    "cgroup ${RSVCG:-?}"
fi
if [ "${CGOWN:-}" = "$U $U $U" ] &&
    [ "${CGLIM:-}" = "536870912 300" ]; then
	pass "allow: the uid's cgroup delegated to ctu, the record's limits"
else
	fail "allow: cgroup owners '${CGOWN:-}', limits '${CGLIM:-}'"
fi
# create
if [ "${U1CREATE:-}" = 0 ] && [ "${U2CREATE:-}" = 0 ] &&
    [ "${S1:-}" = 1073807360 ] && [ "${S2:-}" = 1073872896 ] &&
    [ "${U1SUB:-}" = "/etc/subuid:1 /etc/subgid:1 " ] &&
    [ "${NONEW:-}" = none ]; then
	pass "create: by the helper, a new range each, ctu's lines, no .new left"
else
	cat "$W/u1.out" "$W/u2.out" "$W/roots.ls" 2>/dev/null
	fail "create: ${U1CREATE:-?} ${U2CREATE:-?}, ranges ${S1:-?}" \
	    "${S2:-?}, lines '${U1SUB:-}'"
fi
if [ "${U1FILES:-}" = "u1.yaml $U 644 u1.pass $U 600 u1.seed $U 555 u1.seed/user $U 444" ] &&
    [ "${U1RES:-}" = "nameserver 192.0.2.53" ]; then
	pass "create: the YAML, password and seed ctu's; the host's resolver"
else
	fail "create: files '${U1FILES:-}', resolver '${U1RES:-}'"
fi
if [ "${U1WRAP:-}" = "0 ${S1:-x} 710" ] && [ "${U1VREAD:-}" = refused ] &&
    [ "${U1UREAD:-}" = refused ]; then
	pass "create: its root in a wrapper, root's, the range's group," \
	    "0710: neither ctv nor ctu reaches it"
else
	fail "create: wrapper '${U1WRAP:-}', ctv ${U1VREAD:-read}, ctu" \
	    "${U1UREAD:-read}"
fi
if [ "${F1CREATE:-}" = 1 ] && grep -q "f1: no resolv.conf" "$W/f1.out" &&
    [ "${F1SUB:-}" = "/etc/subuid:1 /etc/subgid:1 " ] &&
    [ "${S4:-}" = 1074003968 ]; then
	pass "create: a failed one's range spent, never given again"
else
	cat "$W/f1.out" "$W/u4.out"
	fail "create: failed ${F1CREATE:-?}, its line '${F1SUB:-}', the next" \
	    "range ${S4:-?}"
fi
# run
if [ "${U1START:-}" = 0 ] && [ "${P1UID:-}" = "${S1:-x}" ] &&
    [ "${P1SECCOMP:-}" = 2 ] &&
    [ "${P1CG:-}" = "0::/scrotwmos-ct-users/$U/u1/ct" ] &&
    [ "${RUNUID:-}" = "$U" ]; then
	pass "run: through runsvdir-ctu, pid 1 the range's root, seccomp, its cgroup"
else
	cat "$W/u1start.out"
	fail "run: ${U1START:-?}, uid ${P1UID:-?}, seccomp ${P1SECCOMP:-?}," \
	    "${P1CG:-?}, run's uid ${RUNUID:-?}"
fi
if [ "${ID:-}" = 0 ] && [ "${NET:-}" = "lo " ]; then
	pass "run: exec as its root, lo alone (net none)"
else
	fail "run: id ${ID:-?}, net ${NET:-?}"
fi
# A seed file has no newline of its own: cat runs them together.
if [ "${SEEDED:-}" = "u1ctussh-ed25519 AAAActu ctu@box" ] &&
    [ "${SEEDMODE:-}" = "drwx------ 0 -r-------- 0" ]; then
	pass "run: the seed ctu's, copied in its root's alone, read by rc.local"
else
	fail "run: seeded '${SEEDED:-}', modes '${SEEDMODE:-}'"
fi
if [ "${LISTA:-}" = "ctu up" ] && [ "${ULISTA:-}" != 0 ] &&
    [ "${UTOP:-}" = up ] && [ "${ATOP:-}" = up ]; then
	pass "list -a, top -a: ctu's u1 beside root's, by its cgroup;" \
	    "-a root's alone; ctu's own top"
else
	cat "$W/lista.out" "$W/ulista.out"
	fail "list -a '${LISTA:-}', ctu's -a ${ULISTA:-?}, top" \
	    "'${UTOP:-}', top -a '${ATOP:-}'"
fi
if list_key "$W/list1.out" u1 state | grep -q '^up, pid ' &&
    [ "$(list_key "$W/list1.out" u1 net)" = none ] &&
    [ "${LIM:-}" = "268435456 64" ]; then
	pass "run: list as ctu, u1 up; the YAML's limits in its cgroup"
else
	cat "$W/list1.out"
	fail "run: limits '${LIM:-}'"
fi
if [ "${U2START:-}" = 0 ] && [ "${U2NET:-}" = host ] &&
    [ "${U2RES:-}" = "nameserver 192.0.2.53" ] && [ "${U2STOP:-}" = 0 ] &&
    [ "${U2CGGONE:-}" = gone ]; then
	pass "run: net host the host's namespace and resolver; stop, ct/ gone"
else
	cat "$W/u2start.out" "$W/u2stop.out"
	fail "run: host ${U2START:-?} ${U2NET:-own}, '${U2RES:-}', stop" \
	    "${U2STOP:-?}, cgroup ${U2CGGONE:-left}"
fi
# wire
[ "${BIG:-}" = "-1 one request per connection" ] &&
    pass "wire: bytes past a request refused" ||
    fail "wire: big: '${BIG:-}'"
[ "${GARB:-}" = "-1 not a request" ] &&
    pass "wire: garbage refused" || fail "wire: garbage: '${GARB:-}'"
[ "${SHORT:-}" = "-1 a short or slow request" ] &&
    pass "wire: a short request refused" || fail "wire: short: '${SHORT:-}'"
case ${SLOW:-} in
"-1 a short or slow request after 1"[0-2]" s")
	pass "wire: a slow request cut at the 10 s deadline" ;;
*)	fail "wire: slow: '${SLOW:-}'" ;;
esac
[ "${FLOOD:-}" = "-1 too many connections" ] &&
    pass "wire: a flood past 4 connections a uid refused" ||
    fail "wire: flood: '${FLOOD:-}'"
[ "${RATE:-}" = "-1 too many requests" ] &&
    pass "wire: past 30 requests a minute a uid refused" ||
    fail "wire: rate: '${RATE:-}'"
# res drops a quote: "container's" reads "containers".
if [ "${PNAME:-}" = "-1 not a containers name" ] &&
    [ "${PIMG:-}" = "-1 not an images name" ] &&
    [ "${NOIMG:-}" = "-1 img-9: no image" ] &&
    [ "${TAKEN:-}" = "-1 u1: taken" ]; then
	pass "wire: a path for a name or image, no image, a name taken: refused"
else
	fail "wire: '${PNAME:-}' '${PIMG:-}' '${NOIMG:-}' '${TAKEN:-}'"
fi
case ${NORECCLI:-} in
*"ctn: not allowed: swmtool ct allow ctn, by root"*) _cli=yes ;;
*) _cli=no ;;
esac
[ "${RFLOOD:-}" = "-1 not allowed" ] &&
    pass "wire: a range uid's flood refused before it takes a slot" ||
    fail "wire: a range uid's flood: '${RFLOOD:-}'"
if [ "${NOREC:-}" = "-1 not allowed" ] && [ $_cli = yes ] &&
    [ "${PLACEUP:-}" = run ]; then
	pass "wire: a user with no record refused, by the helper and the client"
else
	fail "wire: no record: '${NOREC:-}', client '${NORECCLI:-}'," \
	    "helper ${PLACEUP:-down}"
fi
# apart
if [ "${VLS:-}" = refused ] && [ "${VPASS:-}" = refused ] &&
    [ "${VCG:-}" = refused ] && [ "${VCG1:-}" = refused ]; then
	pass "apart: ctv cannot read ctu's ct/ or move into ctu's cgroups"
else
	fail "apart: ls ${VLS:-read}, pass ${VPASS:-read}, cgroup" \
	    "${VCG:-joined} ${VCG1:-joined}"
fi
if [ "${VSTART:-}" = 1 ] && [ "${VEXEC:-}" = 1 ] &&
    [ "${VSTOPU1:-}" = "still up" ]; then
	pass "apart: ctv's start, exec and stop of u1 are of ctv's own, none"
else
	cat "$W/vstart.out" "$W/vexec.out" "$W/vstop.out"
	fail "apart: start ${VSTART:-?}, exec ${VEXEC:-?}, u1 ${VSTOPU1:-stopped}"
fi
if [ "${VMAP:-0}" != 0 ]; then
	pass "apart: newuidmap refuses ctv ctu's range"
else
	cat "$W/vmap.out"
	fail "apart: ctv mapped ctu's range"
fi
if [ "${UR1:-}" = 1 ] && [ -z "${ULISTR1:-}" ]; then
	pass "apart: ctu cannot start root's r1, nor sees it listed"
else
	cat "$W/ur1.out" "$W/ulist.out"
	fail "apart: start r1 ${UR1:-?}, list ${ULISTR1:-}"
fi
if [ "${UBRIDGE:-}" = 0 ] && [ "${ZYAML:-}" = 0 ] && [ "${ZLINE:-}" = 1 ] &&
    [ "${ZMAC:-}" = 1 ] && grep -q "names its NICs. nets alone" "$W/zmac.out" &&
    [ "${UDEV:-}" = 1 ] && grep -q "a device bind: a user's mounts are nodev" \
    "$W/udev.out" &&
    [ "${UTEMP:-}" = 2 ]; then
	pass "apart: a user's bridge asked, one naming its MAC, device" \
	    "bind and --temp refused"
else
	cat "$W/ubr.out" "$W/zmac.out" "$W/udev.out" "$W/utemp.out"
	fail "apart: bridge ${UBRIDGE:-?} (mac/vmfull0 ${ZYAML:-?}), named" \
	    "MAC ${ZMAC:-?}, dev ${UDEV:-?}, temp ${UTEMP:-?}"
fi
if [ "${URM:-}" = "0 " ] &&
    [ "${URMRET:-}" = "/etc/subuid:1 /etc/subgid:1 " ]; then
	pass "rm: a user's rm of their own, its root gone, its range retired"
else
	cat "$W/urm.out"
	fail "rm: rm '${URM:-?}', retired '${URMRET:-}'"
fi
# clone
if [ "${C2CLONE:-}" = 0 ] && [ "${SC:-}" = 1074069504 ] &&
    [ "${C2SUB:-}" = "/etc/subuid:1 /etc/subgid:1 " ] &&
    [ "${C2OWN:-}" = 0 ] && [ "${C2FWD:-}" = 0 ]; then
	pass "clone: a user's clone, every file its new range's, no forward"
else
	cat "$W/c2.out"
	fail "clone: ${C2CLONE:-?}, range ${SC:-?}, record '${C2SUB:-}'," \
	    "not range's ${C2OWN:-?}, forwards ${C2FWD:-?}"
fi
if [ "${C2START:-}" = "0 0" ] &&
    [ "${C2UIDS:-}" = "${S2:-x} ${SC:-x} " ] && [ "${C9:-}" = "1 " ] &&
    grep -q "u2: up" "$W/c9.out"; then
	pass "clone: source and clone up at once, each its own range;" \
	    "a clone of one up refused"
else
	cat "$W/c2u2.out" "$W/c2start.out" "$W/c9.out"
	fail "clone: start '${C2START:-}', uids '${C2UIDS:-}', c9 '${C9:-}'"
fi
if [ "${C2RM:-}" = "0 " ] &&
    [ "${C2RET:-}" = "/etc/subuid:1 /etc/subgid:1 " ] &&
    [ -z "${C2LEFT:-}" ]; then
	pass "clone: the clone's rm, its root and files gone, range retired"
else
	cat "$W/c2rm.out"
	fail "clone: rm '${C2RM:-}', retired '${C2RET:-}', ${C2LEFT:-}"
fi
case "${C3:-}" in
"made 0"|"refused /etc/subuid:1 /etc/subgid:1 ") _c3ok=1 ;;
*) _c3ok= ;;
esac
if [ -n "$_c3ok" ] && [ "${C3LEAK:-}" = "0 0 700 0 644 swmsecret" ] &&
    [ -z "${C3NEW:-}" ]; then
	pass "clone: a source and copy flipped to links mid-clone:" \
	    "${C3:-}, no host file read or written"
else
	cat "$W/c3.out"
	fail "clone: hostile '${C3:-}', leak '${C3LEAK:-}', ${C3NEW:-}"
fi
if [ "${VRMU1:-}" = "-1 u1: no container" ] &&
    [ "${VCLU1:-}" = "-1 u1: no container" ] &&
    [ "${VRMCLI:-}" = "1 ${S1:-x}" ]; then
	pass "apart: ctv's rm and clone of ctu's u1 refused, u1 kept"
else
	cat "$W/vrm.out"
	fail "apart: rm '${VRMU1:-}', clone '${VCLU1:-}', cli '${VRMCLI:-}'"
fi
# net
if [ -z "${LAN0:-}" ] && [ "${ALLOWN:-}" = 0 ] &&
    [ "${RECN:-}" = "uid: $U memory: 536870912 pids: 300 ports:   - 18080 lan0:   - \"dhcp\"   - \"192.0.2.50/24 via 192.0.2.1\"" ] &&
    [ -z "${NATSOCK:-}" ]; then
	pass "net: allow -f -l, the grants in the record; vmnat's socket"
else
	cat "$W/allown.out" "$W/vmnat.out"
	fail "net: allow ${ALLOWN:-?}, record '${RECN:-}', lan0" \
	    "${LAN0:-made}, socket ${NATSOCK:-there}"
fi
if [ "${N1CREATE:-}" = 0 ] && [ "${N1PORT:-}" = 0 ] &&
    [ "${N1PORT2:-}" = 1 ] && grep -q "did not grant" "$W/n1p2.out" &&
    [ "${N1START:-}" = 0 ] &&
    [ "${N1REC:-}" = "0 711 0 750 0 644" ] &&
    echo "${N1KEYS:-}" | grep -qE '^addr=192\.0\.2\.50/24,via=192\.0\.2\.1 10\.83\.87\.[0-9]+ tcp:18080:80$' &&
    [ "${N1NICS:-}" = "eth0 eth1 lo" ] && [ "${N1ADDR:-0}" -ge 2 ] &&
    [ "${N1PORTS:-}" = "1 1" ]; then
	pass "net: n1 on both bridges by vmnat: root's record, its NICs," \
	    "addresses, swmu ports; the granted forward, the other refused"
else
	cat "$W/n1.out" "$W/n1p.out" "$W/n1p2.out" "$W/n1start.out" \
	    "$W/vmnat.out"
	fail "net: n1 create ${N1CREATE:-?}, ports ${N1PORT:-?}" \
	    "${N1PORT2:-?}, start ${N1START:-?}, record '${N1REC:-}'" \
	    "'${N1KEYS:-}', NICs '${N1NICS:-}' (${N1ADDR:-?}), swmu" \
	    "'${N1PORTS:-}'"
fi
if echo "${N1LAID:-}" | grep -q '1 forward' &&
    echo "${N1LAID:-}" | grep -q '2 guests pinned'; then
	pass "net: vmnat laid n1's forward and pinned both its ports"
else
	cat "$W/vmnat.out"
	fail "net: laid '${N1LAID:-}'"
fi
if [ "${NHOST:-}" = "-1 not the peers" ] &&
    [ "${NNONE:-}" = "-1 no net namespace sent" ] &&
    [ "${NSTRANGE:-}" = "-1 not allowed" ] &&
    [ "${NOTHERS:-}" = "-1 not allowed" ] &&
    [ "${NLEASE:-}" = "-1 no such request" ] &&
    [ "${NFILE:-}" = "-1 not a net namespace" ] &&
    [ "${NTWO:-}" = "-1 one fd at most" ] &&
    [ "${NVNS:-}" = "-1 not the peers" ]; then
	pass "net: the wire refuses the host's namespace, none, a file," \
	    "two fds, ctv's namespace sent by ctu, a stranger, ctv's for" \
	    "ctu's n1, a forged lease"
else
	cat "$W/vmnat.out"
	fail "net: host '${NHOST:-}', none '${NNONE:-}', stranger" \
	    "'${NSTRANGE:-}', ctv '${NOTHERS:-}', lease '${NLEASE:-}'," \
	    "file '${NFILE:-}', two '${NTWO:-}', ctv's ns '${NVNS:-}'"
fi
# The addresses of a block's nic lines, comma joined.
nic_ips() {
	list_key "$1" "$2" nic | sed 's/.*, ip //' | paste -s -d, -
}
N1UIP=$(nic_ips "$W/n1list.out" n1)
N3UIP=$(nic_ips "$W/n3list.out" n3)
if echo "${N1UIP:-}" | grep -qE '^192\.0\.2\.50,10\.83\.87\.[0-9]+$' &&
    [ "${N1VREC:-}" = no ] && [ "${N3UIP:-}" = 10.9.0.50 ] &&
    [ "${N3VLEASE:-}" = no ]; then
	pass "net: ctu's own list -v: n1's and n3's addresses from vmnat's" \
	    "record and lease, its group's; ctv reads neither"
else
	cat "$W/n1list.out" "$W/n3list.out"
	fail "net: ctu's list -v ip n1 '${N1UIP:-}', n3 '${N3UIP:-}';" \
	    "ctv read the record ${N1VREC:-yes}, the lease ${N3VLEASE:-yes}"
fi
if [ "${N1GID:-}" = "$U" ] && [ -z "${N1UWRITE:-}" ] &&
    [ -z "${N1ULINK:-}" ] && [ "${N1SHARED:-}" = "0 700" ] &&
    [ "${N1BACK:-}" = "$U 750" ] && [ "${N1MEMBERS:-}" = "0 700" ] &&
    [ "${N1NOGROUP:-}" = "0 700" ] && [ "${N1BACK2:-}" = "$U 750" ]; then
	pass "net: the record's directory ctu's group's, no file or link" \
	    "of ctu's in it; 0700 for a shared group, members, no own group"
else
	cat "$W/vmnat.out"
	fail "net: the record's directory gid ${N1GID:-?}," \
	    "ctu ${N1UWRITE:-} ${N1ULINK:-}; shared '${N1SHARED:-}'," \
	    "back '${N1BACK:-}', members '${N1MEMBERS:-}', no group" \
	    "'${N1NOGROUP:-}', back '${N1BACK2:-}'"
fi
if [ "${N3CREATE:-}" = 0 ] && [ "${N3START:-}" = 0 ] &&
    [ "${N3LEASE:-}" = "10.9.0.50/24" ] && [ "${N3ADDR:-0}" -ge 1 ] &&
    [ -n "${N3RESOLV:-}" ] &&
    [ "${NHLEASE:-}" = "-1 not allowed" ] &&
    echo " ${N3KEEPUID:-} " | grep -q " $CTUID " &&
    ! echo " ${N3KEEPUID:-} " | grep -q " 0 " &&
    [ "${N3KEEPGONE:-}" = gone ]; then
	pass "net: lan0: dhcp by vmnat's keeper, the ct user's: the" \
	    "lease, its record, the resolver; stopped, the keeper gone"
else
	cat "$W/n3.out" "$W/n3start.out" "$W/n3serve.out" "$W/vmnat.out" \
	    "$W/n3log"
	fail "net: n3 ${N3CREATE:-?} ${N3START:-?}, lease" \
	    "'${N3LEASE:-}' (${N3ADDR:-?}), resolver '${N3RESOLV:-}'," \
	    "keeper '${N3KEEPUID:-}' ${N3KEEPGONE:-left}, forged lease" \
	    "'${NHLEASE:-}'"
fi
# deny
if [ "${DENY1:-}" = 1 ] && grep -q "u1 up: stop it" "$W/deny1.out"; then
	pass "deny: refused while a container of theirs is up"
else
	cat "$W/deny1.out"
	fail "deny: ${DENY1:-?} while up"
fi
if [ "${DENY2:-}" = 0 ] && [ -z "${STRAY:-}" ] &&
    [ "${P1LEFT:-x}" = " " ] && [ -z "${UPROCS:-}" ]; then
	pass "deny -f: pid 1, the runs, strays, a respawner, a namespace" \
	    "fd's holder killed"
else
	cat "$W/deny2.out"
	fail "deny -f: ${DENY2:-?}, stray ${STRAY:-killed}, left" \
	    "'${P1LEFT:-}', ctu's ${UPROCS:-none}"
fi
if [ "${CANARY:-}" = canary ] && [ "${NSHELD:-}" = 1 ] &&
    [ "${ZOMBIE:-}" = 1 ]; then
	pass "deny -f: a supervise link to a root file not followed; a" \
	    "zombie of the range no matter"
else
	cat "$W/nsh.err" 2>/dev/null
	fail "deny -f: the root file '${CANARY:-}', ns fd held" \
	    "${NSHELD:-?} (init ${INIT:-?}), the range's left ${ZOMBIE:-?}"
fi
if [ "${RETIRED:-}" = "/etc/subuid:2 /etc/subgid:2 " ] &&
    [ "${UGONE:-}" = "/etc/subuid:1 /etc/subgid:1 " ] &&
    [ "${UKEEP:-}" = "/etc/subuid:1 /etc/subgid:1 " ] &&
    [ -z "${LEFT:-}" ] && [ "${NATGONE:-}" = gone ]; then
	pass "deny: its ranges retired in both files, useradd's line kept;" \
	    "record, place, service, cgroup, vmnat's directories gone"
else
	fail "deny: retired '${RETIRED:-}', ctu's '${UGONE:-}' (useradd's" \
	    "'${UKEEP:-}'), left ${LEFT:-}" \
	    "${NATGONE:-vmnat's directories left}"
fi
if [ "${ALLOW2:-}" = 0 ] && [ "${U3CREATE:-}" = 0 ] &&
    [ "${S3:-}" = 1074397184 ]; then
	pass "deny: allowed again, a new create's range past the retired"
else
	cat "$W/allow2.out" "$W/u3.out"
	fail "deny: again ${ALLOW2:-?}, create ${U3CREATE:-?}, range ${S3:-?}"
fi
if [ "${CANARY2:-}" = canary ] && [ "${HOOKDOWN:-}" = down ] &&
    [ "${PLACEHOOK:-}" = run ]; then
	pass "hook: a user's container stopped as them, its supervise link" \
	    "not followed; ctplace not a container's"
else
	cat "$W/hook.out" "$W/u3start.out"
	fail "hook: the root file '${CANARY2:-}', u3 ${HOOKDOWN:-up}," \
	    "ctplace ${PLACEHOOK:-down}"
fi
if [ "${W2:-}" = "-1 not allowed " ]; then
	pass "create: one that waited on roots/'s lock refused, the record gone"
else
	fail "create: after the lock: '${W2:-}'"
fi
if [ "${W3:-}" = "0 new 1" ]; then
	pass "create: a cut create's root, its range -'s, cleared and spent; the name free"
else
	cat "$W/w3.out" "$W/w3b.out"
	fail "create: a cut create's name: '${W3:-}'"
fi
if [ "${T1:-}" = "1 " ] &&
    grep -q "img-t: tree is not sum's: not used" "$W/t1.out" &&
    [ "${T2:-}" = "1 " ] && grep -q "img-n: no sum: not used" "$W/t2.out"
then
	pass "create: a tampered image and one with no sum refused"
else
	cat "$W/t1.out" "$W/t2.out"
	fail "create: tampered '${T1:-}', no sum '${T2:-}'"
fi
if [ "${DENY3:-}" = 0 ] &&
    grep -q "the kill as them was cut: the scan goes on" "$W/deny3.out"; then
	pass "deny: its kill as the user killed, the scan goes on"
else
	cat "$W/deny3.out"
	fail "deny: kill child killed: ${DENY3:-?}"
fi
if [ "${DENYEND:-}" = 2 ] && [ "${ENDCG-x}" = "" ]; then
	pass "leftover: both denied, no cgroup of a user's left"
else
	cat "$W/deny3.out" "$W/deny4.out"
	fail "leftover: denied ${DENYEND:-?}, cgroups '${ENDCG:-}'"
fi
# leftover, here, after the namespaces' end
_left=
for _i in $U $V $N; do
	[ -n "$(in_range "$_i" 1)" ] && _left="$_left $_i"
done
for _s in ${S1:-} ${S2:-} ${S3:-}; do
	[ -n "$(in_range "$_s")" ] && _left="$_left range$_s"
done
if [ -z "$_left" ]; then
	pass "leftover: no process of the test's users or ranges here"
else
	fail "leftover: processes of$_left"
fi
_cgl=$(find /sys/fs/cgroup/scrotwmos-ct-users -mindepth 1 -type d \
    2>/dev/null | head -3)
# The box's cgroups the namespaces made: emptied above, only the top.
if [ -z "$_cgl" ]; then
	pass "leftover: no cgroup below scrotwmos-ct-users"
else
	fail "leftover: cgroups $_cgl"
fi

# disk (doc/design-byol-containers.md, "A user's disk")
QL=268435456
if [ -n "${QSKIP:-}" ]; then
	skip_note "disk: $QSKIP" 9
else
	# shellcheck disable=SC2086
	set -- ${QPLACE:-}
	[ "${QALLOW:-}" = "0 2147483648" ] &&
	    [ "${QALLOW2:-}" = "0 2147483648" ] && [ $# = 8 ] &&
	    [ "$1 $2 $3 $4 $5 $6 $8" = "$7 1 $7 1 $7 0 1073741824" ] &&
	    pass "disk: allow -d the cap, kept by an allow without it; the place's id and 1G limit, no PROJINHERIT on roots/" ||
	    { cat "$W/qallow.out" "$W/qallow2.out"; fail "disk: allow: ${QALLOW:-?}, ${QALLOW2:-?}, place ${QPLACE:-?}"; }
	[ "${QCAP:-}" = "1 1" ] && [ "${QNONE:-}" = "1 1" ] &&
	    [ "${QSUM:-}" = "1 1" ] &&
	    pass "disk: the cap's sum refuses a create; a size with no disk refused" ||
	    { cat "$W/q1.out" "$W/q2.out" "$W/q4.out"; fail "disk: cap ${QCAP:-?}, none ${QNONE:-?}, sum ${QSUM:-?}"; }
	set -- ${Q3PRJ:-}
	[ "${Q3:-}" = "0 0" ] && [ $# = 6 ] && [ "$1" = "$3" ] &&
	    [ "$2" = 1 ] && [ "$4" = $QL ] && [ "$5" = $QL ] &&
	    [ "$6" = $((QL / 4096)) ] &&
	    pass "disk: a user's root its own id, block and inode limits, laid by the helper" ||
	    { cat "$W/q3.out"; fail "disk: q3: ${Q3:-?}, ${Q3PRJ:-?}"; }
	set -- ${QDD:-}
	[ $# = 3 ] && [ "$1" != 0 ] && [ "$2" -ge 1 ] && [ "$3" -lt $QL ] &&
	    pass "disk: a write past a user's root's limit refused (ENOSPC), short of it" ||
	    { cat "$W/qdd.out"; fail "disk: past the limit: ${QDD:-?}"; }
	set -- ${QCLONE:-}
	[ $# = 6 ] && [ "$1" = 0 ] && [ "$2" = $QL ] && [ "$3" = "$5" ] &&
	    [ "$4" = 1 ] && [ "$6" = $QL ] && [ "${QOLD:-}" = "1 1" ] &&
	    pass "disk: a user's clone its own id, src's limit; a pre-quota root's clone refused under the cap" ||
	    { cat "$W/q5.out" "$W/q6.out"; fail "disk: clone ${QCLONE:-?}, old ${QOLD:-?}"; }
	[ "$(echo ${QBOOTOFF:-})" = "0 0" ] && [ "${QBOOT:-}" = laid ] &&
	    pass "disk: the limits off, the user's next boot (userboot) lays the root's and the place's again" ||
	    fail "disk: userboot: off ${QBOOTOFF:-?}, ${QBOOT:-not laid}"
	[ -z "${QMAP:-}" ] && [ "${QPRJNS:-}" = "Invalid argument" ] &&
	    [ "${QPRJHOST:-}" = "Permission denied" ] &&
	    [ "$(echo ${QPRJKEPT:-})" = "$(echo ${Q3PRJ:-} | cut -d' ' -f1-2)" ] &&
	    pass "disk: the user as root of a namespace over its range: a project id change EINVAL; on the host the root unreached" ||
	    fail "disk: id change: map ${QMAP:-ok}, ns ${QPRJNS:-?}, host ${QPRJHOST:-?}, kept ${QPRJKEPT:-?}"
	[ "$(echo ${QRM:-})" = "0 0 0 0" ] &&
	    pass "disk: a user's rm clears the root's limits" ||
	    { cat "$W/q3rm.out"; fail "disk: rm: ${QRM:-?}"; }
	[ "$(echo ${QDENY:-})" = "0 0 0 0 0 0 0" ] &&
	    pass "disk: deny clears the place's and the roots' limits" ||
	    { cat "$W/qdeny.out"; fail "disk: deny: ${QDENY:-?}"; }
fi

tally_done
