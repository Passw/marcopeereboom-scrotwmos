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
# swmseed -- a clone's identity from its seed disk, before sshd
# (swmseed.service; swmtool vm image build bakes it in).  The seed is
# the vfat (FAT12) file system labelled SWMSEED, a whole disk, found by
# findfs and mounted read-only:
#
#   hostname         the host's name
#   user             a login: made once, in wheel (sudo)
#   authorized_keys  that user's, laid at each boot
#   passhash         that user's password, a bcrypt hash ($2b$), set at
#                    each boot: the console's login and sudo's; sshd
#                    takes keys alone
#   update           boot: dnf -y upgrade once a boot (swmseed-update);
#                    no, or none: not
#   id               the clone's: a new one makes new ssh host keys and
#                    a new /etc/machine-id, then is kept in
#                    /var/lib/swmseed/id
#   nat_mac, nat_addr, nat_gw, nat_dns
#                    a NIC on a bridge of the box's (vmfull0, vmguest0,
#                    vmisolated0), by its MAC: its address, gateway and
#                    resolver, static, a NetworkManager profile of its
#                    own (swmseed runs before NetworkManager); no DHCP
#                    there.  No gateway (an isolated bridge's, a second
#                    bridge's): no route.  None: that profile gone
#   nat1_*, nat2_*   a second and a third such NIC, the same
#
# A field that is not well formed is skipped and said; no seed is no
# work.  Before the seed, each boot, the root grows to its disk's end
# (grow).  SWMSEED_ROOT is the root it works on: unset at boot, a
# sandbox in a test, where grow is skipped.
#

set -u

R=${SWMSEED_ROOT:-}
RUN=$R/run/swmseed
MNT=$RUN/mnt
STATE=$R/var/lib/swmseed
KEYS_MAX=65536
NMD=$R/etc/NetworkManager/system-connections

say() {
	printf 'swmseed: %s\n' "$*" >&2
}

# field <name>: the seed's file's first line, CR dropped; "" when none.
field() {
	[ -f "$MNT/$1" ] || return 0
	sed -n '1{s/\r$//;p;}' "$MNT/$1"
}

# relabel <path>...: SELinux labels, when it has restorecon.
relabel() {
	! command -v restorecon >/dev/null || restorecon -R "$@"
}

# user_ent <user>: its uid, gid and home into uid, gid and home, when in
# passwd with a uid 1000 or more.
user_ent() {
	while IFS=: read -r _n _x uid gid _g home _sh; do
		[ "$_n" = "$1" ] || continue
		[ "$uid" -ge 1000 ] 2>/dev/null
		return
	done < "$R/etc/passwd"
	return 1
}

# keys: the seed's authorized_keys laid in home's .ssh by the user
# (setpriv to uid and gid), not by root: a link the user puts there leads
# where the user may write anyway, never to root's files.
keys() {
	_k=$MNT/authorized_keys
	[ -f "$_k" ] || return 0
	if [ $(($(wc -c < "$_k"))) -gt "$KEYS_MAX" ]; then
		say "authorized_keys: too big"
		return 0
	fi
	setpriv --reuid="$uid" --regid="$gid" --clear-groups sh -c \
	    'umask 077 && mkdir -p "$0" && chmod 0700 "$0" &&
	    cat > "$0/authorized_keys.new" &&
	    mv -f "$0/authorized_keys.new" "$0/authorized_keys"' \
	    "$R$home/.ssh" < "$_k" || say "authorized_keys: not laid"
	relabel "$R$home/.ssh"
}

# pass <user>: the seed's passhash, a bcrypt hash, as user's password;
# chpasswd's stdin, never an argument a ps would show.
pass() {
	_p=$(field passhash)
	[ -n "$_p" ] || return 0
	if ! printf '%s\n' "$_p" |
	    grep -Eqx '\$2b\$[0-9]{2}\$[./A-Za-z0-9]{53}'; then
		say "passhash: not a bcrypt hash"
	elif ! printf '%s:%s\n' "$1" "$_p" | chpasswd -e; then
		say "passhash: not set"
	fi
}

# nat_one <p>: the seed's NIC <p> (nat, nat1, nat2) static, a profile
# swmseed-<p> bound to its MAC, ahead of any other for that NIC
# (autoconnect-priority); with a gateway, its default route after a DHCP
# NIC's (route-metric), else none (never-default); no IPv6.  No <p>_mac:
# the profile gone.
nat_one() {
	_c=$NMD/swmseed-$1.nmconnection
	_m=$(field "$1"_mac) _a=$(field "$1"_addr) _g=$(field "$1"_gw)
	_d=$(field "$1"_dns)
	if [ -z "$_m" ]; then
		rm -f "$_c"
		return 0
	fi
	case $_m$_a$_g$_d in
	*[!0-9a-f:./]*) _m= ;;
	esac
	if [ ${#_m} -ne 17 ] || [ -z "$_a" ]; then
		say "$1: not well formed"
		return 0
	fi
	mkdir -p "$NMD" && {
		printf '[connection]\nid=swmseed-%s\ntype=ethernet\n' "$1"
		printf 'autoconnect-priority=100\n\n'
		printf '[ethernet]\nmac-address=%s\n\n' "$_m"
		if [ -n "$_g" ]; then
			printf '[ipv4]\nmethod=manual\naddress1=%s,%s\n' \
			    "$_a" "$_g"
			printf 'route-metric=200\n'
		else
			printf '[ipv4]\nmethod=manual\naddress1=%s\n' "$_a"
			printf 'never-default=true\n'
		fi
		[ -z "$_d" ] || printf 'dns=%s;\nignore-auto-dns=true\n' "$_d"
		printf '\n[ipv6]\nmethod=disabled\n'
	} > "$_c.new" && chmod 0600 "$_c.new" && mv -f "$_c.new" "$_c" ||
	    say "$1: not laid"
	relabel "$_c"
}

# nat: each NIC the seed names on a bridge of the box's (nat_one); the
# profile of an image before them, swmseed-vmnat0, gone.
nat() {
	rm -f "$NMD/swmseed-vmnat0.nmconnection"
	for _p in nat nat1 nat2; do
		nat_one "$_p"
	done
}

# grow: the root partition to its disk's end, then its ext4, online:
# swmtool vm create's disk is larger than the image's.  Each boot,
# bounded, never fatal; nothing to do once grown.  GPT's backup header
# goes to the disk's end first, or the partition could not pass the
# image's.
grow() {
	_dev=$(findmnt -nro SOURCE /) && [ -b "$_dev" ] || return 0
	[ "$(findmnt -nro FSTYPE /)" = ext4 ] || return 0
	_s=/sys/class/block/${_dev##*/}
	[ -r "$_s/partition" ] || return 0
	_n=$(cat "$_s/partition")
	_d=$(basename "$(readlink -f "$_s/..")")
	_end=$(($(cat "$_s/start") + $(cat "$_s/size")))
	if [ $(($(cat "/sys/block/$_d/size") - _end)) -ge 2048 ]; then
		say "$_dev: to the end of /dev/$_d"
		timeout 60 sfdisk -q --no-reread --no-tell-kernel \
		    --relocate gpt-bak-std "/dev/$_d" >/dev/null 2>&1
		echo ", +" | timeout 60 sfdisk -q --no-reread --no-tell-kernel \
		    -N "$_n" "/dev/$_d" &&
		    timeout 60 partx -u -n "$_n" "/dev/$_d" ||
		    { say "$_dev: not grown"; return 0; }
	fi
	timeout 600 resize2fs "$_dev" >/dev/null 2>&1 ||
	    say "$_dev: resize2fs failed"
}
[ -n "$R" ] || grow

udevadm settle --timeout=10 >/dev/null 2>&1 || :
DEV=$(findfs LABEL=SWMSEED 2>/dev/null)
if [ -z "$DEV" ]; then
	say "no seed"
	exit 0
fi
mkdir -p "$MNT" || exit 1
if ! mount -t vfat -o ro,nodev,nosuid,noexec,umask=077 "$DEV" "$MNT"; then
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
		printf '%s\n' "$h" > "$R/etc/hostname"
		relabel "$R/etc/hostname"
		[ -n "$R" ] || hostname "$h"
	fi ;;
esac

u=$(field user)
case $u in
"") ;;
root|[!a-z_]*|*[!a-z0-9_-]*)
	say "user: not a name" ;;
*)
	if [ ${#u} -gt 32 ]; then
		say "user: too long"
	elif ! grep -q "^$u:" "$R/etc/passwd" &&
	    ! useradd -m -U -G wheel "$u"; then
		say "user $u: not made"
	elif ! user_ent "$u"; then
		say "user $u: a system user"
	else
		keys
		pass "$u"
	fi ;;
esac


rm -f "$RUN/update"
case $(field update) in
boot)	: > "$RUN/update" ;;
""|no)	;;
*)	say "update: boot or no" ;;
esac

nat

id=$(field id)
case $id in
"") ;;
*[!A-Za-z0-9-]*)
	say "id: not an id" ;;
*)
	if [ ${#id} -gt 64 ]; then
		say "id: too long"
	elif [ "$id" != "$(cat "$STATE/id" 2>/dev/null)" ]; then
		rm -f "$R"/etc/ssh/ssh_host_*
		ssh-keygen -q -t ed25519 -N "" \
		    -f "$R/etc/ssh/ssh_host_ed25519_key" ||
		    say "ssh host key: not made"
		[ -n "$R" ] || umount /etc/machine-id 2>/dev/null
		rm -f "$R/etc/machine-id"
		systemd-machine-id-setup ${R:+--root="$R"} >/dev/null ||
		    say "machine-id: not made"
		mkdir -p "$STATE" &&
		    printf '%s\n' "$id" > "$STATE/id.new" &&
		    mv -f "$STATE/id.new" "$STATE/id" ||
		    say "id: not kept"
		relabel "$R/etc/ssh" "$R/etc/machine-id" "$STATE"
		say "new id $id"
	fi ;;
esac
exit 0
