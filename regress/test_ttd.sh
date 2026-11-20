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
#   off       off deletes every point, a take refused again
#   bare      tt, no daemon: refused beside ttd or another tt, ttd beside
#             it; status, on, take, mount, umount, back, delete; its
#             record ttd's
#   end       SIGTERM: ttd ends, the root not left suspended
# usage: sh test_ttd.sh <builddir>  (root)

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=46
MODE=${2:-}	# nfs|smb: the place legs, under netplace_run (check-backup-vm)
[ -z "$MODE" ] || PLAN=9
[ "$MODE" != smb ] || PLAN=10

BD=${1:?usage: test_ttd.sh <builddir> [nfs|smb]}
SW=$BD/installer/swmtool
TTD=$BD/bin/ttd/ttd
TT=$BD/bin/tt/tt
EX=$BD/bin/swm-exchange/swm-exchange

[ "$(id -u)" = 0 ] || skip "not root"
own_mounts "$@"
[ -x "$SW" ] && [ -x "$TTD" ] && [ -x "$TT" ] && [ -x "$EX" ] ||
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
TMADE=0 VP= LB=0
TL=0
[ -e /run/tt.lock ] || TL=1	# ttd's and tt's lock, made by this test
L= TP= WP=
cleanup() {
	[ -n "$TP" ] && kill "$TP" 2>/dev/null && wait "$TP" 2>/dev/null
	# vmnat, its PID namespace's init: KILL to it, and unshare ends.
	[ -n "$VP" ] && { kill -KILL $(pgrep -P "$VP") 2>/dev/null
	    wait "$VP" 2>/dev/null; }
	umount /usr/lib/scrotwmos 2>/dev/null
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
    dd if=/dev/urandom of="$W/root/a" bs=1M count=64 conv=fsync \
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
	unshare --pid --kill-child "$SW" vmnat > "$W/vmnat.out" 2>&1 &
	VP=$!
	_i=0
	while ! grep -q NAT "$W/vmnat.out" && [ $_i -lt 100 ]; do
		sleep 0.1; _i=$((_i + 1))
	done
	grep -q NAT "$W/vmnat.out" ||
	    { sed 's/^/    /' "$W/vmnat.out"; fail "no vmnat0"; tally_done; }
fi

start() {
	"$TTD" > "$W/ttd.log" 2>&1 &
	TP=$!
	_i=0
	while [ ! -S /run/ttd.sock ] && [ $_i -lt 50 ]; do
		sleep 0.1; _i=$((_i + 1))
	done
	[ -S /run/ttd.sock ]
}
stop() {
	cat "$W/ttd.log" >> "$W/ttd.all" 2>/dev/null
	kill "$TP" 2>/dev/null; wait "$TP" 2>/dev/null; TP=
}
points() {	# the points on the store
	ls /swmdata/images/tt/*/ 2>/dev/null | grep -c '^[0-9]\{8\}T[0-9][0-9]Z$'
}
tt_take() {	# a point taken: asked again while a point or copy runs
	_i=0
	while "$SW" tt take > "$W/out" 2>&1; [ $? = 1 ] &&
	    grep -q "^refused: busy" "$W/out" && [ $_i -lt 60 ]; do
		sleep 1; _i=$((_i + 1))
	done
	grep -q "^ok: a point is being taken" "$W/out"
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
# On, the hour's point starts at once: a take beside it is refused, busy.
"$SW" tt take > "$W/out" 2>&1
until_points 1 && pass "on: the hour's point taken" ||
    { sed 's/^/    /' "$W/out"; find /swmdata/images -maxdepth 3 |
    sed 's/^/    /'; fail "on: no point"; }

# --- nfs|smb: a network share the place, dom0's server (netplace_run) ---
if [ -n "$MODE" ]; then
	case $MODE in
	nfs)	_w=$NETPLACE_NFS ;;
	*)	_w="smb://$NETPLACE_SMB_USER@${NETPLACE_SMB#smb://}" ;;
	esac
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
		_i=0
		while ! "$SW" tt status 2>&1 | grep -q \
		    "^place: $MODE .*, newest copy [0-9]" && [ $_i -lt 300 ]
		do
			sleep 1; _i=$((_i + 1))
		done
		"$SW" tt status > "$W/st" 2>&1
	else
		# The bare tt's, in its place child: ttd stopped, one run
		# makes the place and its first copy, then says the status.
		stop
		printf 'place-pw-1234\n%s\n' "$NETPLACE_SMB_PASS" |
		    "$TT" place "$_w" > "$W/st" 2>&1 &&
		    grep -q "^ok: making the place at" "$W/st" &&
		    pass "$MODE: the bare tt place took the share" ||
		    { sed 's/^/    /' "$W/st"; fail "$MODE: bare tt place"; }
		# tt copy, cron's pass, again this hour: a place takes one
		# copy an hour, said; 0, it ended well.
		"$TT" copy > "$W/cp" 2>&1 &&
		    grep -q "^  last job: this hour's copy is there" "$W/cp" &&
		    pass "$MODE: bare tt copy: this hour's copy there, said" ||
		    { sed 's/^/    /' "$W/cp"; fail "$MODE: bare tt copy"; }
	fi
	grep -q "^place: $MODE .*, newest copy [0-9]" "$W/st" &&
	    pass "$MODE: the place made, its first copy on it" ||
	    { sed 's/^/    /' "$W/st" "$W/ttd.log"; fail "$MODE: no copy"; }
	# --- restore: the copy pulled into a new store ---
	_c=$(sed -n "s/^place: $MODE .*, newest copy \([0-9TZ]*\)$/\1/p" \
	    "$W/st")
	truncate -s 3G "$W/disk2.img"
	L2=$(losetup --show -f "$W/disk2.img") &&
	    { printf 'place-pw-1234\n'
	    [ "$MODE" = nfs ] || printf '%s\n' "$NETPLACE_SMB_PASS"; } |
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
	L3=$(losetup --show -f "$W/disk3.img") &&
	    { printf 'place-pw-1234\n'
	    [ "$MODE" = nfs ] || printf '%s\n' "$NETPLACE_SMB_PASS"; } |
	    "$SW" store restore "$L3" swmrest "$W/rest.store" "$_w" "$_c" - \
	    > "$W/out" 2>&1 && mkdir -p "$W/rest" &&
	    mount -o ro,nouuid /dev/mapper/swmrest-root "$W/rest" &&
	    cmp -s "$W/rest/a" "$W/root/a" &&
	    pass "$MODE: restore on the metal: its copy, the file kept" ||
	    { sed 's/^/    /' "$W/out"; fail "$MODE: restore on the metal"; }
	umount "$W/rest" 2>/dev/null
	"$SW" store close swmrest "$W/rest.store" 2>/dev/null
	[ -z "${L3:-}" ] || losetup -d "$L3"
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
( k=0; while [ ! -e "$W/stop" ]; do
	dd if=/dev/urandom of="$W/root/w.$((k % 4))" bs=1M count=16 \
	    conv=fsync status=none || echo "write $k failed"
	k=$((k + 1)); done ) > "$W/writer.log" 2>&1 &
WP=$!
sleep 1
_a=$(date +%s)
"$SW" tt take > "$W/out" 2>&1 && grep -q "^ok: a point is being taken" \
    "$W/out" && until_points 1 &&
    pass "tt take: a point, $(( $(date +%s) - _a )) s, under a writer" ||
    { sed 's/^/    /' "$W/out"; fail "tt take: no point"; }
sleep 2
touch "$W/stop"; wait "$WP"; WP=
[ ! -s "$W/writer.log" ] && pass "the writer's every write went through" ||
    { sed 's/^/    /' "$W/writer.log"; fail "a write failed under the point"; }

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
_n=$(points)
"$SW" tt off > "$W/out" 2>&1 && grep -q "^ok: time travel off, its $_n points \
deleted once its point is unmounted" "$W/out" && sleep 3 &&
    [ "$(points)" = "$_n" ] && pass "off with a point mounted: the points kept" ||
    { sed 's/^/    /' "$W/out"; fail "off with a point mounted"; }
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

# --- full: under 1% free, the root before the rollback deleted ---
_t=$(df --output=size -B1 /swmdata | tail -n 1)
_a=$(df --output=avail -B1 /swmdata | tail -n 1)
[ -f /swmdata/images/root.prev.img ] &&
    fallocate -l $((_a - _t / 200)) /swmdata/fill && sync &&
    until_gone /swmdata/images/root.prev.img 90 &&
    [ -f /swmdata/images/root.img ] &&
    pass "full: the root before the rollback deleted, the root kept" ||
    { sed 's/^/    /' "$W/ttd.log"; fail "full: root.prev.img kept"; }
rm -f /swmdata/fill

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
"$TT" take > /dev/null 2>&1
start && "$SW" tt status > "$W/st" 2>&1 &&
    grep -qx "time travel: on" "$W/st" && grep -qx "points: 1" "$W/st" &&
    pass "ttd again: the bare tt's switch and point are its" ||
    { sed 's/^/    /' "$W/st"; fail "ttd after the bare tt"; }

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
