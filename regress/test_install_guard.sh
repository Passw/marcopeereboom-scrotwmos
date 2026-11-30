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
# The safety guard, through the swmtool binary itself -- the seam a unit
# test of the predicate cannot reach.  A destructive installer must
# refuse a real disk before it does anything, so this drives the actual
# command with a real-disk answer and proves it refuses.  No root, no
# disk: the guard fires long before any privileged step.  Each refusal
# exits by the contract media-init reads: 3 refused before anything was
# written (INSTALL_EXIT_UNWRITTEN) -- a bad answer, a static address, the
# loop guard, a fixture, the root check, a disk that is not whole or not
# there, a passphrase missing or short -- and 2 a misuse: no answer, a
# flag unknown or missing its word (--log too), --passwords with no
# worlds.  A --log that cannot be opened, or is not a regular file of the
# user's alone, is refused before anything (3, as a passphrase file that
# cannot be read: the command line is well formed; the file is not there
# to write).  A caller's closed stdout or stderr never becomes the log.
# The backup disk passes the disk's gates, USB alone, never the install
# disk by another link; --which-disk prints it after the disk.
#
# usage: sh test_install_guard.sh [swmtool]

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="${1:-$ROOT/build/installer/swmtool}"

. "$ROOT/regress/tally.sh"
PLAN=53

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
command -v openssl > /dev/null 2>&1 || skip "no openssl"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/insguard.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
# The disk the answer names lives only in a fixture sysfs (-S): install
# scans it for the disk, and -S never executes a step.
mkdir -p "$WORK/sys/swmtool-guard-not-a-real-disk"
echo 134217728 > "$WORK/sys/swmtool-guard-not-a-real-disk/size"
echo 0 > "$WORK/sys/swmtool-guard-not-a-real-disk/removable"
trap 'exit 1' INT TERM HUP

# answer <password> <file>: a well-formed answer naming a real (non-loop)
# device that does not exist on this box, so nothing can be harmed even
# if the guard failed; its login's hash is the password's, byol's one
# password.  Its swap is pinned (1G): auto follows this box's RAM, and a
# big box's swap leaves the 64 GiB disk no root, refused before the guard.
answer() {
	{
		printf 'base = byol\nkeyboard = us\n'
		printf 'disk = /dev/swmtool-guard-not-a-real-disk\n'
		printf 'swap = 1G\n'
		printf 'hostname = guardbox\nuser = guard\n'
		printf 'password_hash = %s\n' \
		    "$(printf '%s\n' "$1" | openssl passwd -6 \
		    -salt "rounds=1000000\$$(openssl rand -hex 8)" -stdin)"
		printf 'timezone = UTC\n'
	} > "$2"
}
GPASS=guard-password-1
answer "$GPASS" "$WORK/answer"

# pw <password> <install args>: install with the password on a pipe, by
# --passphrase-file -: never in argv or the environment.
pw() {
	_p=$1
	shift
	printf '%s\n' "$_p" | "$SWMTOOL" install --passphrase-file - "$@"
}

# 1: a real-disk target is refused before anything happens.
out=$(pw "$GPASS" -S "$WORK/sys" "$WORK/answer" 2>&1)
rc=$?
[ $rc -eq 3 ] && pass "install to a non-loop disk exits 3 (unwritten)" \
	|| fail "install to a non-loop disk exited $rc, not 3" "$out"
echo "$out" | grep -q "not loop device" \
	&& pass "the refusal names the loop-device guard" \
	|| fail "the refusal did not mention the loop guard" "$out"

# 2: --dry-run resolves and prints the plan without the guard firing
#    (it touches nothing, so a real-disk plan is fine to show).
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run "$WORK/answer" 2>&1)
rc=$?
{ [ $rc -eq 0 ] && echo "$out" | grep -q "partition disk"; } \
	&& pass "--dry-run prints the plan for a real disk without executing" \
	|| fail "--dry-run did not print the plan" "$out"

# 3: --allow-real-disk clears the loop guard; a fixture disk (-S) is then
#    refused before anything runs -- before the root check, so as any user.
out=$(pw "$GPASS" -S "$WORK/sys" --allow-real-disk "$WORK/answer" 2>&1)
rc=$?
{ [ $rc -eq 3 ] &&
    echo "$out" | grep -q "names test fixture: nothing is executed"; } \
	&& pass "--allow-real-disk clears the loop guard; a fixture never runs" \
	|| fail "a fixture disk was not refused before anything ran" "$out"

# 3b: a loop device (the tests' target, taken by path, no fixture) reaches
#     the root check: a non-root run stops there, before any step.
sed 's|^disk = .*|disk = /dev/loop987|' "$WORK/answer" > "$WORK/loop"
if [ "$(id -u)" -ne 0 ]; then
	out=$(pw "$GPASS" "$WORK/loop" 2>&1)
	rc=$?
	{ [ $rc -eq 3 ] && echo "$out" | grep -q "must run as root"; } \
		&& pass "a loop target reaches the root check, and stops there" \
		|| fail "a loop target did not stop at the root check" "$out"
else
	skip_note "running as root; cannot test the non-root root-gate" 1
fi

# 3c: a loop partition is no whole disk: refused at resolve, even forced.
sed 's|^disk = .*|disk = /dev/loop987p1|' "$WORK/answer" > "$WORK/looppart"
out=$("$SWMTOOL" install -S "$WORK/sys" --force --dry-run "$WORK/looppart" 2>&1)
rc=$?
{ [ $rc -eq 3 ] && echo "$out" | grep -q "not whole disk"; } \
	&& pass "a loop partition is refused, even forced" \
	|| fail "a loop partition was taken" "$out"

# 3d: an explicit path must be a scanned whole disk: one the fixture does
#     not have is refused.
sed 's|^disk = .*|disk = /dev/sdq|' "$WORK/answer" > "$WORK/nodisk"
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run "$WORK/nodisk" 2>&1)
rc=$?
{ [ $rc -eq 3 ] &&
    echo "$out" | grep -q "not whole disk this machine has"; } \
	&& pass "a disk the machine does not have is refused" \
	|| fail "an unscanned disk was taken" "$out"

# 3e: --which-disk prints the disk the gates pass, and nothing else.
out=$("$SWMTOOL" install -S "$WORK/sys" --which-disk "$WORK/answer" \
    2> /dev/null)
rc=$?
[ $rc -eq 0 ] && [ "$out" = /dev/swmtool-guard-not-a-real-disk ] &&
	pass "--which-disk prints the plan's disk, alone (exit 0)" ||
	fail "--which-disk exited $rc" "$out"
"$SWMTOOL" install -S "$WORK/sys" --which-disk --dry-run "$WORK/answer" \
    > /dev/null 2>&1
[ $? -eq 2 ] && pass "--which-disk with --dry-run is a misuse (exit 2)" ||
	fail "--which-disk with --dry-run was not a misuse"

# 3e2: a dom0 on a box with no IOMMU is refused before its disk is
#      named; behind one it is taken.
#      The box is SWM_SYS's under the fixture.
mkdir -p "$WORK/noiommu" "$WORK/iommu/kernel/iommu_groups/0"
printf '%s\n' 'base = dom0' 'keyboard = us' \
    'disk = /dev/swmtool-guard-not-a-real-disk' 'timezone = UTC' \
    'hostname = guardbox' 'world[ab] = ab' 'world_users[ab] = guard,guardb' \
    > "$WORK/dom0"
out=$(SWM_SYS="$WORK/noiommu" "$SWMTOOL" install -S "$WORK/sys" \
    --which-disk "$WORK/dom0" 2>&1)
rc=$?
{ [ $rc -eq 3 ] && echo "$out" | grep -q "base = dom0: no IOMMU" &&
    ! echo "$out" | grep -qx /dev/swmtool-guard-not-a-real-disk; } &&
	pass "a dom0 on a box with no IOMMU is refused (exit 3)" ||
	fail "a dom0 on a box with no IOMMU was taken (exit $rc)" "$out"
out=$(SWM_SYS="$WORK/iommu" "$SWMTOOL" install -S "$WORK/sys" \
    --which-disk "$WORK/dom0" 2> /dev/null)
rc=$?
[ $rc -eq 0 ] && [ "$out" = /dev/swmtool-guard-not-a-real-disk ] &&
	pass "a dom0 behind an IOMMU: its disk named (exit 0)" ||
	fail "a dom0 behind an IOMMU exited $rc" "$out"
# 3e3: the install itself, on a loop target (no fixture), refuses it too,
#      before the root check: nothing asked, nothing written.
sed 's|^disk = .*|disk = /dev/loop987|' "$WORK/dom0" > "$WORK/dom0loop"
out=$(SWM_SYS="$WORK/noiommu" "$SWMTOOL" install "$WORK/dom0loop" \
    < /dev/null 2>&1)
rc=$?
{ [ $rc -eq 3 ] && echo "$out" | grep -q "base = dom0: no IOMMU" &&
    ! echo "$out" | grep -q "must run as root"; } &&
	pass "the install refuses a dom0 with no IOMMU before the root check" ||
	fail "the install took a dom0 with no IOMMU (exit $rc)" "$out"

# 3f: a disk holding data is refused (3); erase = yes takes it, as --force.
mkdir -p "$WORK/sys/swmguarddata/swmguarddata1"
echo 134217728 > "$WORK/sys/swmguarddata/size"
echo 0 > "$WORK/sys/swmguarddata/removable"
sed 's|^disk = .*|disk = /dev/swmguarddata|' "$WORK/answer" > "$WORK/data"
out=$("$SWMTOOL" install -S "$WORK/sys" --which-disk "$WORK/data" 2>&1)
rc=$?
[ $rc -eq 3 ] && ! echo "$out" | grep -qx /dev/swmguarddata &&
	pass "a disk holding data is refused without erase (exit 3)" ||
	fail "a disk holding data was taken without erase (rc $rc)" "$out"
{ cat "$WORK/data"; echo "erase = yes"; } > "$WORK/erase"
out=$("$SWMTOOL" install -S "$WORK/sys" --which-disk "$WORK/erase" \
    2> /dev/null)
rc=$?
[ $rc -eq 0 ] && [ "$out" = /dev/swmguarddata ] &&
	pass "erase = yes takes a disk holding data, as --force" ||
	fail "erase = yes did not take the disk (rc $rc)" "$out"

# 3g: a by-id name the machine does not have is refused (3); "only" with
#     two eligible disks refuses, naming the count.
sed 's|^disk = .*|disk = /dev/disk/by-id/nvme-swmtool_guard_none|' \
    "$WORK/answer" > "$WORK/byid"
out=$("$SWMTOOL" install -S "$WORK/sys" --which-disk "$WORK/byid" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "not disk this machine has" &&
	pass "a by-id name the machine does not have is refused (exit 3)" ||
	fail "a missing by-id name exited $rc" "$out"
sed 's|^disk = .*|disk = only|' "$WORK/erase" > "$WORK/only"
out=$("$SWMTOOL" install -S "$WORK/sys" --which-disk "$WORK/only" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "need exactly one eligible disk, found 2" &&
	pass "only refuses two eligible disks (exit 3)" ||
	fail "only took one of two disks (rc $rc)" "$out"

# 3h: the backup disk, through --which-disk (the stick's confirm reads it:
#     the disk, then the backup disk): a USB disk by its by-id name, on a
#     fixture box (-S) with its /dev (-D, udev's links).  The install disk
#     by another link (wwn-), a partition's link, the stick, a busy disk
#     and a SATA one refused; one with data only with erase, as the disk.
B="$WORK/bsys"
# <name> <usb|ata> [part] [holder]: a 64 GiB disk.
bdisk() {
	if [ "$2" = usb ]; then
		mkdir -p "$WORK/bdevs/usb1/1-1/block/$1"
		ln -s "../bdevs/usb1/1-1/block/$1" "$B/$1"
	else
		mkdir -p "$B/$1"
	fi
	echo 134217728 > "$B/$1/size"
	echo 1 > "$B/$1/removable"
	[ -z "${3:-}" ] || mkdir -p "$B/$1/$3"
	[ -z "${4:-}" ] || mkdir -p "$B/$1/holders/$4"
}
mkdir -p "$B" "$WORK/dev/disk/by-id"
bdisk sdz ata
echo 0 > "$B/sdz/removable"
bdisk sdu usb
bdisk sdx ata
bdisk sdm usb sdm1
bdisk sdb usb "" dm-0
bdisk sdp usb sdp1
head -c 512 /dev/zero > "$WORK/dev/sdm1"
printf 'SWMINSTALL ' | dd of="$WORK/dev/sdm1" bs=1 seek=71 conv=notrunc \
    2> /dev/null
printf 'FAT32   ' | dd of="$WORK/dev/sdm1" bs=1 seek=82 conv=notrunc \
    2> /dev/null
printf '\125\252' | dd of="$WORK/dev/sdm1" bs=1 seek=510 conv=notrunc \
    2> /dev/null
for _l in usb-U:sdu wwn-0x5000:sdz ata-Z:sdz usb-U-part1:sdu1 \
    usb-Stick:sdm usb-Busy:sdb ata-X:sdx usb-Data:sdp; do
	ln -s "../../${_l#*:}" "$WORK/dev/disk/by-id/${_l%%:*}"
done
# bk <link> [extra]: a dom0 plan installing to sdz, backing up to link.
bk() {
	printf '%s\n' "keyboard = us" "disk = /dev/sdz" "timezone = UTC" \
	    "world[ab] = ab" "world_users[ab] = a,b" \
	    "backup_disk = /dev/disk/by-id/$1" ${2:+"$2"} > "$WORK/bk"
	out=$("$SWMTOOL" install -S "$B" -D "$WORK/dev" --which-disk \
	    "$WORK/bk" 2>&1)
	rc=$?
}
bk usb-U
[ $rc -eq 0 ] && [ "$(printf '%s\n' "$out" | grep '^/dev/')" = \
    "$(printf '%s\n' /dev/sdz /dev/sdu)" ] &&
	pass "--which-disk prints the disk, then the backup disk" ||
	fail "--which-disk with a backup disk exited $rc" "$out"
_ok=1
for _c in "wwn-0x5000:install disk" "usb-U-part1:not whole disk" \
    "usb-Stick:install media" "usb-Busy:in use" "ata-X:not USB" \
    "usb-Data:not blank"; do
	bk "${_c%%:*}"
	{ [ $rc -eq 3 ] && echo "$out" | grep -q "${_c#*:}" &&
	    ! echo "$out" | grep -qx /dev/sdz; } ||
		{ _ok=0; echo "    ${_c%%:*}: rc $rc: $out"; }
done
[ $_ok = 1 ] &&
	pass "backup disk: install disk, part, stick, busy, SATA, data refused" ||
	fail "a backup disk was taken that is refused"
bk usb-Data "erase = yes"
[ $rc -eq 0 ] && echo "$out" | grep -qx /dev/sdp &&
	pass "erase = yes takes a backup disk holding data, as the disk" ||
	fail "erase = yes did not take the backup disk (rc $rc)" "$out"
"$SWMTOOL" install -D "$WORK/dev" --which-disk "$WORK/bk" > /dev/null 2>&1
[ $? -eq 2 ] && pass "-D without -S is a misuse (exit 2)" ||
	fail "-D without -S was not a misuse"

# 4: a malformed invocation is a usage error, not a partial run.
"$SWMTOOL" install > /dev/null 2>&1
[ $? -eq 2 ] && pass "no answer file is a usage error (exit 2)" \
	|| fail "missing answer file was not a usage error"
"$SWMTOOL" install -S > /dev/null 2>&1
[ $? -eq 2 ] && pass "-S with no directory is a usage error (exit 2)" \
	|| fail "-S with no directory was not a usage error"
"$SWMTOOL" install --no-such-flag "$WORK/answer" > /dev/null 2>&1
[ $? -eq 2 ] && pass "an unknown flag is a usage error (exit 2)" \
	|| fail "an unknown flag was not a usage error"
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run --passwords "$WORK/none" \
    "$WORK/answer" 2>&1)
rc=$?
{ [ $rc -eq 2 ] && echo "$out" | grep -q "answer has no worlds"; } \
	&& pass "--passwords with no worlds is a misuse (exit 2)" \
	|| fail "--passwords with no worlds exited $rc, not 2" "$out"

# --log: with no file a misuse (2); a file that cannot be opened is
#     refused before anything (3) -- a dry run, which otherwise succeeds;
#     one that can is made 0600, and a dry run runs no tool into it.
"$SWMTOOL" install -S "$WORK/sys" --dry-run --log > /dev/null 2>&1
[ $? -eq 2 ] &&
	pass "--log with no file is a usage error (exit 2)" ||
	fail "--log with no file was not a usage error"
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run --log "$WORK/no/such/log" \
    "$WORK/answer" 2>&1)
rc=$?
{ [ $rc -eq 3 ] && echo "$out" | grep -q -- "--log $WORK/no/such/log" &&
    ! echo "$out" | grep -q "partition disk"; } &&
	pass "a --log that cannot be opened is refused before anything (3)" ||
	fail "an unopenable --log exited $rc, not 3" "$out"
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run --log \
    "$WORK/tools.log" "$WORK/answer" 2>&1)
rc=$?
{ [ $rc -eq 0 ] && echo "$out" | grep -q "partition disk" &&
    [ "$(stat -c %a "$WORK/tools.log")" = 600 ] &&
    [ ! -s "$WORK/tools.log" ]; } &&
	pass "--log is made 0600; a dry run's plan is not in it" ||
	fail "--log was not made 0600, or took the plan (rc $rc)" "$out"

# --log is a regular file of the user's alone.  One already there,
#      of another mode, is made 0600 and kept; a symlink, a directory, a
#      FIFO (none reading it: the open must not wait for one), a FIFO this
#      shell holds open to read, or a second link to a file is refused
#      before anything (3), and nothing is written through it.
printf 'kept\n' > "$WORK/old.log"
chmod 0644 "$WORK/old.log"
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run --log "$WORK/old.log" \
    "$WORK/answer" 2>&1)
rc=$?
{ [ $rc -eq 0 ] && [ "$(stat -c %a "$WORK/old.log")" = 600 ] &&
    [ "$(cat "$WORK/old.log")" = kept ]; } &&
	pass "a --log already there, 0644, is made 0600 and kept" ||
	fail "a --log already there was not made 0600 (rc $rc)" "$out"
printf 'target\n' > "$WORK/target"
chmod 0644 "$WORK/target"
printf 'symtarget\n' > "$WORK/symtarget"
chmod 0644 "$WORK/symtarget"
ln -s "$WORK/symtarget" "$WORK/sym.log"
mkdir "$WORK/dir.log"
mkfifo "$WORK/fifo.log" "$WORK/rfifo.log"
exec 7<>"$WORK/rfifo.log"
ln "$WORK/target" "$WORK/link.log"
for _l in sym dir fifo rfifo link; do
	case $_l in
	sym)	_w="a symlink" ;;
	dir)	_w="directory" ;;
	fifo)	_w="a FIFO" ;;
	rfifo)	_w="a FIFO with a reader" ;;
	link)	_w="a second link to a file" ;;
	esac
	out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run --log \
	    "$WORK/$_l.log" "$WORK/answer" 2>&1 7>&-)
	rc=$?
	{ [ $rc -eq 3 ] && echo "$out" | grep -q -- "--log $WORK/$_l.log" &&
	    ! echo "$out" | grep -q "partition disk" &&
	    [ "$(cat "$WORK/target")" = target ] &&
	    [ "$(stat -c %a "$WORK/target")" = 644 ] &&
	    [ "$(cat "$WORK/symtarget")" = symtarget ] &&
	    [ "$(stat -c %a "$WORK/symtarget")" = 644 ]; } &&
		pass "a --log that is $_w is refused before anything (3)" ||
		fail "a --log that is $_w exited $rc, not 3" "$out"
done
exec 7>&-

# swmtool started with its stderr closed: 0-2 are opened first (on
#       /dev/null), so the log is never one of them and swmtool's own
#       words -- here the loop guard's refusal -- never go into it.  (A
#       closed stdout is the same fix; a dry run cannot show it: its plan
#       sits in stdio's buffer until the exit, when the log is closed.)
pw "$GPASS" -S "$WORK/sys" --log "$WORK/c2.log" "$WORK/answer" \
    >/dev/null 2>&-
rc=$?
{ [ $rc -eq 3 ] && [ -f "$WORK/c2.log" ] && [ ! -s "$WORK/c2.log" ]; } &&
	pass "stderr closed: a refusal is not in the --log" ||
	fail "stderr closed: the --log took swmtool's own words (rc $rc)" \
	    "$(cat "$WORK/c2.log" 2>/dev/null)"

# 4b: an answer that does not parse, or names what no install lays down,
#     is refused before anything: 3.
sed '/^keyboard/d' "$WORK/answer" > "$WORK/nokbd"
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run "$WORK/nokbd" 2>&1)
rc=$?
{ [ $rc -eq 3 ] && echo "$out" | grep -q "missing required key: keyboard"; } \
	&& pass "an answer that does not parse is refused (exit 3)" \
	|| fail "a bad answer exited $rc, not 3" "$out"
cat "$WORK/answer" - > "$WORK/static" <<'EOF'
network = static
address = 192.168.1.20/24
gateway = 192.168.1.1
dns = 192.168.1.1
EOF
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run "$WORK/static" 2>&1)
rc=$?
{ [ $rc -eq 3 ] &&
    echo "$out" | grep -q "network = static: this install does not lay"; } \
	&& pass "a static address is refused (exit 3)" \
	|| fail "a static address exited $rc, not 3" "$out"

# 5: byol is always encrypted: no password is refused (before any disk
#    work), and so is one that is not the one the hash is of.  The
#    environment is no way in: install never reads a password there.
out=$(SWM_LUKS_PASSPHRASE="$GPASS" "$SWMTOOL" install -S "$WORK/sys" \
    "$WORK/answer" < /dev/null 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "no password supplied" \
	&& pass "no file, no terminal: refused; the environment unread" \
	|| fail "a password was taken with no file and no terminal" "$out"
out=$(pw not-the-password -S "$WORK/sys" "$WORK/answer" 2>&1)
rc=$?
[ $rc -eq 3 ] &&
    echo "$out" | grep -q "byol: password: not password_hash's" \
	&& pass "a password not the hash's is refused (exit 3)" \
	|| fail "a password not the hash's was taken" "$out"

# 5b: a plan with no hash: install takes the password and makes the
#     login's hash itself, as a dom0's are asked; the disk's checks then
#     refuse this one.
grep -v '^password_hash' "$WORK/answer" > "$WORK/nohash"
out=$(pw "$GPASS" -S "$WORK/sys" "$WORK/nohash" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "not loop device" &&
    ! echo "$out" | grep -q "password" \
	&& pass "a plan with no hash: the password taken, the disk refused" \
	|| fail "a plan with no hash was refused for its password" "$out"

# 5c: a plan with no user: asked at install, beside its password; with
#     no terminal (or --batch) it is refused before anything.
grep -v '^user' "$WORK/answer" > "$WORK/nouser"
out=$("$SWMTOOL" install -S "$WORK/sys" "$WORK/nouser" < /dev/null 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "byol: no user" \
	&& pass "a plan with no user, no terminal: refused (exit 3)" \
	|| fail "a plan with no user was taken with no terminal" "$out"
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run "$WORK/nouser" 2>&1)
rc=$?
[ $rc -eq 0 ] && echo "$out" | grep -q "<user>" \
	&& pass "the dry run of a plan with no user names <user>" \
	|| fail "the dry run of a plan with no user" "$out"

# 5d: a disk too small for byol's root (4 GiB beside the ESP and swap) is
#     refused before the password is asked: none is handed in here.
mkdir -p "$WORK/sys/swmtool-guard-small"
echo 8388608 > "$WORK/sys/swmtool-guard-small/size"
echo 0 > "$WORK/sys/swmtool-guard-small/removable"
sed 's|^disk = .*|disk = /dev/swmtool-guard-small|' "$WORK/answer" \
    > "$WORK/small"
out=$("$SWMTOOL" install -S "$WORK/sys" "$WORK/small" < /dev/null 2>&1)
rc=$?
[ $rc -ne 0 ] && echo "$out" | grep -q "no room for root" &&
    ! echo "$out" | grep -q "password" \
	&& pass "a 4 GiB disk: no room for the root, before the password" \
	|| fail "a 4 GiB disk was not refused before the password" "$out"

# 6: a short passphrase is taken, said (no floor past one character):
# the install goes on to the disk's checks, which refuse this one.
answer short "$WORK/enc"
out=$(pw short -S "$WORK/sys" "$WORK/enc" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -qx "Weak password: under 12 characters." &&
    echo "$out" | grep -q "not loop device" \
	&& pass "a short passphrase is taken with a warning, then the disk refused (exit 3)" \
	|| fail "a short passphrase was not taken with a warning" "$out"

# 6a-6b: the advice's boundary (INSTALL_PASSPHRASE_ADVISE, 12): eleven
# characters are advised against, twelve are not; both go on to the guard.
answer abcdefghijk "$WORK/enc"
out=$(pw abcdefghijk -S "$WORK/sys" "$WORK/enc" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "Weak password" \
	&& pass "eleven characters: advised against, taken (exit 3)" \
	|| fail "eleven characters not advised against" "$out"
answer abcdefghijkl "$WORK/enc"
out=$(pw abcdefghijkl -S "$WORK/sys" "$WORK/enc" 2>&1)
rc=$?
[ $rc -eq 3 ] && ! echo "$out" | grep -q "Weak password" \
	&& echo "$out" | grep -q "not loop device" \
	&& pass "twelve characters: taken, no advice (exit 3, the guard)" \
	|| fail "twelve characters advised against" "$out"

# 7: a newline-only passphrase file is refused (not a zero-length key).
printf '\n' > "$WORK/pp"
chmod 600 "$WORK/pp"
out=$("$SWMTOOL" install -S "$WORK/sys" --passphrase-file "$WORK/pp" "$WORK/enc" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "no password supplied" \
	&& pass "a blank passphrase file is refused (exit 3)" \
	|| fail "blank passphrase file not refused" "$out"

# 7a-7g: the passphrase file is read as a --passwords file
# (appliance_passfile): a regular file of the user's own, 0600, is
# taken, its CRLF dropped; one others can read is refused, as is one
# over 8 KiB, file or pipe; a FIFO by path is refused (a pipe is -, the
# standard input), and so is /dev/stdin, a link.
printf '%s\r\n' "$GPASS" > "$WORK/pp"
chmod 600 "$WORK/pp"
out=$("$SWMTOOL" install -S "$WORK/sys" --passphrase-file "$WORK/pp" \
    "$WORK/answer" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "not loop device" &&
    ! echo "$out" | grep -q "password" \
	&& pass "a 0600 passphrase file, CRLF: taken, then the disk refused" \
	|| fail "a 0600 passphrase file was not taken" "$out"
chmod 644 "$WORK/pp"
out=$("$SWMTOOL" install -S "$WORK/sys" --passphrase-file "$WORK/pp" \
    "$WORK/answer" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "regular file of installer's own" \
	&& pass "a 0644 passphrase file is refused (exit 3)" \
	|| fail "a 0644 passphrase file was taken" "$out"
dd if=/dev/zero bs=8193 count=1 2>/dev/null | tr '\0' a > "$WORK/pp"
chmod 600 "$WORK/pp"
out=$("$SWMTOOL" install -S "$WORK/sys" --passphrase-file "$WORK/pp" \
    "$WORK/answer" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "at most 8192 bytes" \
	&& pass "a passphrase file over 8 KiB is refused (exit 3)" \
	|| fail "a passphrase file over 8 KiB was taken" "$out"
out=$(dd if=/dev/zero bs=8193 count=1 2>/dev/null | tr '\0' a |
    "$SWMTOOL" install -S "$WORK/sys" --passphrase-file - "$WORK/answer" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" |
    grep -qF -e "--passphrase-file -: over 8192 bytes" \
	&& pass "8 KiB+ passphrase on a pipe: refused (exit 3), option said" \
	|| fail "a passphrase over 8 KiB on a pipe was taken" "$out"
out=$(printf '%s\n' "$GPASS" | "$SWMTOOL" install -S "$WORK/sys" \
    --passphrase-file /dev/stdin "$WORK/answer" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "no password supplied" \
	&& pass "/dev/stdin, a link, is refused (exit 3)" \
	|| fail "/dev/stdin, a link, was followed" "$out"
mkfifo -m 600 "$WORK/fifo"
out=$("$SWMTOOL" install -S "$WORK/sys" --passphrase-file "$WORK/fifo" \
    "$WORK/answer" 2>&1)
rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -qF \
    -e "--passphrase-file $WORK/fifo: pipe on -, or regular file" \
	&& pass "a FIFO by path: refused, not waited on (exit 3), option said" \
	|| fail "a FIFO by path was taken" "$out"

# 8: the dry run of an install leaks NO secret (password or hash).
_hash=$(sed -n 's/^password_hash = //p' "$WORK/answer")
out=$("$SWMTOOL" install -S "$WORK/sys" --dry-run "$WORK/answer" 2>&1)
if echo "$out" | grep -qF -e "$GPASS" -e "$_hash"; then
	fail "the dry run leaked a secret" "$out"
else
	pass "the dry run of an install leaks no secret"
fi

tally_done
