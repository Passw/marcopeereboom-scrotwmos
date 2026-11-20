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
# test_ttd -- byol's time travel (doc/design-byol-timetravel.md): ttd,
# libtt's second host, on a store as the install makes it (swmtool store
# make), its root mapped as a byol's (swmstore-root) and the store at
# /swmdata, in a mount namespace of its own; swmtool tt asks it:
#   off       a fresh store: off, no point, a take refused
#   on        on, a take makes a point, the root's image cloned beside it
#   kept      the switch kept across ttd's restart (its record)
#   guard     a good point leaves no guard; ttd and its point child killed
#             in the suspend (point_hold): the guard resumes the root, the
#             next point is taken
#   orphan    ttd, then the bare tt, killed in the suspend, the point child
#             let live: it keeps the lock (a new ttd exits 1, a tt 3); let
#             go, it ends its point: no .part, the point whole
#   off       off deletes every point, a take refused again
#   full      under 1% free root.prev.img goes, then every point; under 5%
#             a take refused
#   bare      tt, no daemon: refused beside ttd or another tt, ttd beside
#             it; status, on, take, mount, umount, back, delete; its
#             record ttd's; killed in a point's suspend as ttd is
#   no KVM    /dev/kvm unopenable: ttd says no copy, its points go on
#   end       SIGTERM: ttd ends, the root not left suspended
# The place legs (nfs|smb|nfs-tt): the place made and its first copy;
# ttd (nfs) or the bare tt (nfs-tt) killed mid-copy, then a restore
# killed mid-copy: no VM, map or mount left, the next run makes it; the
# copy restored through ttvm and on the metal; no KVM: the status says
# no copies (nfs).
# usage: sh test_ttd.sh <builddir> [nfs|smb|nfs-tt]  (root)

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=67
# nfs|smb|nfs-tt: the place legs, under netplace_run (check-backup-vm):
# nfs ttd's copies in ttvm, smb and nfs-tt the bare tt's on the metal.
MODE=${2:-}
KIND=${MODE%-tt}	# the place's kind, as tt status says it
AMIB=64		# the root's file; a place leg's copy long enough to stop
case $MODE in
nfs)	PLAN=13 ;;
smb)	PLAN=10 ;;
nfs-tt)	PLAN=12 ;;
esac
[ -z "$MODE" ] || AMIB=512

BD=${1:?usage: test_ttd.sh <builddir> [nfs|smb|nfs-tt]}
SW=$BD/installer/swmtool
TTD=$BD/bin/ttd/ttd
TT=$BD/bin/tt/tt
EX=$BD/bin/swm-exchange/swm-exchange
PH=$BD/regress/point_hold	# a point held in its suspend

[ "$(id -u)" = 0 ] || skip "not root"
own_mounts "$@"
[ -x "$SW" ] && [ -x "$TTD" ] && [ -x "$TT" ] && [ -x "$EX" ] && [ -x "$PH" ] ||
    skip "not built"
for t in losetup dmsetup mkfs.xfs mountpoint flock; do
	command -v $t > /dev/null 2>&1 || skip "no $t"
done
! dmsetup info swmstore-root > /dev/null 2>&1 ||
    skip "a byol's root is mapped here (swmstore-root)"
[ -e /swmdata ] && ! [ -d /swmdata ] && skip "/swmdata is not a directory"
[ -e /run/ttd.sock ] && skip "a ttd runs here (/run/ttd.sock)"

W=$(mktemp -d "${TMPDIR:-/tmp}/ttd.XXXXXX") || exit 1
MADE=0
[ -d /swmdata ] || { mkdir /swmdata && MADE=1; }
PMADE=0
[ -d /points ] || { mkdir /points && PMADE=1; }
TMADE=0 VP= LB=0 KVM=0
TL=0
[ -e /run/tt.lock ] || TL=1	# ttd's and tt's lock, made by this test
L= TP= WP= PC= BP= RP= HP=	# PC BP RP HP: cleared once reaped or killed
boxed() {	# pid: a process of this test's box (runbox's cgroup: one
		# outside it sees its own cgroup above the box's root), so a
		# pid another process took since is never signalled
	case $(cat "/proc/$1/cgroup" 2>/dev/null) in
	""|0::/..*)	return 1 ;;
	esac
}
cleanup() {
	# A hold, a held point child, a bare tt or a restore of a leg that
	# failed: killed, and the root resumed, or each umount below waits.
	for _k in $HP $PC $BP $RP; do
		! boxed "$_k" || kill -KILL "$_k" 2>/dev/null
	done
	dmsetup info swmstore-root 2>/dev/null | grep -q "^State: *SUSPENDED" &&
	    dmsetup resume swmstore-root
	[ -n "$TP" ] && kill "$TP" 2>/dev/null && wait "$TP" 2>/dev/null
	# vmnat, its PID namespace's init: KILL to it, and unshare ends.
	[ -n "$VP" ] && { kill -KILL $(pgrep -P "$VP") 2>/dev/null
	    wait "$VP" 2>/dev/null; }
	umount /usr/lib/scrotwmos 2>/dev/null
	[ $KVM = 1 ] && umount /dev/kvm
	[ $LB = 1 ] && umount /usr/local/bin
	[ $TMADE = 1 ] && rmdir /usr/lib/scrotwmos
	[ -n "$WP" ] && { touch "$W/stop"; wait "$WP"; }
	umount "$W/root/boot/efi" 2>/dev/null
	umount "$W/root" 2>/dev/null
	umount "$W/esp" 2>/dev/null
	"$SW" store close swmstore /swmdata 2>/dev/null
	[ -n "$L" ] && losetup -d "$L"
	# A ttd that died left its socket: none was there before this test.
	rm -f /run/ttd.sock
	[ $TL = 1 ] && rm -f /run/tt.lock
	umount /points/* 2>/dev/null
	umount /points 2>/dev/null
	[ $PMADE = 1 ] && rmdir /points
	[ $MADE = 1 ] && rmdir /swmdata
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
mkdir -p "$W/root"
truncate -s 3G "$W/disk.img"
L=$(losetup --show -f "$W/disk.img") || fail "no loop"
"$SW" store make "$L" swmstore /swmdata 01234567-89ab-cdef-0123-456789abcdef \
    > "$W/make.log" 2>&1 && "$SW" store mount "$L" swmstore "$W/root" &&
    dd if=/dev/urandom of="$W/root/a" bs=1M count=$AMIB conv=fsync \
    status=none ||
    { sed 's/^/    /' "$W/make.log"; fail "no store"; tally_done; }
# The root's key (the disk key, decision 6), as ttd reads it: from its live
# mapping, into a file of this test's own for its attaches.
dmsetup table --showkeys swmstore-root | LC_ALL=C awk '{ h = "0123456789abcdef"
    for (i = 1; i < length($5); i += 2) printf "%c", (index(h, substr($5, i,
    1)) - 1) * 16 + index(h, substr($5, i + 1, 1)) - 1 }' \
    > "$W/root.key" && [ "$(wc -c < "$W/root.key")" -eq 64 ] ||
    { fail "no root key in the mapping"; tally_done; }
# The root as a byol's to its kernel hook (plan_preboot_hook), which tt
# back runs in a chroot of a staged root: the tools it runs, the box's,
# with their libraries; this swmtool as its /usr/local/bin/swmtool; a
# stand-in dracut (one that fails while /etc/dracut-fails is there);
# the stub, a kernel, its command line; the ESP a tmpfs ($W/esp, kept
# across the root's mounts) bound at the root's /boot/efi, in this test's
# own namespace.
mkdir -p "$W/root/boot/efi" "$W/root/dev" "$W/root/proc" "$W/root/sys" \
    "$W/root/run" "$W/root/usr/local/bin" "$W/root/etc/kernel" \
    "$W/root/etc/kernel.d/post-install" \
    "$W/root/usr/lib/scrotwmos/build/swmstub" "$W/root/usr/bin"
for _d in /bin /sbin /lib /lib64 /usr/sbin /usr/lib64; do
	[ -L "$_d" ] && ln -s "$(readlink "$_d")" "$W/root$_d"
done
put() {	# a file, and each library it loads, at its own path in the root
	for _f in "$1" $(ldd "$1" 2>/dev/null | grep -o '/[^ ]*'); do
		mkdir -p "$W/root${_f%/*}" && cp -L "$_f" "$W/root$_f"
	done
}
for _t in sh mountpoint mkdir flock rm sha256sum cmp cp sync mv sort tr \
    cat; do
	put "$(command -v $_t)"
done
put "$SW"
cp "$SW" "$W/root/usr/local/bin/swmtool"
cat > "$W/root/usr/bin/dracut" <<'DRACUT'
#!/bin/sh
[ ! -e /etc/dracut-fails ] || exit 1
eval "o=\${$#}"
echo initrd > "$o"
DRACUT
chmod 0755 "$W/root/usr/bin/dracut"
echo stub > "$W/root/usr/lib/scrotwmos/build/swmstub/byolstub.efi"
echo "root=/dev/mapper/swmstore-root rd.swm.store" \
    > "$W/root/etc/kernel/cmdline"
echo kernel > "$W/root/boot/vmlinuz-6.1.2_1"
sync
esp_on() {	mount --bind "$W/esp" "$W/root/boot/efi"; }
esp_off() {	umount "$W/root/boot/efi"; }
mkdir -p "$W/esp"
mount -t tmpfs -o size=8m tmpfs "$W/esp" && esp_on ||
    { fail "no tmpfs ESP"; tally_done; }
ESPV="$W/esp/EFI/scrotwmos/6.1.2_1/vmlinuz"

# A network place's copies run in ttvm (doc/design-byol-timetravel.md,
# "The tools"): KVM; ttd's tree, this checkout (its swm-vmm, the signed
# ttvm blob), at /usr/lib/scrotwmos in this test's own mount namespace;
# vmnat0 and its rules, ttvm's among them, by the service's swmtool
# vmnat in netplace_run's network namespace, in a PID namespace of its
# own (VP: unshare gone, it is).
if [ -n "$MODE" ]; then
	[ -c /dev/kvm ] || skip "no /dev/kvm: ttvm copies to the place"
	[ -d /usr/lib/scrotwmos ] || { mkdir -p /usr/lib/scrotwmos &&
	    TMADE=1; }
	mount --bind "$ROOT" /usr/lib/scrotwmos ||
	    { fail "the tree not at /usr/lib/scrotwmos"; tally_done; }
	# vmnat finds its bridge by /sys/class/net (VMNAT_SYS): the sysfs of
	# this network namespace, not the host's, mounted in this test's own
	# mount namespace, the box's cgroup2 again under it.
	mount -t sysfs sysfs /sys &&
	    mount -t cgroup2 -o nosuid,nodev,noexec cgroup2 /sys/fs/cgroup ||
	    { fail "no sysfs of this network namespace"; tally_done; }
	unshare --pid --kill-child "$SW" vmnat > "$W/vmnat.out" 2>&1 &
	VP=$!
	_i=0
	while ! grep -q NAT "$W/vmnat.out" && [ $_i -lt 100 ]; do
		sleep 0.1; _i=$((_i + 1))
	done
	grep -q NAT "$W/vmnat.out" ||
	    { sed 's/^/    /' "$W/vmnat.out"; fail "no vmnat0"; tally_done; }
fi

start() {	# ttd up: its log says so once its socket listens (a ttd
		# killed leaves its socket: the file alone says nothing); the
		# log of the ttd before it kept in ttd.all
	cat "$W/ttd.log" >> "$W/ttd.all" 2>/dev/null
	"$TTD" > "$W/ttd.log" 2>&1 &
	TP=$!
	until_line "ttd: up, the root" "$W/ttd.log" 5
}
stop() {
	kill "$TP" 2>/dev/null; wait "$TP" 2>/dev/null; TP=
}
points() {	# the points on the store
	ls /swmdata/images/tt/*/ 2>/dev/null | grep -c '^[0-9]\{8\}T[0-9][0-9]Z$'
}
tt_ask() {	# command: its answer in $W/out, asked again while a point
		# or copy runs (busy); its exit
	_i=0
	while "$SW" tt "$1" > "$W/out" 2>&1; _r=$?
	    [ $_r = 1 ] && grep -q "^refused: busy" "$W/out" && [ $_i -lt 60 ]
	do
		sleep 1; _i=$((_i + 1))
	done
	return $_r
}
tt_take() {	# a point taken: asked again while a point or copy runs
	tt_ask take && grep -q "^ok: a point is being taken" "$W/out"
}
tt_mount() {	# hour: mounted, its file there; the hour's own point may be
		# running (a new hour): busy, asked again
	_i=0
	while "$SW" tt mount "$1" > "$W/out" 2>&1; [ $? = 1 ] &&
	    grep -q "^refused: busy" "$W/out" && [ $_i -lt 60 ]; do
		sleep 1; _i=$((_i + 1))
	done
	grep -q "^ok: mounting it at /points/$1" "$W/out" &&
	    until_file "/points/$1/a" || return 1
	# libtt takes the mount child's answer at a tick after it
	_i=0
	while "$SW" tt status > "$W/st" 2>&1 &&
	    ! grep -q "^  $1  .*  mounted$" "$W/st" && [ $_i -lt 10 ]; do
		sleep 0.5; _i=$((_i + 1))
	done
	grep -q "^  $1  .*  mounted$" "$W/st"
}
until_file() {	# path: wait up to 30 s for it
	_i=0
	while [ ! -e "$1" ] && [ $_i -lt 60 ]; do sleep 0.5; _i=$((_i + 1)); done
	[ -e "$1" ]
}
until_gone() {	# path [s]: wait up to s (30) seconds for it to go
	_i=0
	while [ -e "$1" ] && [ $_i -lt $((${2:-30} * 2)) ]; do
		sleep 0.5; _i=$((_i + 1))
	done
	[ ! -e "$1" ]
}
until_points() {	# n: wait up to 60 s for n points
	_i=0
	while [ "$(points)" != "$1" ] && [ $_i -lt 120 ]; do
		sleep 0.5; _i=$((_i + 1))
	done
	[ "$(points)" = "$1" ]
}
until_line() {	# text file [s]: wait up to s (30) seconds for a line with it
	poll $((${3:-30} * 10)) grep -qF -- "$1" "$2"
}
state_is() {	# ACTIVE|SUSPENDED: the root's map in it
	dmsetup info swmstore-root | grep -q "^State: *$1"
}
until_state() {	# ACTIVE|SUSPENDED: wait up to 30 s for the root in it
	poll 300 state_is "$1"
}
procs() {	# name: its processes in this test's box
	for _p in $(pgrep -x "$1"); do
		! boxed "$_p" || echo "$_p"
	done
}
procs_are() {	# name n: n of its processes
	[ "$(procs "$1" | wc -l)" = "$2" ]
}
until_procs() {	# name n: wait up to 30 s for n of its processes
	poll 300 procs_are "$1" "$2"
}
traced() {	# pid tracer: pid traced by tracer, the tracer alive
	kill -0 "$2" 2>/dev/null &&
	    grep -q "^TracerPid:[[:space:]]*$2$" "/proc/$1/status"
}
stopped() {	# pid: stopped (SIGSTOP)
	grep -q "^State:[[:space:]]*T" "/proc/$1/status" 2>/dev/null
}
gone() {	# pid: ended (no process, or a zombie its parent has not reaped)
	[ ! -e "/proc/$1" ] ||
	    grep -q "^State:[[:space:]]*Z" "/proc/$1/status" 2>/dev/null
}
# A point held in its suspend: point_hold traces pid (ttd, or a bare tt
# stopped before its run) and stops the point child at the return of
# its DM_DEV_SUSPEND that suspends, the root's map then suspended.  The
# child's pid in PC; 1 when none came in 60 s.
hold() {
	PC=
	"$PH" "$1" 60 > "$W/held" &
	HP=$!
	poll 100 traced "$1" "$HP"
}
held() {	# the hold's end: PC its stopped child, the root suspended
	wait "$HP"; _r=$?; HP=
	[ $_r = 0 ] && PC=$(cat "$W/held") && [ -n "$PC" ] &&
	    poll 50 stopped "$PC" && state_is SUSPENDED
}

# --- off: a fresh store ---
start && pass "ttd up on the store's root" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "ttd did not start"; tally_done; }
"$SW" tt status > "$W/st" 2>&1
grep -qx "time travel: off" "$W/st" && grep -qx "points: 0" "$W/st" &&
    pass "a fresh store: off, no point" ||
    { sed 's/^/    /' "$W/st"; fail "a fresh store not off, or a point"; }
"$SW" tt take > "$W/out" 2>&1; rc=$?
[ $rc = 1 ] && grep -q "^refused: points are stopped" "$W/out" &&
    pass "off: a take refused, said, 1" ||
    { sed 's/^/    /' "$W/out"; fail "off: a take not refused (rc $rc)"; }

# --- on: a point ---
"$SW" tt on > "$W/out" 2>&1 && grep -q "^ok: time travel on" "$W/out" &&
    pass "tt on" || { sed 's/^/    /' "$W/out"; fail "tt on"; }
# On, ttd takes the hour's point at once: a take beside it is refused,
# busy.
"$SW" tt take > "$W/out" 2>&1
until_points 1 && pass "on: the hour's point taken" ||
    { sed 's/^/    /' "$W/out"; find /swmdata/images -maxdepth 3 |
    sed 's/^/    /'; fail "on: no point"; }

# --- nfs|smb|nfs-tt: a network share the place, dom0's server
# (netplace_run); a job killed mid-copy (-9) leaves nothing, the next
# run makes the copy ---
if [ -n "$MODE" ]; then
	case $KIND in
	nfs)	_w=$NETPLACE_NFS ;;
	*)	_w="smb://$NETPLACE_SMB_USER@${NETPLACE_SMB#smb://}" ;;
	esac
	maps() {	# the test's maps: the store's, the points', a restore's
		dmsetup ls | cut -f1 | grep '^sw\(mstore\|p-\|mrest\)' | sort
	}
	maps > "$W/maps"
	clean() {	# who: killed mid-copy, it left no VM or map, root up
		if until_procs swm-vmm 0 && until_procs tt 0 &&
		    dmsetup info swmstore-root | grep -q "^State: *ACTIVE" &&
		    maps | cmp -s - "$W/maps"; then
			pass "$MODE: $1 killed mid-copy: nothing left"
		else
			{ procs swm-vmm; procs tt; maps; } | sed 's/^/    /'
			fail "$MODE: $1 killed mid-copy: a VM or map left"
		fi
	}
	if [ "$MODE" = nfs ]; then
		# ttd's, in ttvm.  The hour's point may be running: busy,
		# asked again.
		_i=0
		while printf 'place-pw-1234\nplace-pw-1234\n' |
		    "$SW" tt place "$_w" > "$W/out" 2>&1; [ $? = 1 ] &&
		    grep -q "^refused: busy" "$W/out" && [ $_i -lt 60 ]; do
			sleep 1; _i=$((_i + 1))
		done
		grep -q "^ok: making the place at" "$W/out" &&
		    pass "$MODE: tt place took the share" ||
		    { sed 's/^/    /' "$W/out" "$W/ttd.log"
		    fail "$MODE: tt place"; }
		# Its first copy written, ttd killed: its VM dies with it
		# (PDEATHSIG); ttd again makes the copy at its start's round.
		until_line "the copy is being written" "$W/ttd.log" 300 &&
		    ! "$SW" tt status | grep -q "newest copy [0-9]" ||
		    { sed 's/^/    /' "$W/ttd.log"
		    fail "$MODE: no copy started"; }
		kill -KILL "$TP"; wait "$TP"; TP=
		clean ttd
		start || fail "$MODE: ttd again"
		_i=0
		while ! "$SW" tt status 2>&1 | grep -q \
		    "^place: $KIND .*, newest copy [0-9]" && [ $_i -lt 300 ]
		do
			sleep 1; _i=$((_i + 1))
		done
		"$SW" tt status > "$W/st" 2>&1
	elif [ "$MODE" = smb ]; then
		# The bare tt's, in its place child: ttd stopped, one run
		# makes the place and its first copy, then says the status.
		stop
		printf 'place-pw-1234\n%s\n' "$NETPLACE_SMB_PASS" |
		    "$TT" place "$_w" > "$W/st" 2>&1 &&
		    grep -q "^ok: making the place at" "$W/st" &&
		    pass "$MODE: the bare tt place took the share" ||
		    { sed 's/^/    /' "$W/st"; fail "$MODE: bare tt place"; }
		# tt copy again this hour: a place takes one copy an hour,
		# said; 0, it ended well.
		"$TT" copy > "$W/cp" 2>&1 &&
		    grep -q "^  last job: this hour's copy is there" "$W/cp" &&
		    pass "$MODE: bare tt copy: this hour's copy there, said" ||
		    { sed 's/^/    /' "$W/cp"; fail "$MODE: bare tt copy"; }
	else
		# The bare tt's over NFS: its place made, then killed as its
		# first copy is written; tt copy then makes it, on the metal.
		stop
		printf 'place-pw-1234\n' | "$TT" place "$_w" > "$W/pl" 2>&1 &
		BP=$!
		until_line "the copy is being written" "$W/pl" 300 &&
		    grep -q "^ok: making the place at" "$W/pl" &&
		    pass "$MODE: bare tt place: the share, its copy begun" ||
		    { sed 's/^/    /' "$W/pl"; fail "$MODE: bare tt place"; }
		kill -KILL "$BP"; wait "$BP"; BP=
		clean "the bare tt"
		"$TT" status 2>&1 |
		    grep -q "^place: nfs .*, newest copy none" ||
		    fail "$MODE: the bare tt's copy ended before its kill"
		"$TT" copy > "$W/st" 2>&1 &&
		    grep -q "^  last job: copied" "$W/st" &&
		    pass "$MODE: bare tt copy: the copy made on the metal" ||
		    { sed 's/^/    /' "$W/st"; fail "$MODE: bare tt copy"; }
	fi
	grep -q "^place: $KIND .*, newest copy [0-9]" "$W/st" &&
	    pass "$MODE: the place made, its first copy on it" ||
	    { sed 's/^/    /' "$W/st" "$W/ttd.log"; fail "$MODE: no copy"; }
	_c=$(sed -n "s/^place: $KIND .*, newest copy \([0-9TZ]*\)$/\1/p" \
	    "$W/st")
	pw() {	# the restore's secrets
		printf 'place-pw-1234\n'
		[ "$KIND" = nfs ] || printf '%s\n' "$NETPLACE_SMB_PASS"
	}
	# --- a restore killed mid-copy (-9), through ttvm (nfs) or on the
	# metal (nfs-tt): no VM left; its store, mapped and mounted in this
	# namespace (swmtool store restore unshares none), closed by the
	# install's teardown (store close): no map, mount or loop left ---
	if [ "$MODE" != smb ]; then
		_t=/usr/lib/scrotwmos
		[ "$MODE" = nfs ] || _t=-
		truncate -s 3G "$W/disk4.img"
		L4=$(losetup --show -f "$W/disk4.img")
		pw | "$SW" store restore "$L4" swmrest "$W/rest.store" "$_w" \
		    "$_c" "$_t" > "$W/rk" 2>&1 &
		RP=$!
		# Its copy begun (its .part in the new store), the restore
		# still running when it is killed.
		restoring() {
			ls "$W/rest.store/images/"*.part > /dev/null 2>&1 &&
			    kill -0 "$RP" 2>/dev/null
		}
		poll 600 restoring ||
		    { sed 's/^/    /' "$W/rk"; fail "$MODE: no restore begun"; }
		kill -KILL "$RP"; wait "$RP"; RP=
		if until_procs swm-vmm 0 &&
		    "$SW" store close swmrest "$W/rest.store" &&
		    maps | cmp -s - "$W/maps" &&
		    ! mountpoint -q "$W/rest.store" &&
		    ! losetup -a | grep -qF "$W/rest.store" &&
		    losetup -d "$L4"; then
			pass "$MODE: a restore killed, its store closed: clean"
		else
			{ sed 's/^/    /' "$W/rk"; procs swm-vmm; maps
			mountpoint "$W/rest.store"; losetup -a; } |
			    sed 's/^/    /'
			fail "$MODE: a restore killed mid-copy: a thing left"
			"$SW" store close swmrest "$W/rest.store" 2>/dev/null
			losetup -d "$L4" 2>/dev/null
		fi
	fi
	# --- restore: the copy pulled into a new store ---
	truncate -s 3G "$W/disk2.img"
	L2=$(losetup --show -f "$W/disk2.img") && pw |
	    "$SW" store restore "$L2" swmrest "$W/rest.store" "$_w" "$_c" \
	    /usr/lib/scrotwmos > "$W/out" 2>&1 &&
	    mkdir -p "$W/rest" &&
	    mount -o ro,nouuid /dev/mapper/swmrest-root "$W/rest" &&
	    cmp -s "$W/rest/a" "$W/root/a" &&
	    pass "$MODE: restore: its copy in a new store, the file kept" ||
	    { sed 's/^/    /' "$W/out"; fail "$MODE: restore"; }
	umount "$W/rest" 2>/dev/null
	"$SW" store close swmrest "$W/rest.store" 2>/dev/null
	[ -z "$L2" ] || losetup -d "$L2"
	# --- restore on the metal (tt restore's step, TREE "-"): the same
	# copy, read by a place child of the step's, no ttvm ---
	truncate -s 3G "$W/disk3.img"
	L3=$(losetup --show -f "$W/disk3.img") && pw |
	    "$SW" store restore "$L3" swmrest "$W/rest.store" "$_w" "$_c" - \
	    > "$W/out" 2>&1 && mkdir -p "$W/rest" &&
	    mount -o ro,nouuid /dev/mapper/swmrest-root "$W/rest" &&
	    cmp -s "$W/rest/a" "$W/root/a" &&
	    pass "$MODE: restore on the metal: its copy, the file kept" ||
	    { sed 's/^/    /' "$W/out"; fail "$MODE: restore on the metal"; }
	umount "$W/rest" 2>/dev/null
	"$SW" store close swmrest "$W/rest.store" 2>/dev/null
	[ -z "${L3:-}" ] || losetup -d "$L3"
	# --- no KVM (bin/ttd/main.c): its place kept, its status says no
	# copies, its points go on; /dev/kvm made unopenable as below ---
	if [ "$MODE" = nfs ]; then
		stop
		mount --bind /dev/kvm /dev/kvm && KVM=1 &&
		    mount -o remount,bind,nodev /dev/kvm && start &&
		    "$SW" tt status > "$W/st" 2>&1 &&
		    grep -q "^place: nfs " "$W/st" &&
		    grep -qx "  no copies: no KVM" "$W/st" &&
		    pass "$MODE: no KVM: the status says no copies" ||
		    { sed 's/^/    /' "$W/st"; fail "$MODE: no KVM: status"; }
		"$SW" tt delete > /dev/null 2>&1 && until_points 0 &&
		    tt_take && until_points 1 &&
		    pass "$MODE: no KVM: a point taken" ||
		    { sed 's/^/    /' "$W/out"
		    fail "$MODE: no KVM: no point"; }
	fi
	tally_done
	exit
fi
_p=$(ls -d /swmdata/images/tt/*/[0-9]*Z 2>/dev/null | head -n 1)
[ -n "$_p" ] && [ "$(stat -c %s "$_p")" = \
    "$(stat -c %s /swmdata/images/root.img)" ] &&
    pass "the point is a clone of the root's image, beside it" ||
    fail "no point beside the root's image"
# libtt lists a point at the tick after its rename: a second at most.
_i=0
while "$SW" tt status > "$W/st" 2>&1 && ! grep -qx "points: 1" "$W/st" &&
    [ $_i -lt 10 ]; do sleep 0.5; _i=$((_i + 1)); done
grep -qx "time travel: on" "$W/st" && grep -qx "points: 1" "$W/st" &&
    grep -q "^  [0-9]\{8\}T[0-9][0-9]Z  " "$W/st" &&
    pass "status: on, one point, its hour listed" ||
    { sed 's/^/    /' "$W/st"; fail "status after the point"; }
dmsetup info swmstore-root | grep -q "^State: *ACTIVE" &&
    pass "the root active after the point (resumed)" ||
    fail "the root left suspended after the point"
touch "$W/root/b" && pass "the root writes after the point" ||
    fail "the root does not write after the point"

# --- kept: the switch across a restart ---
stop
start && "$SW" tt status > "$W/st" 2>&1 &&
    grep -qx "time travel: on" "$W/st" && grep -qx "points: 1" "$W/st" &&
    pass "on and the point kept across ttd's restart" ||
    { sed 's/^/    /' "$W/st"; fail "the switch or the point lost"; }

# --- take: delete, then a point taken by tt take, a writer on the root ---
"$SW" tt delete > "$W/out" 2>&1 && grep -q "^ok: 1 points deleted" "$W/out" &&
    until_points 0 && pass "tt delete: the point gone" ||
    { sed 's/^/    /' "$W/out"; fail "tt delete"; }
# Each write's count in $W/wk once it is through: the point is asked
# once one is, and the writer is stopped two writes after the point.
( k=0; while [ ! -e "$W/stop" ]; do
	dd if=/dev/urandom of="$W/root/w.$((k % 4))" bs=1M count=16 \
	    conv=fsync status=none || echo "write $k failed"
	k=$((k + 1)); echo $k > "$W/wk.part" && mv "$W/wk.part" "$W/wk"
	done ) > "$W/writer.log" 2>&1 &
WP=$!
writes() {	# the writer's writes through
	cat "$W/wk" 2>/dev/null || echo 0
}
writes_are() {	# n: at least n writes through
	[ "$(writes)" -ge "$1" ]
}
until_writes() {	# n: wait up to 30 s for n writes through
	poll 300 writes_are "$1"
}
until_writes 1 || fail "the writer wrote nothing"
_a=$(date +%s)
tt_take && until_points 1 &&
    pass "tt take: a point, $(( $(date +%s) - _a )) s, under a writer" ||
    { sed 's/^/    /' "$W/out"; fail "tt take: no point"; }
until_writes $(( $(writes) + 2 )) &&
    pass "the writer writes on after the point" ||
    fail "the writer stopped after the point"
touch "$W/stop"; wait "$WP"; WP=
[ ! -s "$W/writer.log" ] && pass "the writer's every write went through" ||
    { sed 's/^/    /' "$W/writer.log"; fail "a write failed under the point"; }

# --- guard: the point's suspend guarded (mon_points.c point_guard) ---
# A good point leaves no guard: its point ends it after the resume.
until_procs ttd 1 && pass "a good point: no guard and no point child left" ||
    { procs ttd | sed 's/^/    /'; fail "a guard or point child left"; }
# Killed in the suspend: the point child held stopped with the root's
# map suspended, then it and ttd killed: the guard resumes the map.
"$SW" tt delete > /dev/null 2>&1 && until_points 0 && hold "$TP" &&
    tt_take && held &&
    pass "held: the point child stopped, the root suspended" ||
    { sed 's/^/    /' "$W/out"; fail "held: no point in its suspend"; }
kill -KILL "$TP" ${PC:-}; PC=
wait "$TP"; TP=
until_state ACTIVE &&
    until_line "resumed by the suspend's guard" "$W/ttd.log" &&
    pass "ttd and its point child killed: the guard resumed the root" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "the root left suspended"
    state_is SUSPENDED && dmsetup resume swmstore-root; }
until_procs ttd 0 && pass "killed: no guard and no point child left" ||
    { procs ttd | sed 's/^/    /'; fail "killed: a ttd process left"; }
touch "$W/root/c" && start && tt_take && until_points 1 &&
    until_procs ttd 1 &&
    pass "ttd again: the next point taken, the root written" ||
    { sed 's/^/    /' "$W/out" "$W/ttd.log"; fail "no point after the kill"; }

# --- orphan: ttd killed in a point's suspend, its point child let live.
# The child keeps the one-writer lock (/run/tt.lock): no ttd starts
# beside it.  Let go, it ends its point, and ttd then starts on a whole
# point, no .part left ---
"$SW" tt delete > /dev/null 2>&1 && until_points 0 && hold "$TP" &&
    tt_take && held && pass "orphan: the point child held in its suspend" ||
    { sed 's/^/    /' "$W/out"; fail "orphan: no point in its suspend"; }
kill -KILL "$TP"; wait "$TP"; TP=
"$TTD" > "$W/out" 2>&1; rc=$?
[ $rc = 1 ] && grep -q "a tt runs" "$W/out" && ! gone "${PC:-0}" &&
    pass "orphan: a new ttd refused beside its point child, 1" ||
    { sed 's/^/    /' "$W/out"; fail "orphan: a new ttd (rc $rc)"; }
[ -n "${PC:-}" ] && kill -CONT "$PC"
poll 300 gone "${PC:-0}" && PC= && state_is ACTIVE && until_procs ttd 0 &&
    pass "orphan let go: its point and its guard ended, the root active" ||
    { procs ttd | sed 's/^/    /'
    fail "orphan let go: it or its guard lives, or the root suspended"; }
_o=$(ls /swmdata/images/tt/*/ | grep '^[0-9]\{8\}T[0-9][0-9]Z$' | head -n 1)
start && [ "$(points)" = 1 ] && ! ls /swmdata/images/tt/*/*.part \
    > /dev/null 2>&1 && tt_mount "$_o" && cmp -s "/points/$_o/a" "$W/root/a" &&
    pass "orphan: ttd again, no .part, the point whole (its file the root's)" ||
    { sed 's/^/    /' "$W/out" "$W/ttd.log"; ls /swmdata/images/tt/*/ |
    sed 's/^/    /'; fail "orphan: ttd again, or the point not whole"; }
"$SW" tt umount "$_o" > /dev/null 2>&1 && until_gone "/points/$_o" ||
    fail "orphan: the point not unmounted"

# --- back: the next boot boots a point; undo; each boot as the initramfs ---
boot() {	# ttd down, the root unmapped, then as the initramfs: the
		# store mounted, swm-exchange, the root mapped; ttd up
	stop
	esp_off && umount "$W/root" && "$SW" store close swmstore /swmdata &&
	    mount -o noexec,nosuid,nodev "$L" /swmdata &&
	    "$EX" /swmdata/images && "$SW" store attach "$L" swmstore /swmdata \
	    "$W/root.key" &&
	    "$SW" store mount "$L" swmstore "$W/root" && esp_on && start
}
_h=$(ls /swmdata/images/tt/*/ | grep '^[0-9]\{8\}T[0-9][0-9]Z$' | head -n 1)
echo after > "$W/root/after" &&
    echo kernel-after > "$W/root/boot/vmlinuz-6.1.2_1" && sync
"$SW" tt back "$_h" > "$W/out" 2>&1 &&
    grep -q "^ok: the next boot boots the point $_h" "$W/out" &&
    [ -f /swmdata/images/root.next.img ] && pass "tt back: the point staged" ||
    { sed 's/^/    /' "$W/out"; fail "tt back"; }
[ "$(cat "$ESPV" 2>/dev/null)" = kernel ] &&
    pass "tt back: the staged root's hook laid its kernels on the ESP" ||
    { sed 's/^/    /' "$W/out"; fail "tt back: the ESP not the staged root's"; }
"$SW" tt back "$_h" > "$W/out" 2>&1; rc=$?
[ $rc = 1 ] && grep -q "^refused: a rollback is staged already" "$W/out" &&
    pass "a second tt back refused: one is staged" ||
    { sed 's/^/    /' "$W/out"; fail "a second tt back (rc $rc)"; }
"$SW" store cancel "$L" swmstore /swmdata &&
    [ ! -e /swmdata/images/root.next.img ] &&
    "$SW" tt back "$_h" > "$W/out" 2>&1 &&
    pass "the update's cancel: the stage gone, a tt back then staged" ||
    { sed 's/^/    /' "$W/out"; fail "store cancel"; }
# A stage a power cut stopped: its .part, which the boot removes.
: > /swmdata/images/root.next.img.part
boot && [ ! -e "$W/root/after" ] && [ -f "$W/root/a" ] &&
    pass "the next boot: the root is the point, the file after it gone" ||
    fail "the next boot did not roll back"
[ -f /swmdata/images/root.prev.img ] && [ ! -e /swmdata/images/root.next.img ] &&
    [ ! -e /swmdata/images/root.next.img.part ] &&
    pass "the root before kept as root.prev.img, the cut stage gone" ||
    fail "no root.prev.img, or a root.next.img or its .part left"
_s=$(stat -c %i /swmdata/images/root.img)
stop
esp_off; umount "$W/root"; "$SW" store close swmstore /swmdata
mount -o noexec,nosuid,nodev "$L" /swmdata && "$EX" /swmdata/images &&
    [ "$(stat -c %i /swmdata/images/root.img)" = "$_s" ] &&
    pass "swm-exchange again: nothing changed" ||
    fail "swm-exchange again changed the root"
umount /swmdata
"$SW" store open "$L" swmstore /swmdata "$W/root.key" &&
    "$SW" store mount "$L" swmstore \
    "$W/root" && esp_on && start
"$SW" tt back undo > "$W/out" 2>&1 && boot && [ -f "$W/root/after" ] &&
    pass "tt back undo: the next boot, the file after the point back" ||
    { sed 's/^/    /' "$W/out"; fail "tt back undo"; }

# A staged root whose kernels fail (its dracut does): the running root's
# laid again, the stage cancelled.
"$SW" tt delete > "$W/out" 2>&1 && until_points 0 &&
    touch "$W/root/etc/dracut-fails" &&
    echo kernel-fails > "$W/root/boot/vmlinuz-6.1.2_1" && sync &&
    tt_take && until_points 1 &&
    rm "$W/root/etc/dracut-fails" && echo kernel-now > \
    "$W/root/boot/vmlinuz-6.1.2_1" && sync
_h=$(ls /swmdata/images/tt/*/ | grep '^[0-9]\{8\}T[0-9][0-9]Z$' | head -n 1)
_i=0
while :; do
	"$SW" tt back "$_h" > "$W/out" 2>&1; rc=$?
	[ $rc = 1 ] && grep -q "^refused: busy" "$W/out" && [ $_i -lt 60 ] ||
	    break
	sleep 1; _i=$((_i + 1))
done
[ $rc = 1 ] && grep -q "the rollback cancelled" "$W/out" &&
    [ ! -e /swmdata/images/root.next.img ] &&
    [ "$(cat "$ESPV" 2>/dev/null)" = kernel-now ] &&
    pass "kernels that fail: the root's laid again, the stage cancelled" ||
    { sed 's/^/    /' "$W/out"; fail "kernels that fail (rc $rc)"; }

# --- mount: the point at /points/<hour>, read-only; off waits for it ---
_h=$(ls /swmdata/images/tt/*/ | grep '^[0-9]\{8\}T[0-9][0-9]Z$' | head -n 1)
tt_mount "$_h" && pass "tt mount: the point at /points/$_h" ||
    { sed 's/^/    /' "$W/out" "$W/ttd.log"; fail "tt mount"; }
cmp -s "/points/$_h/a" "$W/root/a" &&
    pass "the mounted point holds the root's file as it was" ||
    fail "the mounted point's file differs or is missing"
! touch "/points/$_h/x" 2>/dev/null && ! touch /points/x 2>/dev/null &&
    pass "the point and /points are read-only" ||
    fail "the point or /points is writable"
grep -q "^  $_h  .*  mounted$" "$W/st" && pass "status: the point mounted" ||
    { sed 's/^/    /' "$W/st"; fail "status does not say mounted"; }
stop
start && [ ! -e "/points/$_h/a" ] && tt_mount "$_h" &&
    pass "ttd again: the old mount detached, the point mounted anew" ||
    { sed 's/^/    /' "$W/out" "$W/ttd.log"; fail "ttd again, a mount"; }

# --- off: every point deleted, once none is mounted ---
# Off acts at once: its tick sees the mount and says, within 5 s, that
# it keeps the points.
_n=$(points)
"$SW" tt off > "$W/out" 2>&1 && grep -q "^ok: time travel off, its $_n points \
deleted once its point is unmounted" "$W/out" &&
    until_line "off: a point is mounted; the points go once it is unmounted" \
    "$W/ttd.log" 5 && [ "$(points)" = "$_n" ] &&
    pass "off with a point mounted: the off rule kept the points" ||
    { sed 's/^/    /' "$W/out" "$W/ttd.log"; fail "off with a point mounted"; }
"$SW" tt umount "$_h" > "$W/out" 2>&1 && until_gone "/points/$_h" &&
    until_points 0 && pass "tt umount: the point gone, then every point" ||
    { sed 's/^/    /' "$W/out" "$W/ttd.log"; fail "tt umount, or a point kept"; }
"$SW" tt take > "$W/out" 2>&1; rc=$?
[ $rc = 1 ] && pass "off again: a take refused" ||
    fail "off again: a take not refused (rc $rc)"
stop
start && "$SW" tt status > "$W/st" 2>&1 &&
    grep -qx "time travel: off" "$W/st" &&
    pass "off kept across ttd's restart" ||
    { sed 's/^/    /' "$W/st"; fail "off lost across the restart"; }

# --- trim: what the root deleted back to the store, at ttd's first pass ---
stop
dd if=/dev/urandom of="$W/root/t" bs=1M count=256 conv=fsync status=none &&
    rm "$W/root/t" && sync
_u=$(df --output=used -B1M /swmdata | tail -n 1)
start
_i=0
while [ "$(df --output=used -B1M /swmdata | tail -n 1)" -gt $((_u - 200)) ] &&
    [ $_i -lt 40 ]; do
	sleep 0.5; _i=$((_i + 1))
done
[ "$(df --output=used -B1M /swmdata | tail -n 1)" -le $((_u - 200)) ] &&
    grep -q "FITRIM: [0-9]* MiB of free space trimmed in" "$W/ttd.log" &&
    pass "trim: a deleted file's 256 MiB back to the store" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "trim: the store kept them"; }

# --- full: the space rule (decision 5, lib/libtt/tt.c monitor_points_room,
# libsession's points_room): under 1% free the root before the rollback
# goes first, then, still under 1%, every point; under 5%, no new point ---
room() {	# size|avail: the store's, in bytes
	df --output="$1" -B1 /swmdata | tail -n 1
}
fill_to() {	# hundredths of a per cent: /swmdata/fill grown to leave that
	_f=$(stat -c %s /swmdata/fill 2>/dev/null || echo 0)
	_d=$(( $(room avail) - $(room size) / 10000 * $1 ))
	if [ "$_d" -gt 0 ]; then
		fallocate -o "$_f" -l "$_d" /swmdata/fill
	else
		truncate -s $((_f + _d)) /swmdata/fill
	fi && sync
}
room_is() {	# hundredths of a per cent: at least that free
	[ "$(room avail)" -ge $(( $(room size) / 10000 * $1 )) ]
}
until_room() {	# hundredths of a per cent: wait up to 30 s for that free
	poll 300 room_is "$1"
}
"$SW" tt on > /dev/null 2>&1 && tt_take && until_points 1 &&
    pass "full: on, a point taken" || fail "full: no point"
[ -f /swmdata/images/root.prev.img ] && fill_to 50 &&
    until_gone /swmdata/images/root.prev.img 90 &&
    [ -f /swmdata/images/root.img ] &&
    pass "full: the root before the rollback deleted, the root kept" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "full: root.prev.img kept"; }
# The room read again at the next tick, or at the next minute's check
# once the fill takes back what root.prev.img freed.
fill_to 50 && until_line "the store is under 1% free: every point goes" \
    "$W/ttd.log" 90 && until_points 0 && [ -f /swmdata/images/root.img ] &&
    pass "full: still under 1%, every point deleted, the root kept" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "full: a point kept under 1%"; }
# Shrunk to 3% free, never past 5% on the way: on, a take refused.
fill_to 300 && until_room 200 && tt_ask take; rc=$?
[ $rc = 1 ] && grep -q "^refused: the disk is nearly full: no point" \
    "$W/out" && [ "$(points)" = 0 ] &&
    pass "under 5% free: a take refused, said, no point" ||
    { sed 's/^/    /' "$W/out"; fail "under 5% free: a take (rc $rc)"; }
rm -f /swmdata/fill
"$SW" tt off > /dev/null 2>&1 && until_points 0 ||
    fail "full: off, a point left"

# --- bare: tt, no daemon, no VM (doc/design-byol-timetravel.md, "The
# tools"): one writer, its verbs, its record ttd's ---
"$TT" status > "$W/out" 2>&1; rc=$?
[ $rc = 3 ] && grep -q "ttd runs: swmtool tt is its way in" "$W/out" &&
    pass "bare tt beside ttd: refused, 3" ||
    { sed 's/^/    /' "$W/out"; fail "bare tt beside ttd (rc $rc)"; }
stop
flock /run/tt.lock "$TT" status > "$W/out" 2>&1; rc=$?
[ $rc = 3 ] && grep -q "ttd or another tt runs" "$W/out" &&
    pass "bare tt beside another: refused, 3" ||
    { sed 's/^/    /' "$W/out"; fail "bare tt beside another (rc $rc)"; }
flock /run/tt.lock "$TTD" > "$W/out" 2>&1; rc=$?
[ $rc = 1 ] && grep -q "a tt runs" "$W/out" && [ ! -S /run/ttd.sock ] &&
    pass "ttd beside a bare tt: refused" ||
    { sed 's/^/    /' "$W/out"; fail "ttd beside a bare tt (rc $rc)"; }
"$TT" status > "$W/st" 2>&1 && grep -qx "time travel: off" "$W/st" &&
    grep -qx "points: 0" "$W/st" && pass "bare tt status: ttd's record, off" ||
    { sed 's/^/    /' "$W/st"; fail "bare tt status"; }
"$TT" on > "$W/out" 2>&1 && grep -q "^ok: time travel on" "$W/out" &&
    [ "$(points)" = 0 ] && pass "bare tt on: on, no point unasked" ||
    { sed 's/^/    /' "$W/out"; fail "bare tt on"; }
echo bare > "$W/root/bare" && echo kernel-point > \
    "$W/root/boot/vmlinuz-6.1.2_1" && sync
"$TT" take > "$W/out" 2>&1 && grep -q "^ok: a point is being taken" \
    "$W/out" && [ "$(points)" = 1 ] &&
    dmsetup info swmstore-root | grep -q "^State: *ACTIVE" &&
    pass "bare tt take: the point made by the run's end, the root active" ||
    { sed 's/^/    /' "$W/out"; fail "bare tt take"; }
_h=$(ls /swmdata/images/tt/*/ | grep '^[0-9]\{8\}T[0-9][0-9]Z$' | head -n 1)
"$TT" mount "$_h" > "$W/out" 2>&1 &&
    grep -q "^ok: mounting it at /points/$_h" "$W/out" &&
    cmp -s "/points/$_h/bare" "$W/root/bare" &&
    pass "bare tt mount: the point at /points/$_h after the run" ||
    { sed 's/^/    /' "$W/out"; fail "bare tt mount"; }
"$TT" umount "$_h" > "$W/out" 2>&1 && grep -q "^ok: /points/$_h unmounted" \
    "$W/out" && [ ! -e "/points/$_h" ] &&
    ! dmsetup ls | grep -q "^swp-" &&
    pass "bare tt umount: the point and its map gone" ||
    { sed 's/^/    /' "$W/out"; dmsetup ls | sed 's/^/    /'
    fail "bare tt umount"; }
# tt back's kernels: swmtool's (swmtool store kernels), as a byol has it.
mount -t tmpfs -o size=64m tmpfs /usr/local/bin && LB=1 && cp "$SW" \
    /usr/local/bin/swmtool && echo kernel-bare > \
    "$W/root/boot/vmlinuz-6.1.2_1" && sync &&
    "$TT" back "$_h" > "$W/out" 2>&1 &&
    grep -q "^ok: the next boot boots the point $_h" "$W/out" &&
    [ -f /swmdata/images/root.next.img ] &&
    [ "$(cat "$ESPV" 2>/dev/null)" = kernel-point ] &&
    pass "bare tt back: the point staged, its kernels on the ESP" ||
    { sed 's/^/    /' "$W/out"; fail "bare tt back"; }
"$SW" store cancel "$L" swmstore /swmdata
umount /usr/local/bin && LB=0
# A place's password the restore's console cannot type: refused, by
# libtt, for every front.
printf 'pl\303\244ce-pw\n' | "$TT" place nfs:192.0.2.1:/tt > "$W/out" 2>&1
rc=$?
[ $rc = 1 ] && grep -q "^refused: the place's password: 1 to 128 printable" \
    "$W/out" && pass "bare tt place: a password not ASCII refused" ||
    { sed 's/^/    /' "$W/out"; fail "bare tt place: not ASCII (rc $rc)"; }
"$TT" delete > "$W/out" 2>&1 && grep -q "^ok: 1 points deleted" "$W/out" &&
    [ "$(points)" = 0 ] && pass "bare tt delete: no point, none retaken" ||
    { sed 's/^/    /' "$W/out"; fail "bare tt delete"; }
# The bare tt killed in a point's suspend: held as ttd's was (the run
# stopped before it starts, so the hold traces it from its first fork),
# then it and its point child killed: the guard resumes the root.
sh -c 'kill -STOP $$; exec "$0" take' "$TT" > "$W/bare.out" 2>&1 &
BP=$!
poll 50 stopped "$BP" && hold "$BP" && kill -CONT "$BP" && held &&
    pass "bare tt held: the point child stopped, the root suspended" ||
    { sed 's/^/    /' "$W/bare.out"; fail "bare tt held: no suspend"; }
kill -KILL "$BP" ${PC:-}; PC=
wait "$BP"; BP=
until_state ACTIVE &&
    until_line "resumed by the suspend's guard" "$W/bare.out" &&
    until_procs tt 0 && ! dmsetup ls | grep -q "^swp-" &&
    pass "bare tt and its point child killed: the root resumed, none left" ||
    { sed 's/^/    /' "$W/bare.out"; procs tt | sed 's/^/    /'
    fail "bare tt killed: the root suspended or a process left"
    state_is SUSPENDED && dmsetup resume swmstore-root; }
"$TT" take > "$W/out" 2>&1 && [ "$(points)" = 1 ] &&
    pass "bare tt again: the next point taken" ||
    { sed 's/^/    /' "$W/out"; fail "bare tt: no point after the kill"; }
# The same with the bare tt: killed in its point's suspend, its point
# child let live; a new tt refused, 3, until the child ends its point.
"$TT" delete > /dev/null 2>&1
sh -c 'kill -STOP $$; exec "$0" take' "$TT" > "$W/bare.out" 2>&1 &
BP=$!
poll 50 stopped "$BP" && hold "$BP" && kill -CONT "$BP" && held &&
    pass "bare orphan: the point child held in its suspend" ||
    { sed 's/^/    /' "$W/bare.out"; fail "bare orphan: no suspend"; }
kill -KILL "$BP"; wait "$BP"; BP=
"$TT" status > "$W/out" 2>&1; rc=$?
[ $rc = 3 ] && grep -q "ttd or another tt runs" "$W/out" &&
    ! gone "${PC:-0}" &&
    pass "bare orphan: a new tt refused beside its point child, 3" ||
    { sed 's/^/    /' "$W/out"; fail "bare orphan: a new tt (rc $rc)"; }
[ -n "${PC:-}" ] && kill -CONT "$PC"
poll 300 gone "${PC:-0}" && PC= && state_is ACTIVE && until_procs tt 0 &&
    "$TT" status > "$W/out" 2>&1 && [ "$(points)" = 1 ] &&
    ! ls /swmdata/images/tt/*/*.part > /dev/null 2>&1 &&
    pass "bare orphan let go: no guard, its point whole, no .part, tt again" ||
    { sed 's/^/    /' "$W/out"; procs tt | sed 's/^/    /'
    ls /swmdata/images/tt/*/ | sed 's/^/    /'
    fail "bare orphan let go: a guard or .part left, no point, or tt refused"; }
start && "$SW" tt status > "$W/st" 2>&1 &&
    grep -qx "time travel: on" "$W/st" && grep -qx "points: 1" "$W/st" &&
    pass "ttd again: the bare tt's switch and point are its" ||
    { sed 's/^/    /' "$W/st"; fail "ttd after the bare tt"; }

# --- no KVM: no copy, the points go on (bin/ttd/main.c, its /dev/kvm
# open at its start): /dev/kvm bound on itself nodev in this test's
# mount namespace, so its open fails as on a box with none ---
stop
[ ! -c /dev/kvm ] || { mount --bind /dev/kvm /dev/kvm && KVM=1 &&
    mount -o remount,bind,nodev /dev/kvm; }
! ( : <> /dev/kvm ) 2>/dev/null && start &&
    grep -q "ttd: no KVM: no copy to a place; points go on" "$W/ttd.log" &&
    pass "no KVM: ttd up, its start says no copy, points go on" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "no KVM: ttd's start"; }
"$SW" tt delete > /dev/null 2>&1 && until_points 0 && tt_take &&
    until_points 1 && pass "no KVM: a point taken" ||
    { sed 's/^/    /' "$W/out"; fail "no KVM: no point"; }
stop
[ $KVM = 0 ] || { umount /dev/kvm && KVM=0; }
start || fail "ttd again after no KVM"

# --- end: SIGTERM, the root not left suspended ---
"$SW" tt on > /dev/null 2>&1
kill "$TP"; wait "$TP"; rc=$?; TP=
[ $rc = 0 ] && grep -q "ttd: down" "$W/ttd.log" &&
    dmsetup info swmstore-root | grep -q "^State: *ACTIVE" &&
    pass "SIGTERM: ttd ends, the root active" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "SIGTERM: ttd (rc $rc) or the root"; }
cat "$W/ttd.log" >> "$W/ttd.all" 2>/dev/null
echo "--- ttd's log, all its runs:"
sed 's/^/    /' "$W/ttd.all"
tally_done
