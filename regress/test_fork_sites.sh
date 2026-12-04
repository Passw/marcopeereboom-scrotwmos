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
# test_fork_sites.sh -- every fork of the monitor and the compositor,
# and what its child closes before it runs other code.  The display's
# master file sets the screen's modes for whoever holds it, and dom0's
# render node file makes GPU objects, so a child holds them only until
# its sweep or its close-on-exec execve, and runs only the tree's code
# in between.  The table, the one record of the sites, names each fork
# by its file and function (a line number drifts), how many that
# function has, what the child is, and the function whose sweep the
# child runs, with the call it sweeps with; "-" with the reason where
# the child sweeps nothing.  A new fork in bin/swm-wl, lib/libswm,
# lib/libsession or lib/libtt fails here until it is in the table, a
# fork gone fails it too, and a sweep the table names must be in its
# function, in the fork's file or one beside it.
#
# usage: test_fork_sites.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export LC_ALL=C
. "$ROOT/regress/tally.sh"
PLAN=3

# file|function|forks|the child|sweeping function|its call|why, when none
TABLE="lib/libswm/bar_script.c|bar_script_start|1|the bar script|bar_script_start|closefrom|
bin/swm-wl/main.c|search_start|1|the search program, on pipes|child_begin|closefrom|
bin/swm-wl/stubs.c|spawn_host|1|a spawn, an autorun among them|child_begin|closefrom|
lib/libsession/driver_none.c|none_create|1|the session daemon, on the host|-|-|close-on-exec only
lib/libsession/dbus.c|session_dbus_system_start|1|dbus-daemon|session_dbus_system_start|closefrom|
lib/libsession/mon_scrub.c|hand_fork|1|the hand-off's work|hand_fork|closefrom|
lib/libsession/mon_disk.c|mon_disk_add|1|F6's add: the disk's discard and tag|mon_disk_add|closefrom|
lib/libsession/mon_warm.c|mon_warm_start|1|the VMs' blobs' warm|mon_warm_start|closefrom|
lib/libsession/privsep.c|monitor_sense_start|1|the sensors' and batteries' reader|monitor_sense_start|closefrom|
lib/libsession/privsep.c|monitor_gpu_note|1|a GPU note's writer|monitor_gpu_note|closefrom|
lib/libsession/privsep.c|diskvm_place|1|a container's /run/disk mounted or unmounted|diskvm_place|closefrom|
lib/libsession/gfxvm_jail.c|gfxvm_jail_start|1|the jail's outer process|jail_outer|closefrom|
lib/libsession/gfxvm_jail.c|jail_outer|1|the jail's vmm-gfx|-|-|after jail_outer's sweep
lib/libsession/driver_container.c|have_cap_sys_admin|1|a probe|-|-|unshare, _exit: no other code, no execve
lib/libsession/net_dhcp.c|net_dhcp_start|1|the DHCP engine|engine_exec|closefrom|
lib/libsession/session.c|reaper_exec|1|the session's program|-|-|forked by its PID 1, after the relay's sweep
lib/libsession/session.c|child_setup|1|a session child, vmm-gfx's among them|child_setup|close_all_but|
lib/libsession/session.c|session_launch|1|the relay, into the session's PID namespace|child_exec|close_all_but|
lib/libsession/privsep.c|privsep_init|1|the compositor|-|-|holds the seat's files by design
lib/libtt/tt.c|monitor_points_fork|1|the point child|monitor_points_fork|tt_closefrom|
lib/libtt/tt.c|monitor_place_fork|1|the copy child|monitor_place_fork|tt_closefrom|
lib/libtt/tt.c|monitor_anchor_fork|1|the anchor child|tt_fds_place|tt_closefrom|
lib/libtt/tt.c|monitor_open_fork|1|the open child|tt_fds_place|tt_closefrom|
lib/libtt/tt.c|tt_points_ro_in|1|the /points read-only child|tt_fds_place|tt_closefrom|
lib/libtt/tt.c|tt_point_evict|1|an earlier host's point's unmount|tt_fds_place|tt_closefrom|
lib/libtt/tt.c|monitor_list_fork|1|the list child|tt_fds_place|tt_closefrom|
lib/libtt/tt.c|monitor_look_fork|1|the look child|tt_fds_place|tt_closefrom|
lib/libtt/tt.c|monitor_rewrap_fork|1|the re-wrap child|tt_fds_place|tt_closefrom|
lib/libtt/tt.c|monitor_place_keys_fork|1|the make's key child|tt_fds_place|tt_closefrom|
lib/libtt/child.c|tt_child_fork|1|a place child, byol's|child_run|closefrom|
lib/libsession/mon_points.c|point_guard|1|a point's suspend's guard|point_guard|point_close_rest|
lib/libtt/byol.c|byol_trim|1|the root's FITRIM|byol_trim_run|closefrom|
lib/libsession/backup_vm.c|start|1|ttvm's swm-vmm|start|closefrom|"

# Each code line's fork, as file|function: comments are not code.
sites() {
	for _f in "$ROOT"/bin/swm-wl/*.c "$ROOT"/lib/libswm/*.c \
	    "$ROOT"/lib/libsession/*.c "$ROOT"/lib/libtt/*.c; do
		awk -v F="${_f#"$ROOT"/}" '
		/^[a-z_][a-z0-9_]*\(/ { fn = $0; sub(/\(.*/, "", fn) }
		/^[ \t]*\/?\*/ { next }
		{ sub(/\/\*.*\*\//, "") }
		/[^a-z0-9_](fork|vfork)[ \t]*\(/ { print F "|" fn }
		' "$_f"
	done | sort | uniq -c | awk '{ print $2 "|" $1 }'
}

# The body of function $2 in file $1 or one beside it.
body() {
	awk -v F="$2" '$0 ~ "^" F "\\(" && $0 !~ /;[ \t]*$/ { on = 1 }
	    on { print }
	    on && /^}/ { exit }' "$ROOT/$(dirname "$1")"/*.c
}

_got=$(sites)
_want=$(printf '%s\n' "$TABLE" | cut -d'|' -f1-3 | sort)
_new=$(printf '%s\n' "$_got" | grep -vxF -e "$_want")
_gone=$(printf '%s\n' "$_want" | grep -vxF -e "$_got")
if [ -z "$_new" ]; then
	pass "every fork in bin/swm-wl and lib/libsession is in the table"
else
	printf '%s\n' "$_new" | sed 's/^/  not in the table: /'
	fail "a fork the table does not name"
fi
if [ -z "$_gone" ]; then
	pass "every fork the table names is in the code"
else
	printf '%s\n' "$_gone" | sed 's/^/  gone: /'
	fail "the table names a fork the code no longer has"
fi

_n=0
_IFS=$IFS
IFS='
'
for _row in $TABLE; do
	IFS='|' read -r _f _fn _c _child _sw _call _why <<EOF
$_row
EOF
	if [ "$_sw" = - ]; then
		[ -n "$_why" ] ||
		    { _n=$((_n + 1)); echo "  $_f $_fn: no sweep, no reason"; }
	elif ! body "$_f" "$_sw" | grep -qE "[^a-z_]$_call[ \t]*\("; then
		_n=$((_n + 1))
		echo "  $_f $_fn: $_sw does not call $_call"
	fi
done
IFS=$_IFS
[ $_n = 0 ] && pass "each child's sweep is where the table says" ||
    fail "$_n of the table's sweeps are not where it says"

tally_done
