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
#   place     a directory the user mounted, /ttdplace (an XFS of the
#             test's own, mounted in its mount namespace): the make; ttd
#             killed mid-copy leaves no job, the next ttd makes the copy,
#             the point byte for byte; a restore killed mid-copy, closed
#             as the install closes it; the restore; the bare tt's copy;
#             unmounted: absent, "not mounted", the points go on; mounted
#             again: the next job ends well
#   end       SIGTERM: ttd ends, the root not left suspended
# nfs (check-ttd-nfs, under netplace_run) and btrfs: the store, on, a
# point, then the place legs on the network place's NFS export or on a
# btrfs of the test's own, and the end.
# usage: sh test_ttd.sh <builddir> [nfs | btrfs]  (root)

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=90
MODE=${2:-}	# nfs, btrfs: the place an NFS export, a btrfs
[ -z "$MODE" ] || PLAN=20
[ "$MODE" != nfs ] || PLAN=21
AMIB=512	# the root's file: a copy and a restore long enough to stop
PL=/ttdplace	# the place: a directory on /'s own mount, a mount on it

BD=${1:?usage: test_ttd.sh <builddir> [nfs | btrfs]}
SW=$BD/installer/swmtool
TTD=$BD/bin/ttd/ttd
TT=$BD/bin/tt/tt
EX=$BD/bin/swm-exchange/swm-exchange
PH=$BD/regress/point_hold	# a point held in its suspend

[ "$(id -u)" = 0 ] || skip "not root"
own_mounts "$@"
[ -x "$SW" ] && [ -x "$TTD" ] && [ -x "$TT" ] && [ -x "$EX" ] && [ -x "$PH" ] ||
    skip "not built"
for t in losetup dmsetup mkfs.xfs mountpoint flock modprobe udevadm; do
	command -v $t > /dev/null 2>&1 || skip "no $t"
done
! dmsetup info swmstore-root > /dev/null 2>&1 ||
    skip "a byol's root is mapped here (swmstore-root)"
[ -e /swmdata ] && ! [ -d /swmdata ] && skip "/swmdata is not a directory"
[ -e /run/ttd.sock ] && skip "a ttd runs here (/run/ttd.sock)"
[ -e "$PL" ] && skip "$PL is there: another run's, or not this test's"
[ "$MODE" != nfs ] || [ -n "${NETPLACE_NFS:-}" ] ||
    skip "nfs: no network place (netplace_run)"
[ "$MODE" != btrfs ] || command -v mkfs.btrfs > /dev/null 2>&1 ||
    skip "btrfs: no mkfs.btrfs"
[ "$MODE" = nfs ] || { ! [ -e /dev/ram0 ] && ! [ -e /sys/module/brd ]; } ||
    skip "brd is loaded here: the place's RAM disk is this test's"

# The disks' images (the store's, a restore's) on a disk: the place child
# finds a disk's by its backing file (lib/libsession/sysfs.c dev_disks),
# and none behind a tmpfs.  The place's own disk, another one: a brd RAM
# disk (ttd_place.sh).
D=$(mktemp -d "$BD/regress/ttd.XXXXXX") || exit 1
case $(df --output=source "$D" | tail -n 1) in
/dev/*) ;;
*) rmdir "$D"; skip "$BD not on a disk: the store's image is not" ;;
esac
W=$(mktemp -d "${TMPDIR:-/tmp}/ttd.XXXXXX") || exit 1
MADE=0
[ -d /swmdata ] || { mkdir /swmdata && MADE=1; }
PMADE=0
[ -d /points ] || { mkdir /points && PMADE=1; }
LB=0 LP= PLMADE=0 BRD=0
TL=0
[ -e /run/tt.lock ] || TL=1	# ttd's and tt's lock, made by this test
# PC BP RP HP: cleared once reaped or killed
L= TP= WP= PC= BP= RP= HP= L2= L4= LQ=
boxed() {	# pid: a process of this test's box (runbox's cgroup: one
		# outside it sees its own cgroup above the box's root), so a
		# pid another process took since is never signalled
	case $(cat "/proc/$1/cgroup" 2>/dev/null) in
	""|0::/..*)	return 1 ;;
	esac
}
procs() {	# name: its processes in this test's box
	for _p in $(pgrep -x "$1"); do
		! boxed "$_p" || echo "$_p"
	done
}
procs_are() {	# name n: n of its processes
	[ "$(procs "$1" | wc -l)" = "$2" ]
}
gone() {	# pid: ended (no process, or a zombie its parent has not reaped)
	[ ! -e "/proc/$1" ] ||
	    grep -q "^State:[[:space:]]*Z" "/proc/$1/status" 2>/dev/null
}
cleanup() {
	# A hold, a held point child, a bare tt or a restore of a leg that
	# failed: killed, and the root resumed, or each umount below waits.
	# A tt the test lost (a point child no hold caught) killed too: it
	# holds the lock and the store open, and the store's close fails.
	# ttd's point child (a fork, "ttd", no PDEATHSIG) the same; TP's own
	# end is its SIGTERM's, below.
	for _k in $HP $PC $BP $RP $(procs tt) $(procs ttd); do
		[ "$_k" != "$TP" ] || continue
		! boxed "$_k" || kill -KILL "$_k" 2>/dev/null
	done
	dmsetup info swmstore-root 2>/dev/null | grep -q "^State: *SUSPENDED" &&
	    dmsetup resume swmstore-root
	# TP's end bounded: its SIGTERM, then SIGKILL past 30 s.
	if [ -n "$TP" ]; then
		kill "$TP" 2>/dev/null
		poll 300 gone "$TP" || kill -KILL "$TP" 2>/dev/null
		wait "$TP" 2>/dev/null
	fi
	poll 300 procs_are tt 0 && poll 300 procs_are ttd 0
	[ $LB = 1 ] && umount /usr/local/bin
	umount "$W/rest" 2>/dev/null
	"$SW" store close swmrest "$W/rest.store" 2>/dev/null
	umount /swmdata/ttdplace "$PL" 2>/dev/null
	for _l in $L2 $L4 $LQ; do losetup -d "$_l" 2>/dev/null; done
	while mountpoint -q "$PL" && umount -R "$PL"; do :; done 2>/dev/null
	# brd, this test's (BRD), once no place child holds its disk: ttd's
	# and tt's ended above, a killed restore's (swmtool's) here.
	[ $BRD = 1 ] && poll 300 procs_are swmtool 0
	[ $BRD = 1 ] && rmmod brd
	[ $PLMADE = 1 ] && rmdir "$PL"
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
	rm -rf "$W" "$D"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
mkdir "$PL" && PLMADE=1 || exit 1
mkdir -p "$W/root"
truncate -s 3G "$D/disk.img"
L=$(losetup --show -f "$D/disk.img") || { fail "no loop"; tally_done; }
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
end_legs() {	# --- end: SIGTERM, the root not left suspended ---
	"$SW" tt on > /dev/null 2>&1
	kill "$TP"; wait "$TP"; rc=$?; TP=
	[ $rc = 0 ] && grep -q "ttd: down" "$W/ttd.log" &&
	    dmsetup info swmstore-root | grep -q "^State: *ACTIVE" &&
	    pass "SIGTERM: ttd ends, the root active" ||
	    { sed 's/^/    /' "$W/ttd.log"
	    fail "SIGTERM: ttd (rc $rc) or the root"; }
	cat "$W/ttd.log" >> "$W/ttd.all" 2>/dev/null
	# A last point (tt_last_points, power-down's) is a VM host's: no
	# run of ttd, on at its end too, took one or tried.
	! grep -q "last point" "$W/ttd.all" &&
	    pass "end: no ttd run took a last point" ||
	    { grep "last point" "$W/ttd.all" | sed 's/^/    /'
	    fail "end: a ttd run took a last point"; }
	echo "--- ttd's log, all its runs:"
	sed 's/^/    /' "$W/ttd.all"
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
built_on() {	# loop...: what is built on them, a line each, sorted: "map
		# NAME" for a map whose deps name one of them or of those
		# maps, "loop NAME" for a loop backed by a file on one of
		# those maps (a store's image, an unlinked point clone)
	_on=" $* " _mm=" " _out= _ch=1
	while [ $_ch = 1 ]; do
		_ch=0
		set -- $(dmsetup ls 2>/dev/null | tr -d '()')
		while [ $# -ge 2 ]; do
			_n=$1 _d=$2
			shift 2
			case $_on in *" $_n "*) continue ;; esac
			for _x in $(dmsetup deps -o devname "$_n" 2>/dev/null |
			    sed 's/^[^:]*://; s/[()]//g'); do
				case $_on in *" $_x "*)
					_on="$_on$_n " _mm="$_mm$_d "
					_out="$_out map:$_n" _ch=1
					break ;;
				esac
			done
		done
		# A line each (an empty field shifts no other loop's), read
		# in this shell: a here-document, not a pipe.
		while read -r _n _d; do
			_n=${_n#/dev/}
			case $_on in *" $_n "*) continue ;; esac
			case $_mm in *" ${_d:-none} "*)
				_on="$_on$_n " _out="$_out loop:$_n" _ch=1 ;;
			esac
		done <<EOF
$(losetup -nO NAME,BACK-MAJ:MIN)
EOF
	done
	[ -z "$_out" ] || printf '%s\n' $_out | tr : ' ' | sort
}
own_loops() {	# this test's own loops, their names: each one backed by a
		# file of $D (matched by its device and inode, as losetup
		# holds them, not by a path another namespace may share)
	_k=$(find "$D" -xdev -type f 2>/dev/null | while read -r _f; do
		stat -c '%Hd:%Ld %i' "$_f"
	    done)
	losetup -nO NAME,BACK-MAJ:MIN,BACK-INO | while read -r _n _m _i; do
		printf '%s\n' "$_k" | grep -qx "$_m $_i" && echo "${_n#/dev/}"
	done
}
maps() {	# this test's maps and loops built on its own loops (dm names
		# and loops are the kernel's: another run's are never this
		# test's)
	built_on $(own_loops)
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

# The scoped checks' base: the store's loop is one of this test's own
# (own_loops), or every "nothing left" check below checks nothing.
own_loops | grep -qx "${L#/dev/}" ||
    { losetup -nO NAME,BACK-MAJ:MIN,BACK-INO | sed 's/^/    /'
    fail "own_loops: the store's loop ${L#/dev/} not found"; tally_done; }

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
# nfs, btrfs: the place legs alone, then the end.
if [ -n "$MODE" ]; then
	. "$ROOT/regress/ttd_place.sh"
	end_legs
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
until_writes 1 && pass "the writer writes" || fail "the writer wrote nothing"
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
"$SW" tt umount "$_o" > /dev/null 2>&1 && until_gone "/points/$_o" &&
    pass "orphan: the point unmounted" ||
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
"$SW" tt off > /dev/null 2>&1 && until_points 0 &&
    pass "full: off, no point left" ||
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
    [ "$(points)" = 0 ] && ! grep -q "last point" "$W/out" &&
    pass "bare tt on: on, no point unasked" ||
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
    ! maps | grep -q "^map swp-" &&
    pass "bare tt umount: the point and its map gone" ||
    { sed 's/^/    /' "$W/out"; maps | sed 's/^/    /'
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
printf 'pl\303\244ce-pw\n' | "$TT" place "$PL" > "$W/out" 2>&1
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
    until_procs tt 0 && ! maps | grep -q "^map swp-" &&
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

. "$ROOT/regress/ttd_place.sh"

end_legs
tally_done
