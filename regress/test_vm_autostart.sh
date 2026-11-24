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
# test_vm_autostart -- swmtool vm list's boot column, and its ip and
# vmfull0 columns for a VM on vmfull0, no runit, no qemu:
# the services laid by hand as swmtool vm lays them, in a user, mount and
# net namespace of the test's own (no lan0 of the host's): a tmpfs
# over the real target of /run, /etc/sv, /var/lib and /var/service, each
# resolved, and every path it writes checked on one of those before the
# first write, or no run.  The host's /etc and /var are not touched.
#
#   on     linked in /var/service, no down file (vm enable)
#   off    linked, the down file vm disable lays
#   temp   a --temp run's service alone: "-"
#   new    never linked: "-"
#   ?      its service dir unreadable, no capabilities: "?"; the others
#          as before
#   nat    up, its one NIC on vmfull0: ip its YAML's address
#   both   up, lan0's NIC first, not heard: ip vmfull0's, its second
#   -v     the vmfull0 column: nat's and both's address, natd's down
#          too, "none" for a VM with no NIC there; each NIC its nic line's
#          net, MAC and address; user net no MAC ("mac none"); a netdev and
#          device "qemu words" and the device's MAC, a bridge key not
#          read; a nic line refused "?"
#
# A VM up is runsv's files as runsv lays them: supervise/ok a FIFO held
# open, supervise/status a pid and its run byte.
#
# usage: sh test_vm_autostart.sh <swmtool>

set -u

SWMTOOL="${1:?usage: test_vm_autostart.sh <swmtool>}"
VD=/var/lib/scrotwmos/vm

# The tmpfs mounts the namespace made, by device number.
DEVS=

# refuse <why>: the sandbox does not cover a write; nothing written.
refuse() {
	printf '%s\n' "$1" > "$W/refused"
	exit 1
}

# ours <path>: path, resolved, on a tmpfs of DEVS (its first ancestor
# there is, when it is not there yet).
ours() {
	_p=$(readlink -m "$1") || return 1
	while [ ! -e "$_p" ]; do
		_p=$(dirname "$_p")
	done
	case " $DEVS " in *" $(stat -c %d "$_p") "*) return 0 ;; esac
	return 1
}

# tmpfs_on <path>: a tmpfs over path's real target, or that target made
# in one already mounted; a target that is neither: refused.
tmpfs_on() {
	_t=$(readlink -m "$1") || refuse "$1: no target"
	if ours "$_t"; then
		mkdir -p "$_t" || refuse "$_t: mkdir"
		return 0
	fi
	[ -d "$_t" ] || refuse "$1: $_t not a dir"
	mount -t tmpfs t "$_t" || refuse "$_t: mount"
	DEVS="$DEVS $(stat -c %d "$_t")"
}

# nat <n>: a VM's YAML, its one NIC on vmfull0: MAC ...:0<n>, address .<n>.
nat() {
	printf 'm: 256\nnic: vmfull0,mac=52:54:00:5a:00:0%s,addr=10.83.87.%s\n' \
	    "$1" "$1"
}

# In the namespace: the services laid, then list, root and not.
inner() {
	W=$1
	for _m in /run /etc/sv /var/lib /var/service; do
		tmpfs_on "$_m"
	done
	for _w in /run/vm /etc/sv/vm-en /var/lib/scrotwmos \
	    /var/service/vm-en; do
		ours "$_w" || refuse "$_w: not on a test tmpfs"
	done
	mkdir -p "$VD" /run/vm || exit 1
	for v in en dis tmp new unk; do
		printf 'm: 256\n' > "$VD/$v.yaml"
	done
	for v in en dis unk; do
		mkdir -p "/etc/sv/vm-$v/control"
		ln -s "/etc/sv/vm-$v" "/var/service/vm-$v"
	done
	"$SWMTOOL" vm disable dis > "$W/disable.out" 2>&1
	mkdir -p /run/vm/tmp.sv/control
	: > /run/vm/tmp.sv/down
	ln -s /run/vm/tmp.sv /var/service/vm-tmp.temp
	# On vmfull0: nat and natd its NIC alone, both lan0's NIC first.
	nat 2 > "$VD/nat.yaml"
	nat 3 > "$VD/natd.yaml"
	cat > "$VD/both.yaml" <<-EOF
	m: 256
	nic:
	  - lan0,mac=52:54:00:5a:00:04,dhcp
	  - vmfull0,mac=52:54:00:5a:00:05,addr=10.83.87.4
	EOF
	# user: qemu's user net, its MAC qemu's; old: the keys from before
	# nic, none read; bad: a nic line refused.
	printf 'm: 256\nnic: user,dhcp\n' > "$VD/user.yaml"
	printf '%s\n' 'netdev: bridge,id=n0,br=vmfull0' \
	    'device: virtio-net-pci,netdev=n0,mac=52:54:00:5a:00:06' \
	    'vmfull0: 10.83.87.6' > "$VD/old.yaml"
	printf 'nic: vmfull0,mac=52:54:00:5a:00:07,dhcp\n' > "$VD/bad.yaml"
	for v in nat both; do
		mkdir -p "/etc/sv/vm-$v/supervise"
		mkfifo "/etc/sv/vm-$v/supervise/ok"
		ln -s "/etc/sv/vm-$v" "/var/service/vm-$v"
		# Its 20 bytes: no time, pid 1, want up, run 1.
		printf '\000\000\000\000\000\000\000\000\000\000\000\000' \
		    > "/etc/sv/vm-$v/supervise/status"
		printf '\001\000\000\000\000u\000\001' \
		    >> "/etc/sv/vm-$v/supervise/status"
	done
	exec 3<> /etc/sv/vm-nat/supervise/ok 4<> /etc/sv/vm-both/supervise/ok
	"$SWMTOOL" vm list > "$W/list.out" 2>&1
	"$SWMTOOL" vm list -v > "$W/listv.out" 2>&1
	chmod 000 /etc/sv/vm-unk
	setpriv --bounding-set=-all --inh-caps=-all "$SWMTOOL" vm list \
	    > "$W/nocap.out" 2>&1
}

if [ "${2:-}" = inner ]; then
	inner "$3"
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=10

case "$SWMTOOL" in /*) ;; *) SWMTOOL="$PWD/$SWMTOOL" ;; esac
[ -x "$SWMTOOL" ] || skip "no $SWMTOOL"
for _p in unshare setpriv readlink stat dirname mkfifo; do
	command -v "$_p" > /dev/null || skip "no $_p"
done
[ -e /var/service ] || [ -L /var/service ] || skip "no /var/service"
unshare -Urmn true 2> /dev/null ||
    skip "no user namespaces here (unshare -Urmn)"

W=$(mktemp -d "${TMPDIR:-/var/tmp}/vmauto.XXXXXX")
trap 'rm -rf "$W"' EXIT
unshare -Urmn sh "$0" "$SWMTOOL" inner "$W"
[ -s "$W/refused" ] && skip "sandbox: $(cat "$W/refused")"

# boot <file> <name>: name's boot column.
boot() {
	list_col "$1" "$2" boot
}

if head -1 "$W/list.out" |
    grep -q '^name  *state  *pid  *uptime  *boot  *mac  *ip$' &&
    [ "$(boot "$W/list.out" en)" = on ]; then
	pass "on: linked, no down file"
else
	cat "$W/list.out"
	fail "on: $(boot "$W/list.out" en)"
fi
if grep -qx "dis: autostart off" "$W/disable.out" &&
    [ "$(boot "$W/list.out" dis)" = off ]; then
	pass "off: linked, vm disable's down file"
else
	cat "$W/disable.out" "$W/list.out"
	fail "off: $(boot "$W/list.out" dis)"
fi
if [ "$(boot "$W/list.out" tmp)" = - ]; then
	pass "temp: a --temp run's service alone, -"
else
	cat "$W/list.out"
	fail "temp: $(boot "$W/list.out" tmp)"
fi
if [ "$(boot "$W/list.out" new)" = - ]; then
	pass "new: never linked, -"
else
	cat "$W/list.out"
	fail "new: $(boot "$W/list.out" new)"
fi
if [ "$(boot "$W/list.out" unk)" = on ] &&
    [ "$(boot "$W/nocap.out" unk)" = "?" ]; then
	pass "?: its service unreadable, ?"
else
	cat "$W/list.out" "$W/nocap.out"
	fail "?: $(boot "$W/nocap.out" unk)"
fi
if [ "$(boot "$W/nocap.out" en)" = on ] &&
    [ "$(boot "$W/nocap.out" dis)" = off ] &&
    [ "$(boot "$W/nocap.out" new)" = - ]; then
	pass "no capabilities: on, off, - read as before"
else
	cat "$W/nocap.out"
	fail "no capabilities: en, dis, new not as before"
fi

if [ "$(list_col "$W/list.out" nat state)" = up ] &&
    [ "$(list_col "$W/list.out" nat mac)" = 52:54:00:5a:00:02 ] &&
    [ "$(list_col "$W/list.out" nat ip)" = 10.83.87.2 ] &&
    [ "$(list_col "$W/list.out" natd ip)" = - ]; then
	pass "nat: up, ip its YAML's vmfull0 address; natd down, -"
else
	cat "$W/list.out"
	fail "nat: ip $(list_col "$W/list.out" nat ip)"
fi
if [ "$(list_col "$W/list.out" both state)" = up ] &&
    [ "$(list_col "$W/list.out" both mac)" = 52:54:00:5a:00:04 ] &&
    [ "$(list_col "$W/list.out" both ip)" = 10.83.87.4 ]; then
	pass "both: lan0's NIC first, not heard: ip vmfull0's, its second"
else
	cat "$W/list.out"
	fail "both: ip $(list_col "$W/list.out" both ip)"
fi
if list_key "$W/listv.out" nat state | grep -q "^up, pid 1, [0-9]" &&
    [ "$(list_key "$W/listv.out" nat nic)" = \
    "bridge vmfull0, mac 52:54:00:5a:00:02, ip 10.83.87.2" ] &&
    [ "$(list_key "$W/listv.out" both nic | tr '\n' ' ')" = \
    "bridge lan0, mac 52:54:00:5a:00:04, ip none bridge vmfull0, mac 52:54:00:5a:00:05, ip 10.83.87.4 " ] &&
    [ "$(list_key "$W/listv.out" natd state)" = down ] &&
    [ "$(list_key "$W/listv.out" natd nic)" = \
    "bridge vmfull0, mac 52:54:00:5a:00:03, ip 10.83.87.3" ] &&
    [ "$(list_key "$W/listv.out" en nic)" = none ] &&
    [ "$(list_key "$W/listv.out" en m)" = 256 ] &&
    [ "$(list_key "$W/listv.out" en boot)" = on ] &&
    [ "$(list_key "$W/listv.out" en disk)" = none ] &&
    ! grep -q '^name ' "$W/listv.out"; then
	pass "-v: a block each; each NIC's bridge, MAC and address"
else
	cat "$W/listv.out"
	fail "-v: blocks not as their YAMLs say"
fi
if [ "$(list_key "$W/listv.out" user nic)" = "user, mac none" ] &&
    [ "$(list_col "$W/list.out" user mac)" = - ] &&
    [ "$(list_key "$W/listv.out" old nic)" = "qemu words, mac 52:54:00:5a:00:06" ] &&
    [ "$(list_col "$W/list.out" old mac)" = - ] &&
    [ "$(list_col "$W/list.out" old ip)" = - ] &&
    [ "$(list_key "$W/listv.out" bad nic)" = "?" ] &&
    [ "$(list_col "$W/list.out" bad mac)" = "?" ]; then
	pass "-v: user net, qemu's MAC; netdev and device qemu's words, a bridge key not read; a nic line refused: ?"
else
	cat "$W/list.out" "$W/listv.out"
	fail "-v: user, old or bad not as their YAMLs say"
fi

tally_done
