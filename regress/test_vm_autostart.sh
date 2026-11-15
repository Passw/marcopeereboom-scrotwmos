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
# test_vm_autostart -- swmtool vm list's boot column, no runit, no qemu:
# the services laid by hand as swmtool vm lays them, in a user and mount
# namespace of the test's own: a tmpfs over the real target of /run,
# /etc/sv, /var/lib and /var/service, each resolved, and every path it
# writes checked on one of those before the first write, or no run.  The
# host's /etc and /var are not touched.
#
#   on     linked in /var/service, no down file (vm enable)
#   off    linked, the down file vm disable lays
#   temp   a --temp run's service alone: "-"
#   new    never linked: "-"
#   ?      its service dir unreadable, no capabilities: "?"; the others
#          as before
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
	"$SWMTOOL" vm list > "$W/list.out" 2>&1
	chmod 000 /etc/sv/vm-unk
	setpriv --bounding-set=-all --inh-caps=-all "$SWMTOOL" vm list \
	    > "$W/nocap.out" 2>&1
}

if [ "${2:-}" = inner ]; then
	inner "$3"
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=6

case "$SWMTOOL" in /*) ;; *) SWMTOOL="$PWD/$SWMTOOL" ;; esac
[ -x "$SWMTOOL" ] || skip "no $SWMTOOL"
for _p in unshare setpriv readlink stat dirname; do
	command -v "$_p" > /dev/null || skip "no $_p"
done
[ -e /var/service ] || [ -L /var/service ] || skip "no /var/service"
unshare -Urm true 2> /dev/null || skip "no user namespaces here (unshare -Urm)"

W=$(mktemp -d "${TMPDIR:-/var/tmp}/vmauto.XXXXXX")
trap 'rm -rf "$W"' EXIT
unshare -Urm sh "$0" "$SWMTOOL" inner "$W"
[ -s "$W/refused" ] && skip "sandbox: $(cat "$W/refused")"

# boot <file> <name>: name's boot column, the fifth.
boot() {
	awk -v n="$2" '$1 == n { print $5 }' "$1"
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

tally_done
