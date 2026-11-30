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
# swmseed -- an OpenBSD clone's identity from its seed disk, each boot
# (/etc/rc.local, after sshd; swmtool vm image build openbsd-8.0's prep
# boot lays it as /usr/local/libexec/swmseed).  The seed is a whole-disk
# FAT12, 2880 sectors, no disklabel of its own: the sd with no DUID in
# hw.disknames, mounted read-only:
#
#   hostname         the host's name, /etc/myname
#   user             a login: made once, in wheel (doas, permit persist)
#   authorized_keys  that user's, laid at each boot
#   passhash         that user's password, a bcrypt hash ($2b$), set at
#                    each boot: the console's login and doas's; sshd
#                    takes keys alone
#   update           boot: syspatch, then pkg_add -u, each boot, in the
#                    background, each bounded; no, or none: not
#   id               the clone's: kept in /var/db/swmseed/id; one not
#                    the kept one makes new ssh host keys and a new
#                    /etc/random.seed, then sshd restarted (rc started it
#                    before rc.local); none kept yet is not the kept
#                    one: a base image booted to update it has keys.
#                    The rest of the seed is laid each boot.
#   nat_mac, nat_addr, nat_gw, nat_dns
#                    a NIC on a bridge of the box's (vmfull0, vmguest0,
#                    vmisolated0), by its lladdr: its hostname.if
#                    static, the address and, with a gateway, the
#                    default route, that route after a DHCP NIC's
#                    (-priority 60, dhcpleased's 58); netstart on it;
#                    the resolver a line of resolv.conf ending
#                    "# swmseed", resolvd's lines of that NIC dropped.
#                    No DHCP there
#   nat1_*, nat2_*   a second and a third such NIC, the same, a
#                    resolver's line ending "# swmseed nat1" ("nat2")
#
# A field that is not well formed is skipped and said; no seed is no
# work.  SWMSEED_ROOT is the root it works on: unset at boot, a sandbox
# in a test, where the update is skipped.
#
# swmseed grow (/etc/rc.securelevel, before securelevel 1 shuts the
# raw disk, before sshd): /home, the root disk's last partition, to its
# disk's end once the disk is larger: a new GPT, the EFI system
# partition as it was (fdisk -g -b), the disklabel's bounds the GPT's
# OpenBSD partition, /home's size their most, then growfs on it
# unmounted.  / does not grow: growfs takes no mounted file system.
#

set -u

R=${SWMSEED_ROOT:-}
MNT=$R/var/run/swmseed
STATE=$R/var/db/swmseed
KEYS_MAX=65536
UPDATE_S=1800

say() {
	printf 'swmseed: %s\n' "$*" >&2
}

# field <name>: the seed's file's first line, CR dropped; "" when none.
field() {
	[ -f "$MNT/$1" ] || return 0
	sed -n 1p "$MNT/$1" | tr -d '\r'
}

# disk_of <duid>: the disk hw.disknames gives it; "" for none, the seed.
disk_of() {
	for _e in $(sysctl -n hw.disknames | tr , ' '); do
		[ "${_e#*:}" = "$1" ] && printf '%s\n' "${_e%%:*}" && return
	done
}

# label <disk> <field>: disklabel's "<field>: n".
label() {
	disklabel "$1" 2>/dev/null | sed -n "s/^$2: //p"
}

# gpt <disk> <type>: the size of its GPT's partition of type, fdisk's.
gpt() {
	fdisk "$1" | sed -n "s/.*$2.*: *\([0-9][0-9]*\) *\].*/\1/p"
}

# grow: /home to the end of its disk, once the disk is larger.  The
# EFI system partition at 64, as the installer's fdisk -g lays it.
grow() {
	_h=$(awk '$2 == "/home" { print $1 }' /etc/fstab)
	_d=$(disk_of "${_h%%.*}")
	_p=${_h##*.}
	[ -n "$_d" ] && [ -n "$_p" ] || return 0
	_t=$(label "$_d" "total sectors")
	_e=$(label "$_d" boundend)
	[ $((_t - _e)) -gt 4096 ] 2>/dev/null || return 0
	say "/home: to the end of $_d"
	_esp=$(gpt "$_d" "EFI Sys")
	[ -n "$_esp" ] && fdisk "$_d" | grep -q "EFI Sys.*\[ *64:" &&
	    timeout 60 fdisk -gy -b "$_esp" "$_d" >/dev/null &&
	    _n=$(gpt "$_d" OpenBSD) && [ -n "$_n" ] &&
	    printf 'b\n\n%s\nc %s\n*\nw\nq\n' "$_n" "$_p" |
	    timeout 60 disklabel -E "$_d" >/dev/null ||
	    { say "/home: not grown"; return 0; }
	umount /home || { say "/home: busy, not grown"; return 0; }
	timeout 600 growfs -y "/dev/r$_d$_p" >/dev/null ||
	    say "/home: growfs failed"
	timeout 600 fsck -y "/dev/r$_d$_p" >/dev/null 2>&1
	mount /home || say "/home: not mounted"
}
if [ "${1:-}" = grow ]; then
	[ -n "$R" ] || grow
	exit 0
fi

# The seed: an sd, no DUID, 2880 sectors.
DEV=
for e in $(sysctl -n hw.disknames | tr , ' '); do
	d=${e%%:*}
	case $d in
	sd[0-9]*) ;;
	*) continue ;;
	esac
	[ -z "${e#*:}" ] && [ "$(label "$d" "total sectors")" = 2880 ] &&
	    DEV=$d && break
done
if [ -z "$DEV" ]; then
	say "no seed"
	exit 0
fi
mkdir -p "$MNT" || exit 1
# -m 700: the seed root's alone; its passhash no user's to read.
if ! mount_msdos -m 700 -o ro,nodev,nosuid,noexec "$R/dev/${DEV}i" \
    "$MNT" 2>/dev/null && ! mount_msdos -m 700 -o ro,nodev,nosuid,noexec \
    "$R/dev/${DEV}c" "$MNT"; then
	say "seed: not mounted"
	exit 1
fi
trap 'umount "$MNT" 2>/dev/null' EXIT

h=$(field hostname)
case $h in
"") ;;
-*|.*|*[!A-Za-z0-9.-]*)
	say "hostname: not a name" ;;
*)
	if [ ${#h} -gt 253 ]; then
		say "hostname: too long"
	else
		printf '%s\n' "$h" > "$R/etc/myname"
		[ -n "$R" ] || hostname "$h"
	fi ;;
esac

# nat_if <mac>: the interface whose lladdr is mac, ifconfig's.
nat_if() {
	ifconfig | awk -v m="$1" '/^[a-z]/ { i = $1; sub(/:$/, "", i) }
	    $1 == "lladdr" && $2 == m { print i; exit }'
}

# nat_one <p>: the seed's NIC <p> (nat, nat1, nat2) static (above); its
# resolver line ours alone, "# swmseed" (nat's) or "# swmseed <p>",
# resolvd's lines of that NIC dropped -- a lease's it took before, the
# image build's user net's among them: it takes none now, and resolvd
# would keep them ahead of ours -- the file's other lines kept, a lan0
# NIC's resolvd's among them.
nat_one() {
	_m=$(field "$1"_mac) _a=$(field "$1"_addr) _g=$(field "$1"_gw)
	_d=$(field "$1"_dns) _t="# swmseed"
	[ "$1" = nat ] || _t="# swmseed $1"
	[ -n "$_m" ] || return 0
	case $_m$_a$_g$_d in
	*[!0-9a-f:./]*) _m= ;;
	esac
	if [ ${#_m} -ne 17 ] || [ -z "$_a" ]; then
		say "$1: not well formed"
		return 0
	fi
	_i=$(nat_if "$_m")
	if [ -z "$_i" ]; then
		say "$1 $_m: no NIC"
		return 0
	fi
	# DHCP off on it first: the image's hostname.vio0 had it on.
	{ printf '!ifconfig %s inet -autoconf\ninet %s\n' "$_i" "$_a" &&
	  if [ -n "$_g" ]; then
		printf '!route -qn add -priority 60 default %s\n' "$_g"
	  fi
	} > "$R/etc/hostname.$_i.new" &&
	    chmod 0640 "$R/etc/hostname.$_i.new" &&
	    mv -f "$R/etc/hostname.$_i.new" "$R/etc/hostname.$_i" ||
	    { say "hostname.$_i: not written"; return 0; }
	{ grep -v -e "$_t\$" -e "# resolvd: $_i\$" \
	    "$R/etc/resolv.conf" 2>/dev/null
	  [ -z "$_d" ] || printf 'nameserver %s %s\n' "$_d" "$_t"
	} > "$R/etc/resolv.conf.new" &&
	    mv -f "$R/etc/resolv.conf.new" "$R/etc/resolv.conf" ||
	    say "resolv.conf: not written"
	[ -n "$R" ] || sh /etc/netstart "$_i" ||
	    say "netstart $_i: failed"
	say "$1 $_i: $_a"
}

# nat: each NIC the seed names on a bridge of the box's (nat_one).
nat() {
	for _p in nat nat1 nat2; do
		nat_one "$_p"
	done
}

# user_home <user>: its home, when in passwd with a uid 1000 or more.
user_home() {
	while IFS=: read -r _n _x _uid _gid _g _home _sh; do
		[ "$_n" = "$1" ] || continue
		[ "$_uid" -ge 1000 ] 2>/dev/null || return 1
		printf '%s\n' "$_home"
		return 0
	done < "$R/etc/passwd"
	return 1
}

# keys <user> <home>: the seed's authorized_keys laid in home's .ssh by
# the user (su), not by root: a link the user puts there leads where the
# user may write anyway, never to root's files.
keys() {
	_k=$MNT/authorized_keys
	[ -f "$_k" ] || return 0
	if [ $(($(wc -c < "$_k"))) -gt "$KEYS_MAX" ]; then
		say "authorized_keys: too big"
		return 0
	fi
	su -s /bin/sh "$1" -c 'umask 077 && mkdir -p "$0" && chmod 0700 "$0" &&
	    cat > "$0/authorized_keys.new" &&
	    mv -f "$0/authorized_keys.new" "$0/authorized_keys"' \
	    "$R$2/.ssh" < "$_k" || say "authorized_keys: not laid"
}

# pass <user>: the seed's passhash, a bcrypt hash, as user's password:
# user's line of master.passwd, the hash on awk's stdin, into /etc/ptmp
# (vipw's lock), then pwd_mkdb.  usermod -p would show it to every ps.
pass() {
	_p=$(field passhash)
	[ -n "$_p" ] || return 0
	if ! printf '%s\n' "$_p" |
	    grep -Eqx '\$2b\$[0-9]{2}\$[./A-Za-z0-9]{53}'; then
		say "passhash: not a bcrypt hash"
		return 0
	fi
	if ! (set -C; umask 077; : > "$R/etc/ptmp") 2>/dev/null; then
		say "passhash: not set, /etc/ptmp held"
		return 0
	fi
	printf '%s\n' "$_p" | awk -F: -v OFS=: -v u="$1" \
	    'BEGIN { getline h < "/dev/stdin" } $1 == u { $2 = h } 1' \
	    "$R/etc/master.passwd" > "$R/etc/ptmp" &&
	    pwd_mkdb -p -u "$1" "$R/etc/ptmp" && return 0
	rm -f "$R/etc/ptmp"
	say "passhash: not set"
}

u=$(field user)
case $u in
"") ;;
root|[!a-z_]*|*[!a-z0-9_-]*)
	say "user: not a name" ;;
*)
	if [ ${#u} -gt 31 ]; then
		say "user: too long"
	elif ! grep -q "^$u:" "$R/etc/passwd" &&
	    ! useradd -m -G wheel -s /bin/ksh "$u"; then
		say "user $u: not made"
	elif ! home=$(user_home "$u"); then
		say "user $u: a system user"
	else
		keys "$u" "$home"
		pass "$u"
		if [ "$(cat "$R/etc/doas.conf" 2>/dev/null)" != \
		    "permit persist :wheel" ]; then
			printf 'permit persist :wheel\n' > "$R/etc/doas.conf" &&
			    chmod 0600 "$R/etc/doas.conf" ||
			    say "doas.conf: not written"
		fi
	fi ;;
esac

id=$(field id)
case $id in
"") ;;
*[!A-Za-z0-9-]*)
	say "id: not an id" ;;
*)
	old=$(cat "$STATE/id" 2>/dev/null)
	if [ ${#id} -gt 64 ]; then
		say "id: too long"
	elif [ "$id" != "$old" ]; then
		rm -f "$R"/etc/ssh/ssh_host_*
		ssh-keygen -q -t ed25519 -N "" \
		    -f "$R/etc/ssh/ssh_host_ed25519_key" ||
		    say "ssh host key: not made"
		dd if=/dev/random of="$R/etc/random.seed" bs=512 count=1 \
		    2>/dev/null && chmod 0600 "$R/etc/random.seed" ||
		    say "random.seed: not made"
		[ -n "$R" ] || rcctl restart sshd >/dev/null ||
		    say "sshd: not restarted"
		mkdir -p "$STATE" &&
		    printf '%s\n' "$id" > "$STATE/id.new" &&
		    mv -f "$STATE/id.new" "$STATE/id" ||
		    say "id: not kept"
		say "new id $id"
	fi ;;
esac

nat

rm -f "$R/var/run/swmseed-update"
case $(field update) in
boot)
	if [ -n "$R" ]; then
		: > "$R/var/run/swmseed-update"
	else
		( timeout "$UPDATE_S" syspatch
		  timeout "$UPDATE_S" pkg_add -u ) \
		    > /var/log/swmseed-update.log 2>&1 &
	fi ;;
""|no)	;;
*)	say "update: boot or no" ;;
esac
exit 0
