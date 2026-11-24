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
# test_vm_seed_openbsd -- the OpenBSD image's seed script
# (swmseed-openbsd.sh) on a sandbox root, SWMSEED_ROOT: OpenBSD's
# commands (sysctl, disklabel, mount_msdos, umount, useradd, su, pwd_mkdb,
# hostname, rcctl, fdisk, growfs, ifconfig) are fakes on PATH that
# log and work in the sandbox; ssh-keygen is the real one, under the
# sandbox's prefix.  No host mount, no host /etc.  The seed is a
# directory the fake mount_msdos copies, read-only; the seed disk sd1,
# no DUID, 2880 sectors as disklabel says.
#
#   fresh     hostname in myname, user in wheel, keys, password hash,
#             doas.conf, update=boot; the first id kept, host keys made
#   CRLF      a field's CR dropped, the rest whole
#   again     the same id: keys kept, no user made again
#   new id    host keys and random.seed made again, sshd's restart
#   bad       each field not well formed: skipped, said, nothing changed
#   nat       a NIC on a bridge by its lladdr (a fake ifconfig): its
#             hostname.if static, DHCP off, its route after DHCP's; the
#             resolver one line ours, again, the NIC's resolvd line
#             dropped and another NIC's kept; a MAC no NIC has said; a
#             second, nat1, with no gateway (vmisolated0's): no route
#   no seed   no 2880-sector sd with no DUID: nothing, exit 0
#   grow      grow in a sandbox: nothing run, exit 0
#
# usage: sh test_vm_seed_openbsd.sh <swmseed-openbsd.sh>
#

set -u

SEED_SH="${1:?usage: test_vm_seed_openbsd.sh <swmseed-openbsd.sh>}"
. "$(dirname "$0")/tally.sh"
PLAN=22

command -v ssh-keygen >/dev/null || skip "no ssh-keygen"
W=$(mktemp -d "${TMPDIR:-/tmp}/test_vm_seed_openbsd.XXXXXX") || skip "mktemp"
trap 'chmod -R u+w "$W" 2>/dev/null; rm -rf -- "${W:?}"' EXIT
R=$W/root
F=$W/bin
S=$W/seed
LOG=$W/log
HASH='$2b$12$abcdefghijklmnopqrstuuABCDEFGHIJKLMNOPQRSTUVWXYZ01234'

mkdir -p "$R/etc/ssh" "$R/dev" "$R/home" "$R/var/run" "$R/var/db" "$F" "$S"
printf 'root:*:0:0:Charlie &:/root:/bin/ksh\n' > "$R/etc/passwd"
printf 'daemon:*:1:1::/root:/sbin/nologin\n' >> "$R/etc/passwd"
printf 'root:*:0:0::0:0:root &:/root:/bin/ksh\n' > "$R/etc/master.passwd"
printf 'daemon:*:1:1::0:0::/root:/sbin/nologin\n' >> "$R/etc/master.passwd"
printf 'planted\n' > "$R/etc/ssh/ssh_host_old_key"

# fake <name>: a fake on PATH that logs its words, one line, to LOG,
# then runs its body, stdin.
fake() {
	{ printf '#!/bin/sh\nprintf "%%s\\n" "%s $*" >> "%s"\n' "$1" "$LOG"
	  cat; } > "$F/$1"
	chmod +x "$F/$1"
}
fake sysctl <<'EOF'
cat "$SWMSEED_ROOT/disknames"
EOF
fake disklabel <<'EOF'
[ "$1" = sd1 ] && [ -e "$SWMSEED_ROOT/dev/sd1c" ] &&
    printf 'total sectors: 2880\n' || printf 'total sectors: 41943040\n'
EOF
fake mount_msdos <<'EOF'
for a; do dev=$mnt; mnt=$a; done
case $dev in */sd1c) ;; *) exit 1 ;; esac
[ -d "$dev" ] || exit 1
cp -R "$dev/." "$mnt/" && chmod -R a-w "$mnt"
EOF
fake umount <<'EOF'
for a; do mnt=$a; done
chmod -R u+w "${mnt:?}" && find "${mnt:?}" -mindepth 1 -delete
exit 0
EOF
fake useradd <<'EOF'
for a; do u=$a; done
n=$(wc -l < "$SWMSEED_ROOT/etc/passwd")
printf '%s:*:%d:%d::/home/%s:/bin/ksh\n' "$u" $((998 + n)) \
    $((998 + n)) "$u" >> "$SWMSEED_ROOT/etc/passwd"
printf '%s:*:%d:%d::0:0::/home/%s:/bin/ksh\n' "$u" $((998 + n)) \
    $((998 + n)) "$u" >> "$SWMSEED_ROOT/etc/master.passwd"
mkdir -p "$SWMSEED_ROOT/home/$u"
EOF
for _c in rcctl fdisk growfs; do
	fake "$_c" < /dev/null
done
fake ifconfig <<'EOF'
printf 'lo0: flags=2008049<UP,LOOPBACK>\n\tindex 3 priority 0 llprio 3\n'
printf 'vio0: flags=808843<UP,BROADCAST>\n\tlladdr 52:54:00:aa:bb:01\n'
printf 'vio1: flags=808843<UP,BROADCAST>\n\tlladdr 52:54:00:aa:bb:02\n'
EOF
fake hostname <<'EOF'
exit 1
EOF
# su -s <shell> <user>: the rest run by sh as this user.
fake su <<'EOF'
shift 3
exec /bin/sh "$@"
EOF
# pwd_mkdb: its file made master.passwd, as the real one renames it.
fake pwd_mkdb <<'EOF'
for a; do f=$a; done
mv -f "$f" "$SWMSEED_ROOT/etc/master.passwd"
EOF

# seed <file> <value>...: the seed's files, each its one line.
seed() {
	find "$S" -mindepth 1 -delete
	while [ $# -ge 2 ]; do
		printf '%s\n' "$2" > "$S/$1"
		shift 2
	done
	ln -sfn "$S" "$R/dev/sd1c"
	printf 'sd0:d2e2305c6e9412fc,sd1:,cd0:\n' > "$R/disknames"
}

# run: the script on the sandbox; its stderr in $W/err, LOG cleared.
run() {
	: > "$LOG"
	PATH="$F:$PATH" SWMSEED_ROOT="$R" sh "$SEED_SH" "$@" 2> "$W/err"
}

logged() {
	grep -q "$1" "$LOG"
}

# fresh
seed hostname vm1 user alice authorized_keys 'ssh-ed25519 AAAAC3 a@b' \
    passhash "$HASH" update boot id 0123abcd
run
RC=$?
[ $RC = 0 ] && [ "$(cat "$R/etc/myname")" = vm1 ] &&
    pass "fresh: exit 0, myname the seed's" || fail "fresh: myname" \
    "rc $RC: $(cat "$W/err")"
grep -q '^alice:\*:1000:' "$R/etc/passwd" &&
    logged '^useradd -m -G wheel -s /bin/ksh alice$' &&
    pass "fresh: alice made, in wheel, ksh" || fail "fresh: user" \
    "$(cat "$LOG")"
[ "$(cat "$R/home/alice/.ssh/authorized_keys")" = 'ssh-ed25519 AAAAC3 a@b' ] &&
    [ "$(stat -c %a "$R/home/alice/.ssh/authorized_keys")" = 600 ] &&
    [ "$(stat -c %a "$R/home/alice/.ssh")" = 700 ] &&
    logged '^su -s /bin/sh alice -c ' && ! logged '^chown' &&
    pass "fresh: authorized_keys laid, 0600, .ssh 0700, by alice" ||
    fail "fresh: keys"
[ "$(grep '^alice:' "$R/etc/master.passwd" | cut -d: -f2)" = "$HASH" ] &&
    logged "^pwd_mkdb -p -u alice $R/etc/ptmp\$" && [ ! -e "$R/etc/ptmp" ] &&
    ! grep -qF "$HASH" "$LOG" &&
    pass "fresh: the password hash set by pwd_mkdb, in no argument" ||
    fail "fresh: password" "$(cat "$LOG" "$R/etc/master.passwd")"
logged '^mount_msdos -m 700 ' && pass "fresh: the seed mounted 0700" ||
    fail "fresh: mount_msdos" "$(cat "$LOG")"
[ "$(cat "$R/etc/doas.conf")" = 'permit persist :wheel' ] &&
    [ "$(stat -c %a "$R/etc/doas.conf")" = 600 ] &&
    pass "fresh: doas.conf permit persist :wheel, 0600" || fail "fresh: doas"
[ "$(cat "$R/var/db/swmseed/id")" = 0123abcd ] &&
    [ ! -e "$R/etc/ssh/ssh_host_old_key" ] &&
    [ -s "$R/etc/ssh/ssh_host_ed25519_key" ] &&
    [ -e "$R/var/run/swmseed-update" ] &&
    pass "fresh: the first id kept, host keys made, update=boot" ||
    fail "fresh: id" "$(ls "$R/etc/ssh" "$R/var/run")"

# CRLF
printf 'tester\r\n' > "$S/user"
printf 'vmcr\r\n' > "$S/hostname"
run
grep -q '^tester:' "$R/etc/passwd" && [ "$(cat "$R/etc/myname")" = vmcr ] &&
    pass "CRLF: CR dropped, the rest whole (tester)" ||
    fail "CRLF" "$(cat "$R/etc/passwd" "$R/etc/myname")"

K0=$(cat "$R/etc/ssh/ssh_host_ed25519_key.pub")

# again
seed hostname vm1 user alice authorized_keys 'ssh-ed25519 AAAAC3 a@b' \
    passhash "$HASH" update no id 0123abcd
run
! logged '^useradd' &&
    [ "$(cat "$R/etc/ssh/ssh_host_ed25519_key.pub")" = "$K0" ] &&
    ! logged '^rcctl' && [ ! -e "$R/var/run/swmseed-update" ] &&
    pass "again: no user made, keys kept, no update" ||
    fail "again" "$(cat "$LOG")"

# new id
seed hostname vm2 user alice id 99ff
run
[ "$(cat "$R/etc/ssh/ssh_host_ed25519_key.pub")" != "$K0" ] &&
    [ "$(stat -c %s "$R/etc/random.seed")" = 512 ] &&
    [ "$(cat "$R/var/db/swmseed/id")" = 99ff ] &&
    pass "new id: host keys and random.seed made again, id kept" ||
    fail "new id" "$(ls -l "$R/etc" "$R/etc/ssh"; cat "$W/err")"
K=$(cat "$R/etc/ssh/ssh_host_ed25519_key.pub")

# bad
cp "$R/etc/passwd" "$W/passwd.before"
seed hostname '-x' user 'Bad!' passhash nothash id 'a b' update sometimes
run
RC=$?
[ $RC = 0 ] && [ "$(cat "$R/etc/myname")" = vm2 ] &&
    grep -q 'hostname: not a name' "$W/err" &&
    grep -q 'user: not a name' "$W/err" && grep -q 'id: not an id' "$W/err" &&
    grep -q 'update: boot or no' "$W/err" &&
    cmp -s "$R/etc/passwd" "$W/passwd.before" &&
    [ "$(cat "$R/etc/ssh/ssh_host_ed25519_key.pub")" = "$K" ] &&
    pass "bad: each said, nothing changed" || fail "bad" "$(cat "$W/err")"
seed user alice passhash nothash
run
grep -q 'passhash: not a bcrypt hash' "$W/err" && ! logged '^pwd_mkdb' &&
    pass "bad: a passhash not bcrypt, not set" || fail "bad passhash"
printf 'held\n' > "$R/etc/ptmp"
cp "$R/etc/master.passwd" "$W/master.before"
seed user alice passhash "$HASH"
run
grep -q 'passhash: not set, /etc/ptmp held' "$W/err" && ! logged '^pwd_mkdb' &&
    [ "$(cat "$R/etc/ptmp")" = held ] &&
    cmp -s "$R/etc/master.passwd" "$W/master.before" &&
    pass "bad: /etc/ptmp held, its holder's: not set, nothing changed" ||
    fail "bad: ptmp held" "$(cat "$W/err")"
rm -f "$R/etc/ptmp"
seed user root
run
grep -q 'user: not a name' "$W/err" && ! logged '^useradd' &&
    pass "bad: root refused" || fail "bad root"
seed user daemon
run
grep -q 'user daemon: a system user' "$W/err" && ! logged '^pwd_mkdb' &&
    pass "bad: a system user, no keys, no password" ||
    fail "bad system" "$(cat "$W/err")"

# nat: a NIC on a bridge, vio1 by its lladdr: static, its route after
# DHCP's, DHCP off; the resolver our line, the file's others kept
printf 'nameserver 192.168.1.1 # resolvd: vio0\nlookup file bind\n' \
    > "$R/etc/resolv.conf"
seed nat_mac 52:54:00:aa:bb:02 nat_addr 10.83.87.5/24 nat_gw 10.83.87.1 \
    nat_dns 192.168.1.1
run
printf '!ifconfig vio1 inet -autoconf\ninet 10.83.87.5/24\n!route -qn add -priority 60 default 10.83.87.1\n' \
    > "$W/hn.want"
cmp -s "$R/etc/hostname.vio1" "$W/hn.want" &&
    [ "$(stat -c %a "$R/etc/hostname.vio1")" = 640 ] &&
    [ ! -e "$R/etc/hostname.vio0" ] && grep -q 'nat vio1: ' "$W/err" &&
    pass "nat: vio1's hostname.if static, 0640; vio0's left" ||
    fail "nat: hostname.vio1" "$(cat "$R/etc/hostname.vio1" "$W/err")"
seed nat_mac 52:54:00:aa:bb:02 nat_addr 10.83.87.6/24 nat_gw 10.83.87.1 \
    nat_dns 10.83.87.1
# vio1's old lease's line, as the image build's user net leaves one.
printf 'nameserver 10.0.2.3 # resolvd: vio1\n' >> "$R/etc/resolv.conf"
run
[ "$(grep -c '# swmseed$' "$R/etc/resolv.conf")" = 1 ] &&
    grep -qx 'nameserver 10.83.87.1 # swmseed' "$R/etc/resolv.conf" &&
    ! grep -q '# resolvd: vio1$' "$R/etc/resolv.conf" &&
    grep -qx 'lookup file bind' "$R/etc/resolv.conf" &&
    grep -q '# resolvd: vio0$' "$R/etc/resolv.conf" &&
    grep -qx 'inet 10.83.87.6/24' "$R/etc/hostname.vio1" &&
    pass "nat: again, one line ours; vio1's resolvd line gone, vio0's kept" ||
    fail "nat: resolv.conf" "$(cat "$R/etc/resolv.conf")"
seed nat_mac 52:54:00:aa:bb:09 nat_addr 10.83.87.5/24 nat_gw 10.83.87.1
run
grep -q 'nat 52:54:00:aa:bb:09: no NIC' "$W/err" &&
    grep -qx 'inet 10.83.87.6/24' "$R/etc/hostname.vio1" &&
    pass "nat: a MAC no NIC has, said, nothing written" ||
    fail "nat: no NIC" "$(cat "$W/err")"
seed nat_mac 52:54:00:aa:bb:01 nat_addr 10.83.86.5/24 nat_gw 10.83.86.1 \
    nat_dns 10.83.86.1 nat1_mac 52:54:00:aa:bb:02 nat1_addr 10.83.85.5/24
run
printf '!ifconfig vio1 inet -autoconf\ninet 10.83.85.5/24\n' > "$W/hn.want"
cmp -s "$R/etc/hostname.vio1" "$W/hn.want" &&
    grep -qx '!route -qn add -priority 60 default 10.83.86.1' \
    "$R/etc/hostname.vio0" &&
    grep -qx 'nameserver 10.83.86.1 # swmseed' "$R/etc/resolv.conf" &&
    grep -q 'nat1 vio1: 10.83.85.5/24' "$W/err" &&
    pass "nat: two NICs, the second's no gateway: no route, no resolver" ||
    fail "nat: two NICs" "$(cat "$R/etc/hostname.vio1" "$W/err")"

# no seed
rm -f "$R/dev/sd1c"
printf 'sd0:d2e2305c6e9412fc,cd0:\n' > "$R/disknames"
run
RC=$?
[ $RC = 0 ] && grep -q 'no seed' "$W/err" && ! logged '^mount_msdos' &&
    pass "no seed: said, nothing mounted, exit 0" || fail "no seed"
printf 'sd0:d2e2305c6e9412fc,sd1:abcd,cd0:\n' > "$R/disknames"
run
grep -q 'no seed' "$W/err" && pass "no seed: an sd with a DUID is none" ||
    fail "no seed: DUID"

# grow
run grow
RC=$?
[ $RC = 0 ] && [ ! -s "$LOG" ] && pass "grow: nothing in a sandbox" ||
    fail "grow" "$(cat "$LOG")"

tally_done
