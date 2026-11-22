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
# ttd_place.sh -- test_ttd.sh's place legs, sourced by it, its helpers and
# its ttd up: the place a directory the user mounted (decision 9), $PL.
# Its mount by place_mount: an XFS of this test's own on a brd RAM disk,
# a btrfs there (btrfs), or (nfs) the network place's NFS export
# (netplace_run), each in this test's own mount namespace.  The place
# child clones that mount; a directory on /'s own mount is absent.
has_part() {	# dir: a .part under it
	find "$1" -name '*.part' 2>/dev/null | grep -q .
}
place_is() {	# pattern: tt status's place lines hold it (ttd's)
	"$SW" tt status 2>/dev/null | grep -q -- "$1"
}
pw() {	# a restore's secret: the place's password
	printf 'place-pw-1234\n'
}
copy_files() {	# the copies' data files on the place: 32 hex digits
	find "$PL" -type f | grep '/[0-9a-f]\{32\}$'
}
copies() {	# their count
	copy_files | wc -l
}
copy_part() {	# a copy's .part on the place: <copy>.<8 hex>[.m].part
	find "$PL" -name '*.part' |
	    grep -q '/[0-9a-f]\{32\}\.[0-9a-f]\{8\}\(\.m\)\{0,1\}\.part$'
}
anew() {	# the hour's point deleted and taken again (a busy delete
		# asked again)
	tt_ask delete && until_points 0 && tt_take && until_points 1
}
place_mount() {	# $PL mounted: the RAM disk's file system, or (nfs) the NFS
		# export, its root 0755
	if [ "$MODE" = nfs ]; then
		# No mount.nfs: the kernel's own options (-i), as swm-tt's.
		_np=${NETPLACE_NFS#nfs:}
		mount -i -t nfs4 -o "vers=4.2,addr=${_np%%:*}" "$_np" "$PL"
	else
		mount -o nosuid,nodev,noexec "$LP" "$PL"
	fi && chmod 0755 "$PL"
}
place_ask() {	# dir: tt place dir, its password piped each try, asked again
		# while a point or copy runs (busy); the answer in $W/out
	_i=0
	while printf 'place-pw-1234\nplace-pw-1234\n' | "$SW" tt place "$1" \
	    > "$W/out" 2>&1; [ $? = 1 ] &&
	    grep -q "^refused: busy" "$W/out" && [ $_i -lt 60 ]; do
		sleep 1; _i=$((_i + 1))
	done
}
ends_are() {	# why n: n makes ended with why in ttd's log
	[ "$(grep -cF "monitor: place: F11: $1" "$W/ttd.log")" -ge "$2" ]
}
place_refused() {	# dir what why: tt place dir taken, its make refused by
			# the place child (child_walk, child_fs_ok), its why
			# the make's end in ttd's log; no place made
	# This make's end: one more line with why than before it.
	_n=$(( $(grep -cF "monitor: place: F11: $3" "$W/ttd.log") + 1 ))
	place_ask "$1"
	if grep -q "^ok: making the place at $1" "$W/out" &&
	    poll 600 ends_are "$3" "$_n" &&
	    poll 100 place_is "^place: none"; then
		pass "place $2: its make refused: $3"
	else
		sed 's/^/    /' "$W/out" "$W/ttd.log"
		fail "place $2: not refused ($3)"
	fi
}
# --- refused: a directory on a tmpfs, one on the store's own disk (the
# store's XFS), one under a directory another user owns, one under a
# symlink, one with an empty name
# (base only: one place a store) ---
# The place's disk: a brd RAM disk, a disk not the store's (nfs: the
# server's export, none here).
if [ "$MODE" != nfs ]; then
	modprobe brd rd_nr=1 rd_size=3145728 max_part=0 && BRD=1 &&
	    LP=/dev/ram0 && [ -b "$LP" ] ||
	    { fail "no brd RAM disk"; tally_done; }
fi
case $MODE in
btrfs)	mkfs.btrfs -q "$LP" > /dev/null ;;
nfs)	;;
*)	mkfs.xfs -q "$LP" ;;
esac || { fail "no place file system"; tally_done; }
if [ -z "$MODE" ]; then
	# Not a mount: a directory on /'s own mount, ABSENT.
	place_refused "$PL" "not mounted" "not mounted: mount it first"
	if mount -t tmpfs -o size=8m,mode=0755 tmpfs "$PL"; then
		place_refused "$PL" "on a tmpfs" \
		    "not a disk's or a network's file system"
	else
		fail "place: no tmpfs"
	fi
	umount "$PL"
	# On the store's own disk: a directory of the store bound on itself
	# (the root of a mount, as a place must be); a partition of an image
	# in the store (its disk walked through the loop's backing file).
	if mkdir -m 0755 /swmdata/ttdplace &&
	    mount --bind /swmdata/ttdplace /swmdata/ttdplace; then
		place_refused /swmdata/ttdplace "on the store's disk" \
		    "on the disk the store is on"
	else
		fail "place: no directory of the store bound on itself"
	fi
	umount /swmdata/ttdplace; rmdir /swmdata/ttdplace
	# XFS's least size is 300 MiB.  After losetup -P the kernel scans
	# the partitions twice: p1 added, removed, then added again, its
	# events all within 2 ms.  After udev settled, p1 is the last scan's
	# node (devtmpfs makes it with the add).
	if truncate -s 512M /swmdata/part.img &&
	    echo ',,L' | sfdisk -q /swmdata/part.img &&
	    LQ=$(losetup --show -P -f /swmdata/part.img) &&
	    udevadm settle --timeout=30 && test -b "${LQ}p1" &&
	    mkfs.xfs -q "${LQ}p1" &&
	    mount -o nosuid,nodev,noexec "${LQ}p1" "$PL" && chmod 0755 "$PL"
	then
		place_refused "$PL" "on a partition of an image in the store" \
		    "on the disk the store is on"
	else
		fail "place: no partition of an image in the store"
	fi
	umount "$PL"; [ -z "$LQ" ] || losetup -d "$LQ"; LQ=
	rm -f /swmdata/part.img
	# On the place's own XFS: u another user's, bk below it a mount of
	# its own (a directory of that XFS bound there); l a symlink to d.
	if mount -o nosuid,nodev,noexec "$LP" "$PL" && chmod 0755 "$PL" &&
	    mkdir -m 0755 "$PL/u" "$PL/u/bk" "$PL/d" "$PL/d/bk" &&
	    chown 65534:65534 "$PL/u" && mount --bind "$PL/d" "$PL/u/bk"; then
		place_refused "$PL/u/bk" "under another user's directory" \
		    "a directory on its way is not root's alone"
	else
		fail "place: no directory under another user's"
	fi
	umount "$PL/u/bk"
	if ln -s d "$PL/l"; then
		place_refused "$PL/l/bk" "under a symlink" \
		    "a symlink on its way"
	else
		fail "place: no symlink"
	fi
	# Its session's directory others may read (0755, made before): UNFIT.
	_o="others may read it: mount it so root alone reads it"
	_o="$_o (cifs: dir_mode=0700,file_mode=0600)"
	if mkdir -m 0755 "$PL/root"; then
		place_refused "$PL" "its session's directory others may read" \
		    "$_o"
	else
		fail "place: no session's directory others may read"
	fi
	rmdir "$PL/root"
	# An empty name: refused by the parse (place_dir_parse), swmtool's.
	"$SW" tt place "$PL//d" < /dev/null > "$W/out" 2>&1; _r=$?
	[ $_r != 0 ] && grep -q "tt place: $PL//d: " "$W/out" &&
	    place_is "^place: none" &&
	    pass "place with an empty name (//): refused" ||
	    { sed 's/^/    /' "$W/out"; fail "place //: not refused (rc $_r)"; }
	rm -rf "$PL/u" "$PL/d" "$PL/l"
	umount "$PL"
fi
# nfs: a root_squash export (q): its session's directory would be
# nobody's, so its make is refused.
if [ "$MODE" = nfs ]; then
	_q=${NETPLACE_NFS_SQUASH#nfs:}
	_s="not root's, root squashed: export it no_root_squash"
	if mount -i -t nfs4 -o "vers=4.2,addr=${_q%%:*}" "$_q" "$PL"; then
		place_refused "$PL" "on a root-squashed NFS export" "$_s"
	else
		fail "place: the root_squash export not mounted"
	fi
	umount "$PL"
fi
place_mount || { fail "no place mounted at $PL"; tally_done; }
maps > "$W/maps"
place_ask "$PL"
grep -q "^ok: making the place at $PL" "$W/out" &&
    pass "place: tt place took $PL" ||
    { sed 's/^/    /' "$W/out" "$W/ttd.log"; fail "place: tt place"; }
# The first copy begun (said, and its data's .part on the place, not the
# make's probe.part), ttd killed: its place child dies with it
# (PDEATHSIG), its mount with its namespace.
until_line "monitor: place: the copy is being written" "$W/ttd.log" 300 &&
    poll 600 copy_part && ! place_is "newest copy [0-9]" &&
    pass "place: the copy begun, its .part on the place" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "place: no copy begun"; }
kill -KILL "$TP"; wait "$TP"; TP=
until_procs ttd 0 && state_is ACTIVE && maps | cmp -s - "$W/maps" &&
    [ "$(copies)" = 0 ] &&
    pass "place: ttd killed mid-copy: no job, map or copy left" ||
    { "$TT" status 2>&1 | sed 's/^/    /'; procs ttd | sed 's/^/    /'; maps
    fail "place: ttd killed mid-copy: a job, a map or a copy left"; }
# --- absent: no copy yet, $PL unmounted (a directory on /'s own mount):
# ttd's start round finds the place absent, says "not mounted", and the
# points go on.  Mounted again, the next ttd makes the copy ---
umount "$PL" && start && poll 300 place_is "^  not mounted$" &&
    pass "place unmounted, no copy yet: absent, said: not mounted" ||
    { "$SW" tt status 2>&1 | sed 's/^/    /'; sed 's/^/    /' "$W/ttd.log"
    fail "place unmounted: not said"; }
anew && pass "place absent: a point taken" ||
    { sed 's/^/    /' "$W/out"; fail "place absent: no point"; }
stop
place_mount || { fail "place: not mounted again"; tally_done; }
# The copy made and its jobs (a scrub after it) ended: no .part left.
copied() {
	"$SW" tt status > "$W/st" 2>&1 &&
	    grep -q "^place: dir .*, newest copy [0-9]" "$W/st" &&
	    ! grep -q "^  backing up$" "$W/st" && ! has_part "$PL"
}
start && poll 3000 copied && pass "place: ttd again: its copy made, no .part" ||
    { sed 's/^/    /' "$W/st" "$W/ttd.log"; fail "place: no copy"; }
# The copy is its point, byte for byte: ciphertext, the root's LUKS2.
_c=$(sed -n 's/^place: dir .*, newest copy \([0-9TZ]*\)$/\1/p' "$W/st")
_f=$(copy_files | head -n 1)
printf 'LUKS\272\276' > "$W/magic"
[ -n "$_c" ] && [ -n "$_f" ] &&
    dd if="$_f" bs=6 count=1 2>/dev/null | cmp -s - "$W/magic" &&
    cmp -s "$_f" /swmdata/images/tt/*/"$_c" &&
    pass "place: the copy is the point of $_c, byte for byte, LUKS2" ||
    { find "$PL" | sed 's/^/    /'; fail "place: the copy not its point"; }

# --- restore: a restore killed mid-copy (-9): its store, mapped and
# mounted in this namespace (swmtool store restore unshares none), closed
# by the install's teardown (store close): no map, mount or loop left.
# Then the restore whole (decision 10): the copy in a new store ---
truncate -s 3G "$D/disk4.img"
L4=$(losetup --show -f "$D/disk4.img")
pw | "$SW" store restore "$L4" swmrest "$W/rest.store" "$PL" "$_c" \
    > "$W/rk" 2>&1 &
RP=$!
restoring() {	# its copy begun (a .part in the new store), it running
	has_part "$W/rest.store/images" && kill -0 "$RP" 2>/dev/null
}
poll 600 restoring &&
    pass "restore: the copy begun, its .part in the new store" ||
    { sed 's/^/    /' "$W/rk"; fail "restore: no copy begun"; }
kill -KILL "$RP"; wait "$RP"; RP=
# A loop detached: unbound, not only asked to be (a detach while it is
# open ends at its last close).  udevd's probe of the device holds it
# open a while: udevadm settle waits for it, then one look.  Said when
# not: its flags, its holders, each process with it open, each mount of
# it in any namespace.
unbound() {
	! losetup "$1" > /dev/null 2>&1
}
loop_said() {
	losetup -nO NAME,AUTOCLEAR,BACK-FILE "$1"
	ls "/sys/block/${1#/dev/}/holders"
	_d=$(cat "/sys/block/${1#/dev/}/dev" 2>/dev/null)
	[ -z "$_d" ] || grep -l " $_d " /proc/[0-9]*/mountinfo 2>/dev/null |
	    sed "s/^/mounted in /"
	for _f in /proc/[0-9]*/fd/*; do
		[ "$(readlink "$_f" 2>/dev/null)" = "$1" ] &&
		    echo "open in ${_f%/fd/*}: $(cat "${_f%/fd/*}/comm")"
	done 2>/dev/null
}
# Its place child dies with it (PDEATHSIG) before the store is closed.
if until_procs swmtool 0 && "$SW" store close swmrest "$W/rest.store" &&
    [ -z "$(built_on "${L4#/dev/}")" ] && maps | cmp -s - "$W/maps" &&
    ! mountpoint -q "$W/rest.store" &&
    losetup -d "$L4" && udevadm settle --timeout=30 && unbound "$L4"; then
	pass "restore killed mid-copy, its store closed: none left"
else
	{ cat "$W/rk"; built_on "${L4#/dev/}"; maps
	    mountpoint "$W/rest.store"; loop_said "$L4"; } |
	    sed 's/^/    /'
	fail "restore killed mid-copy: a map, mount or loop on L4 left"
	umount "$W/rest.store" 2>/dev/null
	"$SW" store close swmrest "$W/rest.store" 2>/dev/null
	losetup -d "$L4" 2>/dev/null
fi
L4=
truncate -s 3G "$D/disk2.img"
L2=$(losetup --show -f "$D/disk2.img") && pw |
    "$SW" store restore "$L2" swmrest "$W/rest.store" "$PL" "$_c" \
    > "$W/out" 2>&1 && mkdir -p "$W/rest" &&
    mount -o ro,nouuid /dev/mapper/swmrest-root "$W/rest" &&
    cmp -s "$W/rest/a" "$W/root/a" &&
    pass "restore: the copy of $_c in a new store, the file kept" ||
    { sed 's/^/    /' "$W/out"; fail "restore"; }
umount "$W/rest" 2>/dev/null
"$SW" store close swmrest "$W/rest.store" 2>/dev/null
[ -z "$L2" ] || { losetup -d "$L2"; L2=; }

# --- bare: tt copy, ttd stopped: one copy an hour.  In the hour of its
# copy it starts no job ("not tried yet"), the place's copy files the same
# by name and time; in a new hour its job copies ("last job: copied"), a
# new copy file there.  0 either way: 1 is for a place job that failed ---
stop
# A bare tt status, no job run: the place read from its record, its
# newest copy said, not "place: none".
"$TT" status > "$W/bs" 2>&1 &&
    grep -q "^place: dir .*$PL.*, newest copy [0-9]" "$W/bs" &&
    pass "place: bare tt status, no job: the place, its newest copy" ||
    { sed 's/^/    /' "$W/bs"; fail "place: bare tt status: no place"; }
copy_stamps() {	# each copy file and its time, sorted
	copy_files | sort | while read -r _p; do
		echo "$_p $(stat -c %Y "$_p")"
	done
}
copy_stamps > "$W/c0"
"$TT" copy > "$W/cp" 2>&1; rc=$?
copy_stamps > "$W/c1"
if [ $rc = 0 ] && { { grep -q "^  not tried yet$" "$W/cp" &&
    cmp -s "$W/c0" "$W/c1"; } || { grep -q "^  last job: copied$" "$W/cp" &&
    [ "$(wc -l < "$W/c1")" -gt "$(wc -l < "$W/c0")" ]; }; }; then
	pass "place: bare tt copy: one copy an hour, kept or made, said"
else
	sed 's/^/    /' "$W/cp" "$W/c0" "$W/c1"
	fail "place: bare tt copy (rc $rc)"
fi
start && pass "place: ttd again" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "place: ttd again"; }
