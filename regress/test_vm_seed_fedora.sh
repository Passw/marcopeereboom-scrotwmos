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
# test_vm_seed_fedora -- the base image's first-boot script (swmseed.sh) on a
# sandbox root, SWMSEED_ROOT: its commands that would change a host
# (findfs, mount, umount, useradd, chpasswd, setpriv, udevadm, hostname,
# systemd-machine-id-setup, restorecon) are fakes on PATH that log and
# work in the sandbox; ssh-keygen is the real one, under the sandbox's
# prefix.  No host mount, no host /etc.  The seed is a directory the
# fake mount copies, read-only; and, when mtools is here, a FAT12 image
# labelled SWMSEED, no partition table, made and read by mtools.
#
#   fresh     hostname, user in wheel, keys, password hash, update=boot,
#             a new id: new host keys and machine-id, the id kept
#   again     the same id: keys and machine-id kept, no user made again
#   new id    host keys and machine-id made again
#   bad       each field not well formed: skipped, said, nothing changed
#   system    a system user's name: no keys laid, no password
#   nat       a NIC on a bridge (vmfull0): a static profile by its MAC,
#             0600, an image before's swmseed-vmnat0 gone; a bad MAC
#             said, nothing laid; a second, nat1, with no gateway (a
#             vmisolated0 NIC): its address, never the default route;
#             none in the seed, gone
#   no seed   nothing done, exit 0; grow skipped in a sandbox
#
# usage: sh test_vm_seed_fedora.sh <swmseed.sh>
#

set -u

SEED_SH="${1:?usage: test_vm_seed_fedora.sh <swmseed.sh>}"
. "$(dirname "$0")/tally.sh"
PLAN=27

command -v ssh-keygen >/dev/null || skip "no ssh-keygen"
W=$(mktemp -d "${TMPDIR:-/tmp}/test_vm_seed_fedora.XXXXXX") || skip "mktemp"
trap 'chmod -R u+w "$W" 2>/dev/null; rm -rf -- "${W:?}"' EXIT
R=$W/root
F=$W/bin
S=$W/seed
LOG=$W/log
HASH='$2b$12$abcdefghijklmnopqrstuuABCDEFGHIJKLMNOPQRSTUVWXYZ01234'

mkdir -p "$R/etc/ssh" "$R/dev" "$R/home" "$F" "$S"
printf 'root:x:0:0:root:/root:/bin/bash\nbin:x:1:1:bin:/bin:/sbin/nologin\n' \
    > "$R/etc/passwd"
printf 'planted\n' > "$R/etc/ssh/ssh_host_old_key"
printf '0123456789abcdef0123456789abcdef\n' > "$R/etc/machine-id"

# fake <name>: a fake on PATH that logs its words, one line, to LOG,
# then runs its body, stdin.
fake() {
	{ printf '#!/bin/sh\nprintf "%%s\\n" "%s $*" >> "%s"\n' "$1" "$LOG"
	  cat; } > "$F/$1"
	chmod +x "$F/$1"
}
fake mount <<'EOF'
for a; do dev=$mnt; mnt=$a; done
if [ -d "$dev" ]; then
	cp -R "$dev/." "$mnt/"
elif command -v mcopy >/dev/null; then
	mcopy -i "$dev" -s '::*' "$mnt/" || exit 1
else
	exit 1
fi
chmod -R a-w "$mnt"
EOF
fake umount <<'EOF'
for a; do mnt=$a; done
chmod -R u+w "${mnt:?}" && find "${mnt:?}" -mindepth 1 -delete
exit 0
EOF
fake udevadm < /dev/null
fake findfs <<'EOF'
[ "$1" = LABEL=SWMSEED ] && [ -e "$SWMSEED_ROOT/dev/seed" ] || exit 1
printf '%s\n' "$SWMSEED_ROOT/dev/seed"
EOF
fake chpasswd <<EOF
cat >> "$W/chpasswd.in"
EOF
# setpriv: its options dropped, the rest run as this user.
fake setpriv <<'EOF'
while case $1 in --*) ;; *) false ;; esac; do
	shift
done
exec "$@"
EOF
fake restorecon < /dev/null
fake hostname <<'EOF'
exit 1
EOF
fake useradd <<'EOF'
for a; do u=$a; done
n=$(wc -l < "$SWMSEED_ROOT/etc/passwd")
printf '%s:x:%d:%d::/home/%s:/bin/bash\n' "$u" $((1000 + n)) \
    $((1000 + n)) "$u" >> "$SWMSEED_ROOT/etc/passwd"
mkdir -p "$SWMSEED_ROOT/home/$u"
EOF
fake systemd-machine-id-setup <<'EOF'
r=${1#--root=}
od -An -N16 -tx1 /dev/urandom | tr -d ' \n' > "$r/etc/machine-id"
echo >> "$r/etc/machine-id"
EOF
# grow's: logged alone, for a sandbox has no root to grow.
for _c in findmnt sfdisk partx resize2fs; do
	fake "$_c" < /dev/null
done

# seed <file> <value>...: the seed's files, each its one line.
seed() {
	find "$S" -mindepth 1 -delete
	while [ $# -ge 2 ]; do
		printf '%s\n' "$2" > "$S/$1"
		shift 2
	done
	ln -sfn "$S" "$R/dev/seed"
}

# run: the script on the sandbox; its stderr in $W/err, its status RC.
run() {
	: > "$LOG"
	PATH=$F:/usr/bin:/bin SWMSEED_ROOT=$R sh "$SEED_SH" 2> "$W/err"
	RC=$?
}

said() {
	grep -q "swmseed: $1" "$W/err"
}

logged() {
	grep -qxF "$1" "$LOG"
}

hostkeys() {
	cat "$R"/etc/ssh/ssh_host_* 2>/dev/null | cksum
}

# fresh
seed hostname h1 user alice update boot id A passhash "$HASH"
printf 'ssh-ed25519 AAAAkey1 a@b\n' > "$S/authorized_keys"
run
[ "$RC" = 0 ] && pass "fresh: exit 0" ||
    fail "fresh: exit $RC" "$(cat "$W/err")"
[ "$(cat "$R/etc/hostname")" = h1 ] && pass "fresh: hostname" ||
    fail "fresh: hostname"
logged "useradd -m -U -G wheel alice" &&
    grep -q '^alice:x:10[0-9][0-9]:' "$R/etc/passwd" &&
    pass "fresh: user made, in wheel" || fail "fresh: user" "$(cat "$LOG")"
K=$R/home/alice/.ssh
[ "$(cat "$K/authorized_keys")" = "ssh-ed25519 AAAAkey1 a@b" ] &&
    [ "$(stat -c %a "$K")" = 700 ] &&
    [ "$(stat -c %a "$K/authorized_keys")" = 600 ] &&
    grep -q "^setpriv --reuid=10[0-9][0-9] --regid=10[0-9][0-9] --clear-groups" \
    "$LOG" &&
    ! grep -q "^chown" "$LOG" &&
    pass "fresh: authorized_keys laid, 0600 in 0700, by the user" ||
    fail "fresh: authorized_keys" "$(cat "$LOG")"
logged "chpasswd -e" && [ "$(cat "$W/chpasswd.in")" = "alice:$HASH" ] &&
    ! grep -qF "$HASH" "$LOG" &&
    pass "fresh: password hash set, on stdin, in no argument" ||
    fail "fresh: password hash" "$(cat "$LOG")"
[ -e "$R/run/swmseed/update" ] && pass "fresh: update=boot flagged" ||
    fail "fresh: update flag"
[ ! -e "$R/etc/ssh/ssh_host_old_key" ] &&
    [ -s "$R/etc/ssh/ssh_host_ed25519_key" ] &&
    pass "fresh: host keys made new" || fail "fresh: host keys"
if ! grep -q 0123456789abcdef "$R/etc/machine-id" &&
    [ "$(cat "$R/var/lib/swmseed/id")" = A ]; then
	pass "fresh: machine-id new, id kept"
else
	fail "fresh: machine-id, id"
fi
grep -q '^mount -t vfat -o ro,' "$LOG" &&
    grep -q '^umount ' "$LOG" && [ -z "$(ls "$R/run/swmseed/mnt")" ] &&
    pass "fresh: seed mounted read-only, unmounted" ||
    fail "fresh: mount" "$(cat "$LOG")"

# again: the same id
HK=$(hostkeys)
MID=$(cat "$R/etc/machine-id")
seed hostname h1 user alice update no id A
printf 'ssh-ed25519 AAAAkey2 a@b\n' > "$S/authorized_keys"
run
[ "$HK" = "$(hostkeys)" ] && [ "$MID" = "$(cat "$R/etc/machine-id")" ] &&
    pass "again: host keys and machine-id kept" || fail "again: kept"
! grep -q '^useradd' "$LOG" && ! grep -q '^chpasswd' "$LOG" &&
    [ "$(grep -c '^alice:' "$R/etc/passwd")" = 1 ] &&
    pass "again: no user made again, no password without passhash" ||
    fail "again: user" "$(cat "$LOG")"
[ ! -e "$R/run/swmseed/update" ] &&
    grep -q AAAAkey2 "$K/authorized_keys" &&
    pass "again: update=no unflagged, keys laid again" ||
    fail "again: update, keys"

# new id
seed hostname h2 user alice id B
run
[ "$HK" != "$(hostkeys)" ] && [ "$MID" != "$(cat "$R/etc/machine-id")" ] &&
    [ "$(cat "$R/var/lib/swmseed/id")" = B ] &&
    pass "new id: host keys, machine-id made again; id kept" ||
    fail "new id"
[ "$(cat "$R/etc/hostname")" = h2 ] && pass "new id: hostname" ||
    fail "new id: hostname"

# bad: each field
HK=$(hostkeys)
seed hostname -bad user root update maybe id a/b passhash "$HASH"
run
[ "$RC" = 0 ] && [ "$(cat "$R/etc/hostname")" = h2 ] &&
    [ "$(cat "$R/var/lib/swmseed/id")" = B ] && [ "$HK" = "$(hostkeys)" ] &&
    ! grep -q '^useradd' "$LOG" && ! grep -q '^chpasswd' "$LOG" &&
    pass "bad: nothing changed" || fail "bad: changed" "$(cat "$LOG")"
said "hostname: not a name" && said "user: not a name" &&
    said "update: boot or no" && said "id: not an id" &&
    pass "bad: each said" || fail "bad: said" "$(cat "$W/err")"
seed user alice passhash '$2b$12$short'
run
said "passhash: not a bcrypt hash" && ! grep -q '^chpasswd' "$LOG" &&
    pass "bad: a short bcrypt hash, not set" || fail "bad: short hash"
seed user alice passhash '$1$abcdefgh$abcdefghijklmnopqrstuv'
run
said "passhash: not a bcrypt hash" && ! grep -q '^chpasswd' "$LOG" &&
    pass "bad: an md5 crypt hash, not set" || fail "bad: md5 hash"
seed user 'Alice' hostname "$(printf '%0254d' 0)"
run
said "user: not a name" && said "hostname: too long" &&
    pass "bad: a user in upper case, a hostname past 253" ||
    fail "bad: user, long hostname" "$(cat "$W/err")"

# system: a uid under 1000
seed user bin passhash "$HASH"
printf 'ssh-ed25519 AAAAkey3 a@b\n' > "$S/authorized_keys"
run
said "user bin: a system user" && [ ! -e "$R/bin/.ssh" ] &&
    ! grep -q '^chpasswd' "$LOG" &&
    pass "system: no keys, no password" || fail "system"

# nat: a NIC on a bridge, its own profile by its MAC; none, gone
NMD=$R/etc/NetworkManager/system-connections
NMC=$NMD/swmseed-nat.nmconnection
mkdir -p "$NMD" && : > "$NMD/swmseed-vmnat0.nmconnection"
seed nat_mac 52:54:00:aa:bb:cc nat_addr 10.83.87.5/24 nat_gw 10.83.87.1 \
    nat_dns 192.168.1.1
run
[ "$RC" = 0 ] && [ "$(stat -c %a "$NMC")" = 600 ] &&
    grep -qx 'mac-address=52:54:00:aa:bb:cc' "$NMC" &&
    grep -qx 'method=manual' "$NMC" &&
    grep -qx 'address1=10.83.87.5/24,10.83.87.1' "$NMC" &&
    grep -qx 'dns=192.168.1.1;' "$NMC" && grep -qx 'method=disabled' "$NMC" &&
    grep -qx 'route-metric=200' "$NMC" && ! grep -q nat "$W/err" &&
    [ ! -e "$NMD/swmseed-vmnat0.nmconnection" ] &&
    pass "nat: a static profile by MAC, 0600, gateway, resolver; vmnat0's gone" ||
    fail "nat: profile" "$(cat "$NMC" "$W/err")"
seed nat_mac 52:54:00:aa:bb nat_addr 10.83.87.5/24 nat_gw 10.83.87.1
run
said "nat: not well formed" && grep -q 52:54:00:aa:bb:cc "$NMC" &&
    pass "nat: a short MAC said, the profile kept" || fail "nat: bad MAC"
seed nat_mac 52:54:00:aa:bb:cc nat_addr 10.83.86.5/24 nat_gw 10.83.86.1 \
    nat_dns 10.83.86.1 nat1_mac 52:54:00:aa:bb:cd nat1_addr 10.83.85.5/24
run
[ "$RC" = 0 ] && grep -qx 'address1=10.83.86.5/24,10.83.86.1' "$NMC" &&
    grep -qx 'mac-address=52:54:00:aa:bb:cd' "$NMD/swmseed-nat1.nmconnection" &&
    grep -qx 'address1=10.83.85.5/24' "$NMD/swmseed-nat1.nmconnection" &&
    grep -qx 'never-default=true' "$NMD/swmseed-nat1.nmconnection" &&
    ! grep -q '^dns=' "$NMD/swmseed-nat1.nmconnection" &&
    pass "nat: a second NIC with no gateway, its address, no route" ||
    fail "nat: two NICs" "$(cat "$NMD/swmseed-nat1.nmconnection" "$W/err")"
seed hostname h2
run
[ ! -e "$NMC" ] && [ ! -e "$NMD/swmseed-nat1.nmconnection" ] &&
    pass "nat: none in the seed, the profiles gone" ||
    fail "nat: profile kept"

# no seed
rm -f "$R/dev/seed"
run
[ "$RC" = 0 ] && said "no seed" && ! grep -q '^mount' "$LOG" &&
    pass "no seed: nothing done" || fail "no seed"
! grep -Eq '^(findmnt|sfdisk|partx|resize2fs) ' "$LOG" &&
    pass "no seed: no grow in a sandbox (SWMSEED_ROOT)" ||
    fail "grow ran" "$(cat "$LOG")"

# vfat: a seed image mtools made, the fake mount reading it by mtools
if command -v mcopy >/dev/null && command -v mkfs.vfat >/dev/null; then
	printf 'h3\n' > "$W/hostname"
	mkfs.vfat -F 12 -n SWMSEED -C "$W/seed.img" 1440 >/dev/null &&
	    mcopy -i "$W/seed.img" "$W/hostname" ::hostname &&
	    ln -sfn "$W/seed.img" "$R/dev/seed"
	run
	[ "$(cat "$R/etc/hostname")" = h3 ] &&
	    pass "vfat: hostname from an mtools seed" ||
	    fail "vfat" "$(cat "$W/err")"
else
	skip_note "no mtools: the vfat seed" 1
fi

tally_done
